#!/usr/bin/env python3
# 标签译名生成器（EH 词库对齐版）
#
# 目的：把 seed.sql 里的 canonical 标签转成 zh-CN 显示名，尽量以
# EhTagTranslation 的官方译文为准，而不是自己拍脑袋。
#
# 数据源：.cache/ehdb.json（EhTagTranslation/Database 的 db.html.json）
#   拉取：python3 tools/translate_eh.py --fetch
#
# 规则（按优先级）：
#   1. 已有 names.tsv 里的译名：原样保留（人工核对过的优先）
#   2. EH 中文名与我们标签（简体化后）逐字相同 → 用 EH 名（去 emoji）
#   3. 拉丁/特殊标签走 KEYMAP（EH 英文 key → EH 中文名）
#   4. 其余：繁体转简体
#
# 输出：
#   sources/jm/names.tsv         id<TAB>zh-CN（给 names2sql 用）
#   <review 路径>                 作品数/原文/拟用译名/来源/备注（给人核对）
#
# 用法：
#   python3 tools/translate_eh.py                 # 生成 + 写 review 到 /tmp
#   python3 tools/translate_eh.py --review PATH   # 指定 review 输出
#   python3 tools/translate_eh.py --fetch         # 重新拉 EH 词库
import argparse
import html
import json
import os
import re
import sys
import unicodedata

try:
    import zhconv
except ImportError:
    sys.exit("缺依赖：pip install zhconv")

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SEED = os.path.join(ROOT, "sources/jm/seed.sql")
NAMES = os.path.join(ROOT, "sources/jm/names.tsv")
EHDB = os.path.join(ROOT, ".cache/ehdb.json")
EH_URL = "https://github.com/EhTagTranslation/Database/releases/latest/download/db.html.json"

EMOJI = re.compile("[\U0001F000-\U0001FAFF\u2600-\u27BF\uFE0F\u200D]+")

# 我们的原始标签 → EH 英文 key（只在语义明确时添加）
KEYMAP = {
    "yaoi": "yaoi", "Vtuber": "vtuber", "VTuber": "vtuber",
    "見本": "sample", "扶他zation": "futanarization",
    "毛絨絨": "furry", "遮眼": "blindfold", "獸耳": "kemonomimi",
    "眼鏡": "glasses", "接吻": "kissing", "和服": "kimono",
    "比基尼": "bikini", "糞便": "scat", "昆蟲": "insect",
    "喪屍": "zombie", "幽靈": "ghost", "吸血鬼": "vampire",
    "精靈": "elf", "黑肉": "dark skin", "黑皮": "dark skin",
    "強暴": "rape", "強姦": "rape", "輪奸": "gang rape",
    "調教": "bdsm", "束縛": "bondage", "巫女": "miko",
    "女僕": "maid", "修女": "nun", "護士": "nurse",
    "死庫水": "school swimsuit", "學校泳裝": "school swimsuit",
    "緊身衣": "leotard", "乳膠衣": "latex", "乳環": "nipple piercing",
    "穿刺": "piercing", "人體彩繪": "body writing", "身體寫字": "body writing",
    "懷孕": "pregnant", "受孕": "impregnation", "熟女": "milf",
    "正太": "shotacon", "獸交": "bestiality", "亂倫": "incest",
    "雙胞胎": "twins", "侄女": "niece", "教師": "teacher",
    "啦啦隊": "cheerleader", "泳裝": "swimsuit", "高跟鞋": "high heels",
    "手套": "gloves", "項圈": "collar", "催眠": "mind control",
    "藥物": "drugs", "觸手": "tentacles", "女巨人": "giantess",
    "迷你女孩": "minigirl", "乳頭交": "nipple fuck",
    "著衣乳交": "clothed paizuri", "獵奇": "guro", "截肢": "amputee",
    "虐待": "torture", "虐殺": "snuff", "塞口器": "gag",
    "墮落": "corruption", "NTR": "netorare", "ntr": "netorare",
    "出軌": "cheating", "援交": "prostitution", "性勒索": "blackmail",
    "偷拍": "voyeurism", "隱蔽做愛": "hidden sex", "隱藏做愛": "hidden sex",
    "野外露出": "exhibitionism", "露出": "exhibitionism", "拍攝": "filming",
    "角色扮演": "cosplay", "cosplay": "cosplay", "Cosplay": "cosplay",
}

# 原文本身有问题（源数据），保留原文并在 review 里标注
BROKEN = {
    "full-packaged": "EH 有「full-packaged futanari = 有蛋扶她」，本条疑似被截断",
    "multiple": "EH 只有「multiple pairings / multiple penises」等具体条目，本条看不出指哪个",
    "gang": "EH 有「gang rape = 轮奸」，本条疑似缩写",
    "low": "英文标签，含义不明",
    "ntl": "疑似 NTR 拼错",
    "Byron": "疑似人名",
}


def clean_name(s):
    return EMOJI.sub("", s or "").strip()


def fetch_eh():
    import urllib.request
    os.makedirs(os.path.dirname(EHDB), exist_ok=True)
    req = urllib.request.Request(EH_URL, headers={"User-Agent": "Mozilla/5.0"})
    data = urllib.request.urlopen(req, timeout=60).read()
    with open(EHDB, "wb") as f:
        f.write(data)
    print(f"EH 词库已更新：{len(data)} 字节 → {EHDB}")


def load_eh():
    if not os.path.exists(EHDB):
        sys.exit(f"缺 EH 词库：先跑 python3 tools/translate_eh.py --fetch（期望 {EHDB}）")
    j = json.load(open(EHDB, encoding="utf-8"))
    by_zh, by_key = {}, {}
    for ns in j["data"]:
        name = ns["namespace"]
        if name == "rows":
            continue
        for key, v in ns["data"].items():
            zh = clean_name(html.unescape(re.sub(r"<[^>]+>", "", v.get("name") or "")))
            if not zh:
                continue
            by_zh.setdefault(zhconv.convert(zh, "zh-cn"), zh)
            if name not in ("parody", "character", "group", "artist", "cosplayer"):
                by_key.setdefault(key, zh)
    return by_zh, by_key


def load_links():
    """tag_id → [aid]，用于把问题标签追到具体本子号。"""
    path = os.path.join(ROOT, "sources/jm/links.sql")
    out = {}
    if not os.path.exists(path):
        return out
    pat = re.compile(r"VALUES\('([^']*)','([0-9a-f]+)'")
    for line in open(path, encoding="utf-8"):
        m = pat.search(line)
        if m:
            out.setdefault(m.group(2), []).append(m.group(1))
    return out


def read_tags():
    rows = []
    pat = re.compile(r"INSERT OR IGNORE INTO tag\(id,canonical,kind\) VALUES\('([0-9a-f]+)','(.*?)','(\w+)'\);  -- (\d+)")
    for line in open(SEED, encoding="utf-8"):
        m = pat.match(line)
        if m:
            rows.append((m.group(1), m.group(2), int(m.group(4))))
    return rows


def read_existing():
    out = {}
    if os.path.exists(NAMES):
        for line in open(NAMES, encoding="utf-8"):
            p = line.rstrip("\n").split("\t")
            if len(p) >= 2 and p[0]:
                out[p[0]] = p[1]
    return out


SEP_RE = re.compile(r"[,\n\r\t]")
LATIN_RE = re.compile(r"^[A-Za-z0-9 ._+&/-]+$")


def diagnose(canon, name, src, collided):
    """给一条标签挑毛病。返回 (原因列表, 建议)。

    只有"源数据/译名本身有问题"的才进问题清单——正常标签不该被噪音淹没。
    """
    reasons = []
    pieces = [p.strip() for p in SEP_RE.split(canon) if p.strip()]
    if len(pieces) > 1:
        reasons.append(f"源数据把 {len(pieces)} 条标签塞进一条（分隔符残留）")
        return reasons, "入库前拆成：" + " / ".join(pieces)
    if canon != canon.strip():
        reasons.append("首尾有空白")
    if any(ord(c) < 0x20 for c in canon):
        reasons.append("含控制字符")
    if len(canon) > 30:
        reasons.append(f"过长（{len(canon)} 字符）")
    if LATIN_RE.match(canon) and src in ("原文", "繁转简") and not re.fullmatch(r"C\d+", canon):
        reasons.append("纯拉丁/数字标签，EH 与词表都没命中")
        return reasons, "保留原文（等人工确认含义）"
    if collided:
        reasons.append("与另一条标签译名相同")
        return reasons, "合并两条标签，或给其中一条换个说法"
    return reasons, ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--fetch", action="store_true")
    ap.add_argument("--review", default="/tmp/names-review.tsv")
    ap.add_argument("--problems", default="/tmp/names-problems.tsv")
    args = ap.parse_args()
    if args.fetch:
        fetch_eh()

    by_zh, by_key = load_eh()
    existing = read_existing()
    rows = read_tags()
    links = load_links()
    out, review = [], []
    for tid, canon, count in rows:
        simp = zhconv.convert(canon, "zh-cn")
        if tid in existing:
            name, src = existing[tid], "已有"
        elif simp in by_zh:
            name, src = zhconv.convert(by_zh[simp], "zh-cn"), "EH一致"
        elif canon in KEYMAP and KEYMAP[canon] in by_key:
            name, src = zhconv.convert(by_key[KEYMAP[canon]], "zh-cn"), f"EH·{KEYMAP[canon]}"
        elif simp in by_key:
            name, src = zhconv.convert(by_key[simp], "zh-cn"), f"EH·{simp}"
        else:
            name, src = simp, ("繁转简" if canon != simp else "原文")
        note = BROKEN.get(canon, "")
        out.append((tid, name, count, canon, src, note))

    # 译名唯一（tag_name 有 UNIQUE(locale,name)）：同名的只保留作品数最多的一条
    winner = {}
    for tid, name, count, *_ in sorted(out, key=lambda r: -r[2]):
        winner.setdefault(name, tid)
    final, problems = [], []
    for tid, name, count, canon, src, note in out:
        collided = winner[name] != tid
        if collided:
            note = (note + "；" if note else "") + "与另一条标签译名相同，本条暂不译"
        reasons, hint = diagnose(canon, name, src, collided)
        if reasons:
            detail = "；".join(reasons)
            note = (note + "；" if note else "") + detail
            problems.append((count, canon, name, src, detail, hint))
        final.append((tid, name, count, canon, src, note))

    final.sort(key=lambda r: -r[2])
    with open(NAMES, "w", encoding="utf-8") as f:
        for tid, name, count, canon, src, note in final:
            if "暂不译" in note:
                continue
            f.write(f"{tid}\t{name}\n")
    with open(args.review, "w", encoding="utf-8") as f:
        f.write("作品数\t原文\t拟用译名\t来源\t备注\n")
        for tid, name, count, canon, src, note in final:
            f.write(f"{count}\t{canon}\t{name}\t{src}\t{note}\n")

    total = len(final)
    named = sum(1 for r in final if "暂不译" not in r[5])
    from collections import Counter
    stat = Counter(r[4].split("·")[0] for r in final)
    print(f"标签 {total} 个，写入译名 {named} 条；来源分布：" + "、".join(f"{k} {v}" for k, v in stat.most_common()))
    problems.sort(key=lambda r: -r[0])
    tid_of = {(canon, name): tid for tid, _, _, canon, _, _ in
              [(t, n, c, ca, sr, nt) for t, n, c, ca, sr, nt in out]}
    # 还原每条问题的 tag_id，再查本子号
    canon_tid = {canon: t for t, _, _, canon, _, _ in out}
    with open(args.problems, "w", encoding="utf-8") as f:
        f.write("作品数\t原文\t当前译名\t来源\t问题\t建议\t本子号\n")
        for count, canon, name, src, detail, hint in problems:
            aids = links.get(canon_tid.get(canon, ""), [])
            shown = " ".join(aids[:20]) + (f" …(共 {len(aids)} 部)" if len(aids) > 20 else "")
            f.write(f"{count}\t{canon}\t{name}\t{src}\t{detail}\t{hint}\t{shown}\n")
    print(f"review   → {args.review}")
    print(f"问题清单 → {args.problems}（{len(problems)} 条）")


if __name__ == "__main__":
    main()

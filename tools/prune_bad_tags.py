#!/usr/bin/env python3
# 清理 seed.sql / links.sql 里的坏标签（源数据把多条标签塞进一条那种）。
#
# 背景：采集端以前只按逗号拆分、数组元素原样保留，于是标签库里出现过
#   "大屁股,大胸,口交,作弊,射精,家庭主婦,,成熟,熟女,母親,"
#   "冒險\n後宮"
# 采集与入库现在都会拆开（tools/harvest.c、tools/ingest.c、App 的 FlexStringList），
# 这个脚本负责把**已经进库的历史坏行**摘掉，并在报告里说明，不重写其它内容。
#
# 用法：
#   python3 tools/prune_bad_tags.py            # 只报告（dry-run）
#   python3 tools/prune_bad_tags.py --apply    # 真删，写回 seed.sql / links.sql
import argparse
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SEED = os.path.join(ROOT, "sources/jm/seed.sql")
LINKS = os.path.join(ROOT, "sources/jm/links.sql")
NAMES = os.path.join(ROOT, "sources/jm/names.sql")

SEP_RE = re.compile(r"[,\n\r\t]")
TAG_RE = re.compile(r"INSERT OR IGNORE INTO tag\(id,canonical,kind\) VALUES\('([0-9a-f]+)','(.*?)',")


def is_bad(canon: str) -> str:
    """返回问题描述，没问题返回空串。"""
    if SEP_RE.search(canon) or "\\n" in canon or "\\r" in canon:
        return "含分隔符（多条标签被塞进一条）"
    if any(ord(c) < 0x20 for c in canon):
        return "含控制字符"
    if len(canon) > 60:
        return f"过长（{len(canon)} 字符）"
    return ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--apply", action="store_true", help="真删并写回文件（默认只报告）")
    args = ap.parse_args()

    seed_lines = open(SEED, encoding="utf-8").read().splitlines(keepends=True)
    bad_ids, bad_raw = {}, []
    for line in seed_lines:
        m = TAG_RE.search(line)
        if not m:
            continue
        tid, canon = m.group(1), m.group(2)
        why = is_bad(canon)
        if why:
            bad_ids[tid] = (canon, why)
            bad_raw.append((tid, canon, why))

    if not bad_ids:
        print("没有坏标签，无需清理")
        return

    dropped_seed, links_hit, names_hit = [], 0, 0
    out_seed = []
    for line in seed_lines:
        m = TAG_RE.search(line)
        if m and m.group(1) in bad_ids:
            dropped_seed.append(line.rstrip())
            continue
        if "'tag_name(tag_id,locale,name)" in line.replace("INSERT OR IGNORE INTO ", "") and any(
            f"'{tid}'" in line for tid in bad_ids
        ):
            continue
        out_seed.append(line)

    out_links, links_hit = [], 0
    for line in open(LINKS, encoding="utf-8"):
        if any(f"'{tid}'" in line for tid in bad_ids):
            links_hit += 1
            continue
        out_links.append(line)

    names_lines, names_hit = [], 0
    if os.path.exists(NAMES):
        for line in open(NAMES, encoding="utf-8"):
            if any(f"'{tid}'" in line for tid in bad_ids):
                names_hit += 1
                continue
            names_lines.append(line)

    # 追到具体本子号，便于人工回查
    aids_of = {}
    for line in open(LINKS, encoding="utf-8"):
        m = re.search(r"VALUES\('([^']*)','([0-9a-f]+)'", line)
        if m and m.group(2) in bad_ids:
            aids_of.setdefault(m.group(2), []).append(m.group(1))

    print(f"发现坏标签 {len(bad_ids)} 条：")
    for tid, canon, why in bad_raw:
        aids = aids_of.get(tid, [])
        print(f"  - {canon!r}（{why}）本子号 {len(aids)} 个：{' '.join(aids[:20])}")
    print(f"将删除：seed {len(dropped_seed)} 行、links {links_hit} 行、names {names_hit} 行")

    if not args.apply:
        print("（dry-run，未写文件；加 --apply 执行）")
        return

    open(SEED, "w", encoding="utf-8").writelines(out_seed)
    open(LINKS, "w", encoding="utf-8").writelines(out_links)
    if os.path.exists(NAMES):
        open(NAMES, "w", encoding="utf-8").writelines(names_lines)
    print("已写回：" + ", ".join(os.path.basename(p) for p in (SEED, LINKS, NAMES) if os.path.exists(p)))


if __name__ == "__main__":
    main()

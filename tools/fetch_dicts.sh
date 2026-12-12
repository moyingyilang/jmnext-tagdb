#!/bin/sh
# 拉取译名词典（全部落在 .cache/，不进仓库）：
#   1) EhTagTranslation/Database 的 db.html.json —— EH 官方中文名（JSON）
#   2) ffdkj 的 Danbooru 标签中英对照表 tag.sqlite —— 34 万条英文标签→中文
#   3) ffdkj 的 Pixiv 标签中英对照表 tag.sqlite —— 17 万条（日/英→中文）
#
# 下载只依赖 git 与 gh（本机没有 curl/wget），sqlite 用命令行导出成 TSV 给 C 工具读。
#
# 用法：tools/fetch_dicts.sh [参数，见下]
#   --eh       只更新 EH 词库
#   --danbooru 只更新 Danbooru 表
#   --pixiv    只更新 Pixiv 表
#   （不带参数 = 全部更新）
set -eu

CACHE=".cache"
mkdir -p "$CACHE"
WANT="${1:-all}"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT INT TERM

fetch_eh() {
    echo "== EH 词库 =="
    gh release download --repo EhTagTranslation/Database --pattern db.html.json \
        --dir "$CACHE" --clobber
    echo "   $(wc -c < "$CACHE/db.html.json") 字节"
}

clone_repo() { # 仓库 URL、目标目录
    git clone --depth 1 --quiet "$1" "$2" 2>/dev/null || {
        echo "克隆失败：$1" >&2
        return 1
    }
}

fetch_danbooru() {
    echo "== Danbooru 中英对照（ffdkj）=="
    clone_repo https://github.com/ffdkj/ffdkj-Danbooru_Tag-Chinese-English-Translation-Table.git "$TMP/db"
    cp -f "$TMP/db/tag.sqlite" "$CACHE/danbooru.sqlite"
    sqlite3 "$CACHE/danbooru.sqlite" \
        "SELECT name || char(9) || cn_name FROM tags WHERE cn_name <> '' ORDER BY post_count DESC;" \
        > "$CACHE/danbooru.tsv"
    echo "   $(wc -l < "$CACHE/danbooru.tsv") 条"
}

fetch_pixiv() {
    echo "== Pixiv 标签中英对照（ffdkj）=="
    clone_repo https://github.com/ffdkj/Pixiv_Tag-Chinese-English-Translation-Table.git "$TMP/pv"
    cp -f "$TMP/pv/tag.sqlite" "$CACHE/pixiv.sqlite"
    # 英文名与日文名各一条，都指向同一个中文名
    sqlite3 "$CACHE/pixiv.sqlite" \
        "SELECT en_name || char(9) || cn_name FROM pixiv_tags WHERE en_name <> '' AND cn_name <> '';" \
        > "$CACHE/pixiv.tsv"
    sqlite3 "$CACHE/pixiv.sqlite" \
        "SELECT name || char(9) || cn_name FROM pixiv_tags WHERE cn_name <> '';" \
        >> "$CACHE/pixiv.tsv"
    echo "   $(wc -l < "$CACHE/pixiv.tsv") 条"
}

case "$WANT" in
    all)      fetch_eh; fetch_danbooru; fetch_pixiv ;;
    --eh)     fetch_eh ;;
    --danbooru) fetch_danbooru ;;
    --pixiv)  fetch_pixiv ;;
    *) echo "未知参数 $WANT（--eh / --danbooru / --pixiv，不带=全部）" >&2; exit 1 ;;
esac

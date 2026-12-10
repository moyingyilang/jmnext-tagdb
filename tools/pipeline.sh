#!/bin/sh
# 一条龙：采集 → Worker → 拉包 → 汇总 → 重建 → 提交 GitHub
#
# 职责划分：
#   采集器（C）      抓站点，把 aid+tags 包 POST 给 Cloudflare Worker
#   Worker          校验/去重后把包写进私有仓库 inbox/<日期>/
#   本脚本          把 inbox 拉回本地，ingest 成 seed.sql/links.sql，重建 SQLite，提交公开仓库
#
# 用法：
#   ./tools/pipeline.sh                    # 默认抓 300 个，跑完整链路
#   ./tools/pipeline.sh --limit 1000       # 透传给采集器的参数
#   SKIP_HARVEST=1 ./tools/pipeline.sh     # 只用已有 inbox 重新汇总（改标签规则后常用）
#   NO_PUSH=1 ./tools/pipeline.sh          # 不提交，跑完看 diff
#
# 依赖：gh（带 repo 权限）、sqlite3、gcc、make；采集器需要 libcurl 等（见 README）
set -eu

# 脚本所在目录默认就是仓库根；从别处（比如下载目录的副本）运行时用 REPO_DIR 指向仓库
ROOT=${REPO_DIR:-$(cd "$(dirname "$0")/.." && pwd)}
if [ ! -d "$ROOT/.git" ]; then
    echo "错误：$ROOT 不是 git 仓库。要么把脚本放进仓库，要么设 REPO_DIR=/path/to/jmnext-tagdb" >&2
    exit 2
fi
cd "$ROOT"
DATA_REPO=${DATA_REPO:-moyingyilang/jmnext-tagdata}
WORK=${WORK:-/tmp/jmnext-pipeline}
mkdir -p "$WORK"

say() { printf '\n== %s ==\n' "$*"; }

# 1) 采集 + 上传 Worker
if [ "${SKIP_HARVEST:-0}" != "1" ]; then
    say "1/4 采集并上传 Worker"
    make -C tools harvest >/dev/null
    tools/harvest "$@"
else
    say "1/4 跳过采集（SKIP_HARVEST=1）"
fi

# 2) 从私有仓库拉 inbox
say "2/4 拉取 Worker 落库的包"
rm -rf "$WORK/inbox"
mkdir -p "$WORK/inbox"
SHA=$(gh api "repos/$DATA_REPO/git/refs/heads/main" --jq .object.sha)
gh api "repos/$DATA_REPO/git/trees/$SHA?recursive=1" \
   --jq '.tree[] | select(.path | startswith("inbox/")) | select(.type=="blob") | .path' |
while read -r path; do
    [ -n "$path" ] || continue
    name=$(basename "$path")
    gh api "repos/$DATA_REPO/contents/$path" --jq .content | base64 -d > "$WORK/inbox/$name"
done
COUNT=$(ls "$WORK/inbox" 2>/dev/null | wc -l)
echo "拉到 $COUNT 个包"

# 3) 汇总成 SQL 并重建
say "3/4 汇总并重建"
make -C tools ingest >/dev/null
tools/ingest "$WORK/inbox" sources/jm/seed.sql --links sources/jm/links.sql
rm -rf "$WORK/dist"
tools/build_db.sh "$WORK/dist"
if [ -f sources/jm/names.tsv ]; then
    make -C tools names2sql >/dev/null
    tools/names2sql sources/jm/seed.sql sources/jm/names.tsv sources/jm/names.sql
    [ -f sources/jm/names.sql ] && sqlite3 "$WORK/dist/jm.sqlite3" "SELECT '译名 '||COUNT(*) FROM tag_name WHERE locale='zh-CN';"
fi
sqlite3 "$WORK/dist/jm.sqlite3" \
    "SELECT '标签 '||COUNT(*) FROM tag; SELECT '关联 '||COUNT(*) FROM tag_link;"

# 4) 提交
say "4/4 提交"
if [ "${NO_PUSH:-0}" = "1" ]; then
    git --no-pager diff --stat
    echo "NO_PUSH=1，未提交"
    exit 0
fi
if git diff --quiet -- sources/jm; then
    echo "标签数据没有变化，不需要提交"
else
    N_TAG=$(grep -c "INSERT OR IGNORE INTO tag(" sources/jm/seed.sql || true)
    N_LINK=$(wc -l < sources/jm/links.sql)
    git add sources/jm/seed.sql sources/jm/links.sql sources/jm/names.sql 2>/dev/null || git add sources/jm/seed.sql sources/jm/links.sql
    git commit -qm "chore(jm): 采集更新（$N_TAG 标签 / $N_LINK 行关联）"
    git push origin main
    echo "已提交并推送"
fi

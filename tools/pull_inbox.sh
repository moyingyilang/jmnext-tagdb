#!/bin/sh
# 把私有收件仓库 inbox/ 下的贡献包拉到本地，供 tools/ingest 使用。
#
# 原来的实现是 Python（tools/pull_inbox.py）；项目工具链只用 C 与 shell，这里改成
# 稀疏浅克隆：只取 inbox/，不拉全仓历史，认证直接复用 gh 的凭据。
#
# 用法：
#   tools/pull_inbox.sh [本地输出目录=inbox]
#   REPO=owner/name tools/pull_inbox.sh
set -eu

REPO="${REPO:-moyingyilang/jmnext-tagdata}"
OUT="${1:-inbox}"

command -v gh >/dev/null 2>&1 || { echo "需要 gh CLI（已登录一次即可）" >&2; exit 1; }
gh auth status >/dev/null 2>&1 || { echo "gh 未登录：先跑 gh auth login" >&2; exit 1; }

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT INT TERM

echo "== 稀疏克隆 $REPO 的 inbox/ =="
gh repo clone "$REPO" "$TMP/repo" -- --depth 1 --filter=blob:none --sparse --quiet
git -C "$TMP/repo" sparse-checkout set inbox >/dev/null

[ -d "$TMP/repo/inbox" ] || { echo "仓库里没有 inbox/ 目录" >&2; exit 1; }

mkdir -p "$OUT"
n=0
for f in "$TMP/repo"/inbox/*/*.jsonl.gz; do
    [ -e "$f" ] || continue
    d=$(basename "$(dirname "$f")")
    mkdir -p "$OUT/$d"
    cp -f "$f" "$OUT/$d/"
    n=$((n + 1))
done

echo "拉到 $n 个包 → $OUT"

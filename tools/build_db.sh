#!/bin/sh
# 把 sources/<name>/ 下的 SQL 组装成 <name>.sqlite3
# 用法: ./tools/build_db.sh [输出目录]
set -eu
OUT="${1:-dist}"
mkdir -p "$OUT"
for dir in sources/*/; do
    name=$(basename "$dir")
    db="$OUT/$name.sqlite3"
    rm -f "$db"
    sqlite3 "$db" < schema/schema.sql
    for f in "$dir"*.sql; do
        [ -e "$f" ] || continue
        sqlite3 "$db" < "$f"
    done
    echo "built $db"
done

# JM 源

- `seed.sql`：标签本体（canonical + 原文显示名），由 `tools/ingest` 追加生成
- `links.sql`：作品 ↔ 标签关联，由 `tools/ingest` 追加生成
- `names.tsv`：同学用 `tools/names_tui` 填的译名（id<TAB>译名），人工维护
- `names.sql`：由 `tools/names2sql` 从 names.tsv 生成，不要手改

本地化流程：

```sh
make -C tools names_tui
tools/names_tui sources/jm/seed.sql sources/jm/names.tsv
make -C tools names2sql
tools/names2sql sources/jm/seed.sql sources/jm/names.tsv sources/jm/names.sql
tools/build_db.sh dist
```

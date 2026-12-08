# jmnext-tagdb

JMNeXt 增强标签库的**原始 SQL 数据**，按漫画源分类，一个源一个 SQLite 库。

## 结构

```
schema/schema.sql      # 表结构，所有源共用
sources/<source>/      # 每个源一个目录
  seed.sql             # 该源的标签与本地化名
tools/build_db.sh      # 组装成 <source>.sqlite3
dist/                  # 生成物，不进 git
```

生成的库（`dist/`）也会作为 Release 附件分发，应用侧直接下载。

## 为什么用 SQL

- 纯文本、可 diff、可 PR —— 社区贡献不需要装数据库
- 结构简单到能看懂：`tag` / `tag_name` / `tag_link`
- 一个源一个库，canonical 互不污染；合并由应用侧做

## 数据来源与规则

- 只收**标签与本地化名**，不收作品内容、不收图片、不收用户数据
- `canonical` 必须是源站原文，不做翻译、不做转写
- 一个 `locale` 内显示名唯一；冲突时改显示名，不让用户选
- `raw` 保留接口原文，便于回溯归并错误

## 贡献

1. 改 `sources/<source>/seed.sql`，一行一个标签或一条 `INSERT`
2. CI 会校验：JSON/SQL 合法、显示名唯一、canonical 非空
3. 维护者合并后，下一版 Release 会重新生成库

不想碰 SQL 的人：在 JMNeXt 里点「标签译名不合适」生成贡献包，贴到 Issue 即可。

## 许可

数据部分 CC0-1.0；工具脚本 MIT。

## 收件箱（2.5.0 贡献回传）

- `worker/`：Cloudflare Worker，接收 App 上传的 `.jsonl.gz` 贡献包，校验后写入私有仓库 `inbox/<日期>/<sha256>.jsonl.gz`
- `tools/pull_inbox.py`：维护者把包拉到本地
- 私有数据仓库单独一个（默认 `moyingyilang/jmnext-tagdata`），本仓库只放结构与工具

部署步骤（不绑卡）：

1. `wrangler login`
2. `wrangler kv namespace create INBOX_KV`，把 id 填进 `wrangler.toml`
3. 建私有仓库，生成 **fine-grained PAT**（只给该仓库 Contents: Read/Write）
4. `wrangler secret put GH_TOKEN`
5. `wrangler deploy`
6. App 里填 Worker URL（2.5.0 设置项）

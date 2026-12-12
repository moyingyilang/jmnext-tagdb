-- JMNeXt 标签库：单个漫画源的 SQLite 结构
-- 一个源一个数据库文件；跨源合并由应用侧完成（canonical 各自独立，不互相污染）

PRAGMA journal_mode = WAL;

-- 标签本体：canonical 是源站原始字符串，点击时送出去的就是它
CREATE TABLE IF NOT EXISTS tag (
    id        TEXT PRIMARY KEY,          -- sha1(source || canonical)
    canonical TEXT NOT NULL,
    kind      TEXT,                      -- 可选的粗分类：artist/character/other/...
    created_at INTEGER NOT NULL DEFAULT (unixepoch())
);
CREATE UNIQUE INDEX IF NOT EXISTS idx_tag_canonical ON tag(canonical);

-- 显示名 / 别名。
-- **同名不是冲突**：同一个中文名可以对应多个 canonical（NTR/ntr、CG/cg、凌辱/淩辱 这类
-- 大小写或异体写法就是同一个概念）。所以这里只做普通索引，不加唯一约束；
-- 点哪个标签送出去的仍是各自的 canonical。
CREATE TABLE IF NOT EXISTS tag_name (
    tag_id TEXT NOT NULL REFERENCES tag(id) ON DELETE CASCADE,
    locale TEXT NOT NULL,                -- zh-CN / zh-TW / ja / en / raw
    name   TEXT NOT NULL,
    PRIMARY KEY (tag_id, locale)
);
CREATE INDEX IF NOT EXISTS idx_tag_name_lookup ON tag_name(locale, name);

-- 作品 ↔ 标签：aid 是源站作品 id；raw 保留接口原文，归并错了可以回放
CREATE TABLE IF NOT EXISTS tag_link (
    aid     TEXT NOT NULL,
    tag_id  TEXT NOT NULL REFERENCES tag(id) ON DELETE CASCADE,
    raw     TEXT,
    PRIMARY KEY (aid, tag_id)
);

-- 元信息：数据版本、来源、生成时间（应用侧用来判断是否需要更新）
CREATE TABLE IF NOT EXISTS meta (
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL
);

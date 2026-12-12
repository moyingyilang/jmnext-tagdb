// 把 inbox/ 下的贡献包（jsonl.gz）汇总成标签种子。
//
// 输出两种东西：
//   1) seed.sql   —— 一行一个 canonical（按出现次数从高到低），供人审阅/翻译
//   2) links.sql  —— 可选的 tag / tag_name / tag_link 完整 SQL（--links 指定路径时生成）
//
// 为什么不自动翻译：项目规则明确「不自动翻译、不自动归并」。这里只产出原文与频次，
// 译名由人补；频次用来决定先翻哪些。
//
// 编译：make ingest
// 用法：./ingest /tmp/jm-inbox seed.sql --links links.sql --source jm

#define _GNU_SOURCE
#include <cjson/cJSON.h>
#include <openssl/sha.h>
#include <sqlite3.h>
#include <zlib.h>

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>

static sqlite3 *db;

static void die(const char *m) {
    fprintf(stderr, "%s\n", m);
    exit(1);
}

static void exec_sql(const char *sql) {
    char *err = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) die(err ? err : "sqlite error");
}

static char *json_escape(const char *s) {
    size_t cap = strlen(s) * 2 + 8, o = 0;
    char *out = malloc(cap);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (o + 8 > cap) { cap *= 2; out = realloc(out, cap); }
        if (*p == '\'' ) { out[o++] = '\''; out[o++] = '\''; }
        else if (*p == '\\') { out[o++] = '\\'; out[o++] = '\\'; }
        else if (*p == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (*p == '\r') { out[o++] = '\\'; out[o++] = 'r'; }
        else out[o++] = (char)*p;
    }
    out[o] = 0;
    return out;
}

// 标签清洗：服务端偶尔把多条标签塞进一个字符串（逗号或换行分隔），
// 历史上收进过 `"大屁股,大胸,..."` 与 `"冒險\n後宮"` 这种整条标签。
// 这里统一按 , \n \r 拆开、去首尾空白、丢空串与控制字符，再逐条入库。
static void add_tag_piece(const char *aid, const char *start, size_t len) {
    while (len && (start[0] == ' ' || start[0] == '\t')) { start++; len--; }
    while (len && (start[len - 1] == ' ' || start[len - 1] == '\t')) len--;
    if (!len || len > 120) return;
    char tmp[128];
    size_t n = len < sizeof tmp - 1 ? len : sizeof tmp - 1;
    memcpy(tmp, start, n);
    tmp[n] = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)tmp[i];
        if (c < 0x20) return;   // 残留控制字符，整条丢弃
    }
    sqlite3_stmt *q;
    exec_sql("BEGIN");
    if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO works(aid,tag) VALUES(?1,?2)", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, aid, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(q, 2, tmp, -1, SQLITE_TRANSIENT);
        sqlite3_step(q);
        sqlite3_finalize(q);
    }
    exec_sql("COMMIT");
}

static void add_work(const char *aid, cJSON *tags) {
    cJSON *t;
    cJSON_ArrayForEach(t, tags) {
        if (!cJSON_IsString(t) || !t->valuestring[0]) continue;
        const char *s = t->valuestring;
        size_t seg = 0;
        for (size_t i = 0;; i++) {
            char c = s[i];
            if (c == ',' || c == '\n' || c == '\r' || c == 0) {
                if (seg) add_tag_piece(aid, s + i - seg, seg);
                if (!c) break;
                seg = 0;
            } else {
                seg++;
            }
        }
    }
}

static void load_pack(const char *path) {
    gzFile gz = gzopen(path, "rb");
    if (!gz) { fprintf(stderr, "跳过（打不开）%s\n", path); return; }
    char line[1 << 20];
    while (gzgets(gz, line, sizeof line)) {
        size_t L = strlen(line);
        while (L && (line[L - 1] == '\n' || line[L - 1] == '\r')) line[--L] = 0;
        if (!L) continue;
        cJSON *obj = cJSON_Parse(line);
        if (!obj) continue;
        cJSON *aid = cJSON_GetObjectItem(obj, "aid");
        cJSON *tags = cJSON_GetObjectItem(obj, "tags");
        if (cJSON_IsString(aid) && cJSON_IsArray(tags)) add_work(aid->valuestring, tags);
        cJSON_Delete(obj);
    }
    gzclose(gz);
}


// 从已有文件里读出已存在的 id / 关联，保证重跑只追加新内容（增量），
// 不重排、不重写已有行，git diff 才干净、也不会和别人的提交打架。
static void load_existing(const char *seed_path, const char *links_path) {
    exec_sql("CREATE TABLE IF NOT EXISTS existing_tag(id TEXT PRIMARY KEY);"
             "CREATE TABLE IF NOT EXISTS existing_link(aid TEXT, tag_id TEXT, PRIMARY KEY(aid,tag_id));");
    if (seed_path) {
        FILE *f = fopen(seed_path, "r");
        if (f) {
            char line[4096];
            while (fgets(line, sizeof line, f)) {
                char *p = strstr(line, "INSERT OR IGNORE INTO tag(");
                if (!p) continue;
                char *q = strchr(p, '(');
                char *v = strstr(line, "VALUES('");
                if (!v) continue;
                v += 8;
                char *end = strchr(v, '\'');
                if (!end) continue;
                *end = 0;
                sqlite3_stmt *st;
                if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO existing_tag(id) VALUES(?1)", -1, &st, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(st, 1, v, -1, SQLITE_TRANSIENT);
                    sqlite3_step(st);
                    sqlite3_finalize(st);
                }
                (void)q;
            }
            fclose(f);
        }
    }
    if (links_path) {
        FILE *f = fopen(links_path, "r");
        if (f) {
            char line[4096];
            while (fgets(line, sizeof line, f)) {
                if (!strstr(line, "INSERT OR IGNORE INTO tag_link(")) continue;
                char *v = strstr(line, "VALUES('");
                if (!v) continue;
                v += 8;
                char *c1 = strchr(v, '\'');
                if (!c1) continue;
                char *id_start = c1 + 3;   // 跳过 ',' 后进入 tag_id
                char *id_end = strchr(id_start, '\'');
                if (!id_end) continue;
                *id_end = 0;
                *c1 = 0;
                sqlite3_stmt *st;
                if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO existing_link(aid,tag_id) VALUES(?1,?2)", -1, &st, NULL) == SQLITE_OK) {
                    sqlite3_bind_text(st, 1, v, -1, SQLITE_TRANSIENT);
                    sqlite3_bind_text(st, 2, id_start, -1, SQLITE_TRANSIENT);
                    sqlite3_step(st);
                    sqlite3_finalize(st);
                }
            }
            fclose(f);
        }
    }
}

static void sha1_hex(const char *s, char out[41]) {
    unsigned char d[20];
    SHA1((const unsigned char *)s, strlen(s), d);
    for (int i = 0; i < 20; i++) sprintf(out + i * 2, "%02x", d[i]);
    out[40] = 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "用法: %s <inbox目录> <seed.sql输出> [--links links.sql] [--source jm]\n", argv[0]);
        return 2;
    }
    const char *dir = argv[1], *seed_out = argv[2], *links_out = NULL, *source = "jm";
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--links") && i + 1 < argc) links_out = argv[++i];
        else if (!strcmp(argv[i], "--source") && i + 1 < argc) source = argv[++i];
    }

    sqlite3_open(":memory:", &db);
    exec_sql("CREATE TABLE works(aid TEXT, tag TEXT, PRIMARY KEY(aid,tag));");

    DIR *d = opendir(dir);
    if (!d) die("打不开目录");
    struct dirent *de;
    int packs = 0;
    while ((de = readdir(d)) != NULL) {
        size_t L = strlen(de->d_name);
        if (L > 9 && !strcmp(de->d_name + L - 9, ".jsonl.gz")) {
            char path[1024];
            snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
            load_pack(path);
            packs++;
        }
    }
    closedir(d);

    // 频次
    exec_sql("CREATE TABLE freq(tag TEXT PRIMARY KEY, n INTEGER);"
             "INSERT INTO freq(tag,n) SELECT tag, COUNT(*) FROM works GROUP BY tag;");
    long works = 0, tags = 0, links = 0;
    sqlite3_stmt *q;
    sqlite3_prepare_v2(db, "SELECT COUNT(DISTINCT aid), COUNT(*) FROM works", -1, &q, NULL);
    if (sqlite3_step(q) == SQLITE_ROW) { works = sqlite3_column_int64(q, 0); links = sqlite3_column_int64(q, 1); }
    sqlite3_finalize(q);
    sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM freq", -1, &q, NULL);
    if (sqlite3_step(q) == SQLITE_ROW) tags = sqlite3_column_int64(q, 0);
    sqlite3_finalize(q);

    load_existing(seed_out, links_out);
    long new_tags = 0, new_links = 0;
    int seed_fresh = 0;
    {
        FILE *tf = fopen(seed_out, "r");
        if (tf) { fseek(tf, 0, SEEK_END); seed_fresh = ftell(tf) == 0; fclose(tf); }
        else seed_fresh = 1;
    }
    FILE *sf = fopen(seed_out, "a");
    if (!sf) die("写不了 seed");
    if (seed_fresh) {
        fprintf(sf, "-- JM 源（默认源）标签种子 —— 由 tools/ingest.c 生成，不要手改\n");
        fprintf(sf, "-- 本文件只追加新标签，重跑不会重排已有行\n");
        fprintf(sf, "-- 注释里的数字是该标签出现的作品数，用于决定先补哪些译名\n");
        fprintf(sf, "-- 译名/别名请写在 sources/jm/names.sql（不自动翻译，项目规则）\n\n");
    }
    sqlite3_prepare_v2(db, "SELECT tag, n FROM freq ORDER BY n DESC, tag COLLATE BINARY", -1, &q, NULL);
    while (sqlite3_step(q) == SQLITE_ROW) {
        const char *tag = (const char *)sqlite3_column_text(q, 0);
        long n = sqlite3_column_int64(q, 1);
        char keybuf[1024], id[41];
        snprintf(keybuf, sizeof keybuf, "%s%s", source, tag);
        sha1_hex(keybuf, id);
        sqlite3_stmt *chk;
        int exists = 0;
        if (sqlite3_prepare_v2(db, "SELECT 1 FROM existing_tag WHERE id=?1", -1, &chk, NULL) == SQLITE_OK) {
            sqlite3_bind_text(chk, 1, id, -1, SQLITE_TRANSIENT);
            exists = sqlite3_step(chk) == SQLITE_ROW;
            sqlite3_finalize(chk);
        }
        if (!exists) {
            char *esc = json_escape(tag);
            fprintf(sf, "INSERT OR IGNORE INTO tag(id,canonical,kind) VALUES('%s','%s','other');  -- %ld\n", id, esc, n);
            fprintf(sf, "INSERT OR IGNORE INTO tag_name(tag_id,locale,name) VALUES('%s','raw','%s');\n", id, esc);
            free(esc);
            new_tags++;
        }
    }
    sqlite3_finalize(q);
    fclose(sf);

    if (links_out) {
        int fresh = 0;
        FILE *tf = fopen(links_out, "r");
        if (tf) { fseek(tf, 0, SEEK_END); fresh = ftell(tf) == 0; fclose(tf); }
        else fresh = 1;
        FILE *lf = fopen(links_out, "a");
        if (!lf) die("写不了 links");
        if (fresh) {
            fprintf(lf, "-- 由 tools/ingest.c 生成，不要手改\n");
            fprintf(lf, "-- 只追加新的 aid↔tag 关联；重跑不会重写已有行\n\n");
        }
        sqlite3_prepare_v2(db, "SELECT w.aid, f.tag FROM works w JOIN freq f ON f.tag=w.tag ORDER BY w.aid", -1, &q, NULL);
        while (sqlite3_step(q) == SQLITE_ROW) {
            const char *aid = (const char *)sqlite3_column_text(q, 0);
            const char *tag = (const char *)sqlite3_column_text(q, 1);
            char keybuf[1024], id[41];
            snprintf(keybuf, sizeof keybuf, "%s%s", source, tag);
            sha1_hex(keybuf, id);
            sqlite3_stmt *chk;
            int exists = 0;
            if (sqlite3_prepare_v2(db, "SELECT 1 FROM existing_link WHERE aid=?1 AND tag_id=?2", -1, &chk, NULL) == SQLITE_OK) {
                sqlite3_bind_text(chk, 1, aid, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(chk, 2, id, -1, SQLITE_TRANSIENT);
                exists = sqlite3_step(chk) == SQLITE_ROW;
                sqlite3_finalize(chk);
            }
            if (!exists) {
                char *esc = json_escape(tag);
                fprintf(lf, "INSERT OR IGNORE INTO tag_link(aid,tag_id,raw) VALUES('%s','%s','%s');\n", aid, id, esc);
                free(esc);
                new_links++;
            }
        }
        sqlite3_finalize(q);
        fclose(lf);
        printf("已写 %s\n", links_out);
    }

    printf("增量：新增标签 %ld，新增关联 %ld；输出 %s\n", new_tags, new_links, seed_out);
    sqlite3_close(db);
    return 0;
}

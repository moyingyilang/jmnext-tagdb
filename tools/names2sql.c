// names.tsv → names.sql
//
// 把 names_tui 产出的「id<TAB>译名」转成可入库的 SQL，只追加新行（幂等）。
// locale 固定 zh-CN；不做任何自动翻译或归并。
//
// 编译：make names2sql
// 用法：./names2sql <seed.sql> <names.tsv> <names.sql>

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *xstrdup(const char *s) {
    char *p = strdup(s);
    if (!p) { fprintf(stderr, "oom\n"); exit(1); }
    return p;
}

static void sql_escape(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const char *p = in; *p && o + 3 < cap; p++) {
        if (*p == '\'') { out[o++] = '\''; out[o++] = '\''; }
        else out[o++] = *p;
    }
    out[o] = 0;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "用法: %s <seed.sql> <names.tsv> <names.sql>\n", argv[0]);
        return 2;
    }
    // seed.sql 只用来校验 id 是否存在
    char **ids = NULL;
    int nids = 0, cap = 0;
    FILE *f = fopen(argv[1], "r");
    if (!f) { fprintf(stderr, "打不开 %s\n", argv[1]); return 1; }
    char line[8192];
    while (fgets(line, sizeof line, f)) {
        char *p = strstr(line, "INSERT OR IGNORE INTO tag(");
        if (!p) continue;
        char *v = strstr(p, "VALUES('");
        if (!v) continue;
        v += 8;
        char *e = strchr(v, '\'');
        if (!e) continue;
        *e = 0;
        if (nids == cap) { cap = cap ? cap * 2 : 256; ids = realloc(ids, (size_t)cap * sizeof(char *)); }
        ids[nids++] = xstrdup(v);
    }
    fclose(f);

    // names.sql 里已存在的 id，避免重复追加
    char **done = NULL;
    int ndone = 0;
    f = fopen(argv[3], "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            if (!strstr(line, "INSERT OR IGNORE INTO tag_name(")) continue;
            char *v = strstr(line, "VALUES('");
            if (!v) continue;
            v += 8;
            char *e = strchr(v, '\'');
            if (!e) continue;
            *e = 0;
            done = realloc(done, (size_t)(ndone + 1) * sizeof(char *));
            done[ndone++] = xstrdup(v);
        }
        fclose(f);
    }

    FILE *out = fopen(argv[3], "a");
    if (!out) { fprintf(stderr, "写不了 %s\n", argv[3]); return 1; }
    long added = 0, skipped = 0;
    f = fopen(argv[2], "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            char *tab = strchr(line, '\t');
            if (!tab) continue;
            *tab = 0;
            const char *id = line, *name = tab + 1;
            if (!id[0] || !name[0]) continue;
            int known = 0;
            for (int i = 0; i < nids; i++) if (!strcmp(ids[i], id)) { known = 1; break; }
            if (!known) { skipped++; continue; }
            int already = 0;
            for (int i = 0; i < ndone; i++) if (!strcmp(done[i], id)) { already = 1; break; }
            if (already) continue;
            char esc[2048];
            sql_escape(name, esc, sizeof esc);
            fprintf(out, "INSERT OR IGNORE INTO tag_name(tag_id,locale,name) VALUES('%s','zh-CN','%s');\n", id, esc);
            done = realloc(done, (size_t)(ndone + 1) * sizeof(char *));
            done[ndone++] = xstrdup(id);
            added++;
        }
        fclose(f);
    }
    fclose(out);
    printf("names.sql：新增译名 %ld 条，跳过未知 id %ld 条\n", added, skipped);
    return 0;
}

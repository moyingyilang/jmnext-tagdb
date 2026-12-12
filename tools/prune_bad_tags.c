// prune_bad_tags —— 清理 seed.sql / links.sql 里的坏标签（源数据把多条标签塞进一条那种）
//
// 背景：采集端以前只按逗号拆分、数组元素原样保留，于是库里出现过
//   "大屁股,大胸,口交,作弊,射精,家庭主婦,,成熟,熟女,母親,"
//   "冒險\n後宮"（字面 \n）
// 采集与入库现在都会拆开（tools/harvest.c、tools/ingest.c、App 的 FlexStringList），
// 这个工具负责把**已经进库的历史坏行**摘掉，报告里列出受影响的本子号，不重写其它内容。
//
// 用法：
//   ./prune_bad_tags <seed.sql> <links.sql> <names.sql|-> [--apply] [--report PATH]
//   默认 dry-run，只报告不写文件。
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_BAD 4096

static char *g_bad[MAX_BAD];
static int g_nbad;

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (!p) { fprintf(stderr, "oom\n"); exit(1); }
    memcpy(p, s, n);
    return p;
}

static int is_bad(const char *canon, char *why, size_t cap) {
    if (strstr(canon, "\\n") || strstr(canon, "\\r")) {
        snprintf(why, cap, "含分隔符（字面 \\n，多条标签被塞进一条）");
        return 1;
    }
    for (const char *p = canon; *p; p++) {
        if (*p == ',' || *p == '\n' || *p == '\r' || *p == '\t') {
            snprintf(why, cap, "含分隔符（多条标签被塞进一条）");
            return 1;
        }
        if ((unsigned char)*p < 0x20) { snprintf(why, cap, "含控制字符"); return 1; }
    }
    if (strlen(canon) > 60) { snprintf(why, cap, "过长（%zu 字符）", strlen(canon)); return 1; }
    return 0;
}

// seed.sql 行：INSERT OR IGNORE INTO tag(id,canonical,kind) VALUES('ID','CANON',...
static int parse_tag_line(const char *line, char *id, size_t idcap, char *canon, size_t ccap) {
    const char *p = strstr(line, "INSERT OR IGNORE INTO tag(id,canonical,kind) VALUES('");
    if (!p) return 0;
    p += strlen("INSERT OR IGNORE INTO tag(id,canonical,kind) VALUES('");
    const char *id_end = strchr(p, '\'');
    if (!id_end) return 0;
    size_t n = (size_t)(id_end - p);
    if (n >= idcap) return 0;
    memcpy(id, p, n); id[n] = 0;
    const char *c = id_end + 3;             // ,' 之后
    const char *c_end = strstr(c, "','");
    if (!c_end) return 0;
    n = (size_t)(c_end - c);
    if (n >= ccap) return 0;
    memcpy(canon, c, n); canon[n] = 0;
    return 1;
}

static int is_bad_id(const char *id) {
    for (int i = 0; i < g_nbad; i++) if (!strcmp(g_bad[i], id)) return 1;
    return 0;
}

static int line_refs_bad(const char *line) {
    for (const char *q = line; (q = strchr(q, '\'')); q++) {
        char id[64];
        size_t n = strcspn(q + 1, "'");
        if (n >= sizeof id) continue;
        memcpy(id, q + 1, n); id[n] = 0;
        if (is_bad_id(id)) return 1;
        q += n;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "用法: %s <seed.sql> <links.sql> <names.sql|-> [--apply] [--report PATH]\n", argv[0]);
        return 1;
    }
    int apply = 0;
    const char *report = NULL;
    for (int i = 4; i < argc; i++) {
        if (!strcmp(argv[i], "--apply")) apply = 1;
        else if (!strcmp(argv[i], "--report") && i + 1 < argc) report = argv[++i];
    }
    const char *seed_path = argv[1], *links_path = argv[2], *names_path = argv[3];

    // 1) 找出坏标签
    FILE *f = fopen(seed_path, "r");
    if (!f) { fprintf(stderr, "打不开 %s\n", seed_path); return 1; }
    char line[8192];
    char bad_canon[MAX_BAD][512];
    char bad_why[MAX_BAD][64];
    while (fgets(line, sizeof line, f) && g_nbad < MAX_BAD) {
        char id[128], canon[1024], why[64];
        if (!parse_tag_line(line, id, sizeof id, canon, sizeof canon)) continue;
        if (is_bad(canon, why, sizeof why)) {
            g_bad[g_nbad] = xstrdup(id);
            snprintf(bad_canon[g_nbad], 512, "%s", canon);
            snprintf(bad_why[g_nbad], 64, "%s", why);
            g_nbad++;
        }
    }
    fclose(f);

    if (!g_nbad) { printf("没有坏标签，无需清理\n"); return 0; }

    // 2) 从 links 里查本子号
    FILE *fl = fopen(links_path, "r");
    if (!fl) { fprintf(stderr, "打不开 %s\n", links_path); return 1; }
    static char aids[MAX_BAD][2048];
    int n_aids[MAX_BAD] = {0};
    int total_links[MAX_BAD] = {0};
    while (fgets(line, sizeof line, fl)) {
        const char *p = strstr(line, "VALUES('");
        if (!p) continue;
        p += 8;
        const char *aid_end = strchr(p, '\'');
        if (!aid_end) continue;
        const char *tid = aid_end + 3;
        const char *tid_end = strchr(tid, '\'');
        if (!tid_end) continue;
        char id[128];
        size_t n = (size_t)(tid_end - tid);
        if (n >= sizeof id) continue;
        memcpy(id, tid, n); id[n] = 0;
        for (int i = 0; i < g_nbad; i++) {
            if (strcmp(g_bad[i], id)) continue;
            total_links[i]++;
            if (n_aids[i] < 20) {
                size_t used = strlen(aids[i]);
                snprintf(aids[i] + used, sizeof aids[i] - used, "%s%.*s",
                         n_aids[i] ? " " : "", (int)(aid_end - p), p);
                n_aids[i]++;
            }
            break;
        }
    }
    fclose(fl);

    printf("发现坏标签 %d 条：\n", g_nbad);
    for (int i = 0; i < g_nbad; i++)
        printf("  - %s（%s）本子号 %d 个：%s\n", bad_canon[i], bad_why[i], total_links[i], aids[i]);

    if (report) {
        FILE *fr = fopen(report, "w");
        if (fr) {
            fprintf(fr, "原文\t问题\t本子号\n");
            for (int i = 0; i < g_nbad; i++) {
                fprintf(fr, "%s\t%s\t%s", bad_canon[i], bad_why[i], aids[i]);
                if (total_links[i] > n_aids[i]) fprintf(fr, " …(共 %d 部)", total_links[i]);
                fprintf(fr, "\n");
            }
            fclose(fr);
            printf("报告 → %s\n", report);
        }
    }

    if (!apply) { printf("（dry-run，未写文件；加 --apply 执行）\n"); return 0; }

    // 3) 重写三个文件
    const char *paths[3] = {seed_path, links_path, NULL};
    if (strcmp(names_path, "-")) paths[2] = names_path;
    for (int k = 0; k < 3; k++) {
        if (!paths[k]) continue;
        FILE *in = fopen(paths[k], "r");
        if (!in) continue;
        char tmp[1024];
        snprintf(tmp, sizeof tmp, "%s.tmp", paths[k]);
        FILE *out = fopen(tmp, "w");
        if (!out) { fclose(in); continue; }
        int dropped = 0;
        while (fgets(line, sizeof line, in)) {
            char id[128], canon[1024];
            if (parse_tag_line(line, id, sizeof id, canon, sizeof canon) && is_bad_id(id)) { dropped++; continue; }
            if (strncmp(paths[k], seed_path, strlen(seed_path)) && line_refs_bad(line)) { dropped++; continue; }
            if (!strncmp(paths[k], seed_path, strlen(seed_path)) && strstr(line, "tag_name") && line_refs_bad(line)) { dropped++; continue; }
            fputs(line, out);
        }
        fclose(in);
        fclose(out);
        rename(tmp, paths[k]);
        printf("%s：删除 %d 行\n", paths[k], dropped);
    }
    return 0;
}

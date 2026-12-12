// translate_eh —— 标签译名生成（EH 官方译名对齐版）
//
// 为什么是 C：项目工具链统一用 C（harvest / ingest / names_tui / names2sql），不引 Python。
//
// 数据源：EhTagTranslation/Database 的 db.html.json（发布产物，HTTP 直接下）
//   拉取：tools/fetch_ehdb.sh
//   文件里 data[] 是各命名空间（rows/language/parody/character/group/artist/...），
//   每个命名空间下 key（英文标签名）→ {"name":"<p>中文名</p>", ...}
//
// 规则（按优先级）：
//   1. 已有 names.tsv 里的译名：原样保留（人工确认过的优先）
//   2. EH 中文名与我们标签（繁转简后）逐字相同 → 用 EH 名
//   3. 拉丁/特殊标签走 KEYMAP（EH 英文 key → EH 中文名）
//   4. 其余：繁体转简体（tools/data/t2s.tsv 的字表）
//
// 输出三份：
//   names.tsv      id<TAB>zh-CN        给 names2sql 用
//   review.tsv     作品数/原文/拟用译名/来源/备注        给人核对
//   problems.tsv   作品数/原文/当前译名/来源/问题/建议/本子号   有问题的单拉出来
//
// 用法：./translate_eh <seed.sql> <links.sql|-> <names.tsv> <review.tsv> <problems.tsv> [ehdb.json] [t2s.tsv]
#include <cjson/cJSON.h>
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TAGS 200000
#define MAP_CAP  262144   // 2^18，EH 名字 4.8 万、key 4.5 万，够用

static const char *g_ehdb = ".cache/ehdb.json";
static const char *g_t2s_path = "tools/data/t2s.tsv";

// ---------- 小工具 ----------

static void *xmalloc(size_t n) {
    void *p = malloc(n);
    if (!p) { fprintf(stderr, "oom\n"); exit(1); }
    return p;
}

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = xmalloc(n);
    memcpy(p, s, n);
    return p;
}

// ---------- 繁→简（按码点） ----------

static int32_t g_t2s_map[0xA000];   // cp -> cp，0 表示不变

static void load_t2s(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "警告：打不开繁简字表 %s，将不做繁转简\n", path); return; }
    char line[512];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        char *a = line;
        char *b = tab + 1;
        size_t lb = strcspn(b, "\r\n");
        b[lb] = 0;
        // 只处理单码点
        unsigned cp_a, cp_b;
        unsigned char *ua = (unsigned char *)a, *ub = (unsigned char *)b;
        if (ua[0] < 0xE0) continue;   // 非三字节中文，跳过
        cp_a = ((ua[0] & 0x0F) << 12) | ((ua[1] & 0x3F) << 6) | (ua[2] & 0x3F);
        if (ub[0] < 0xE0) continue;
        cp_b = ((ub[0] & 0x0F) << 12) | ((ub[1] & 0x3F) << 6) | (ub[2] & 0x3F);
        if (cp_a < 0xA000 && cp_b < 0xA000 && cp_a != cp_b) {
            g_t2s_map[cp_a] = (int32_t)cp_b;
            n++;
        }
    }
    fclose(f);
    fprintf(stderr, "繁简字表：%d 条\n", n);
}

static void put_utf8(char **out, size_t *o, unsigned cp) {
    char *p = *out;
    if (cp < 0x80) { p[(*o)++] = (char)cp; }
    else if (cp < 0x800) { p[(*o)++] = (char)(0xC0 | (cp >> 6)); p[(*o)++] = (char)(0x80 | (cp & 0x3F)); }
    else { p[(*o)++] = (char)(0xE0 | (cp >> 12)); p[(*o)++] = (char)(0x80 | ((cp >> 6) & 0x3F)); p[(*o)++] = (char)(0x80 | (cp & 0x3F)); }
}

// 繁转简 + 去 emoji（EH 官方名里带 💏👓👘 这种，展示名不要）
static char *simplify(const char *in) {
    size_t cap = strlen(in) * 3 + 8, o = 0;
    char *out = xmalloc(cap);
    const unsigned char *p = (const unsigned char *)in;
    while (*p) {
        unsigned cp = 0; int len = 1;
        if (*p < 0x80) { cp = *p; len = 1; }
        else if ((*p & 0xE0) == 0xC0) { cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F); len = 2; }
        else if ((*p & 0xF0) == 0xE0) { cp = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); len = 3; }
        else if ((*p & 0xF8) == 0xF0) { cp = ((p[0] & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F); len = 4; }
        else { p++; continue; }

        // 丢弃 emoji / 变体选择符 / 零宽连接
        if ((cp >= 0x1F000 && cp <= 0x1FAFF) || (cp >= 0x2600 && cp <= 0x27BF) ||
            cp == 0xFE0F || cp == 0x200D) {
            p += len;
            continue;
        }
        if (cp < 0xA000 && g_t2s_map[cp]) cp = (unsigned)g_t2s_map[cp];
        if (o + 8 > cap) { cap *= 2; out = realloc(out, cap); }
        put_utf8(&out, &o, cp);
        p += len;
    }
    out[o] = 0;
    return out;
}

// ---------- 字符串表（开放寻址） ----------

typedef struct { const char *key; const char *val; } Entry;
typedef struct { Entry *e; unsigned cap; } Map;

static Map g_by_zh;   // EH 中文名 → 自身
static Map g_by_key;  // EH 英文 key → 中文名
static Map g_by_db;   // Danbooru 英文标签 → 中文名
static Map g_by_pv;   // Pixiv 标签（英/日）→ 中文名

static void map_init(Map *m, unsigned cap) {   // cap 必须 2 的幂
    m->e = calloc(cap, sizeof(Entry));
    if (!m->e) { fprintf(stderr, "oom\n"); exit(1); }
    m->cap = cap;
}

static unsigned hash(const char *s) {
    unsigned h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) { h ^= *p; h *= 16777619u; }
    return h;
}

static void map_put(Map *m, const char *k, const char *v) {
    unsigned i = hash(k) & (m->cap - 1);
    for (unsigned n = 0; n < m->cap; n++, i = (i + 1) & (m->cap - 1)) {
        if (!m->e[i].key) { m->e[i].key = k; m->e[i].val = v; return; }
        if (!strcmp(m->e[i].key, k)) return;   // 先到先得（字典按词频降序，先来的更常用）
    }
}

static const char *map_get(Map *m, const char *k) {
    unsigned i = hash(k) & (m->cap - 1);
    for (unsigned n = 0; n < m->cap; n++, i = (i + 1) & (m->cap - 1)) {
        if (!m->e[i].key) return NULL;
        if (!strcmp(m->e[i].key, k)) return m->e[i].val;
    }
    return NULL;
}

static void load_dict_tsv(Map *m, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "提示：没有 %s（可跑 tools/fetch_dicts.sh）\n", path); return; }
    char line[1024];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        char *zh = tab + 1;
        size_t L = strcspn(zh, "\r\n");
        zh[L] = 0;
        if (!line[0] || !zh[0]) continue;
        map_put(m, xstrdup(line), xstrdup(zh));
        n++;
    }
    fclose(f);
    fprintf(stderr, "词典 %s：%d 条\n", path, n);
}

// ---------- HTML 去标签 + 实体 ----------

static char *html_text(const char *in) {
    char *out = xmalloc(strlen(in) + 1);
    size_t o = 0;
    int in_tag = 0;
    for (const char *p = in; *p; p++) {
        if (*p == '<') { in_tag = 1; continue; }
        if (*p == '>') { in_tag = 0; continue; }
        if (in_tag) continue;
        out[o++] = *p;
    }
    out[o] = 0;
    return out;
}

// ---------- KEYMAP：我们的标签 → EH 英文 key ----------

typedef struct { const char *ours; const char *key; } KeyMap;
static const KeyMap KEYMAP[] = {
    {"yaoi", "yaoi"}, {"Vtuber", "vtuber"}, {"VTuber", "vtuber"},
    {"見本", "sample"}, {"扶他zation", "futanarization"},
    {"毛絨絨", "furry"}, {"遮眼", "blindfold"}, {"獸耳", "kemonomimi"},
    {"眼鏡", "glasses"}, {"接吻", "kissing"}, {"和服", "kimono"},
    {"比基尼", "bikini"}, {"糞便", "scat"}, {"昆蟲", "insect"},
    {"喪屍", "zombie"}, {"幽靈", "ghost"}, {"吸血鬼", "vampire"},
    {"精靈", "elf"}, {"黑肉", "dark skin"}, {"黑皮", "dark skin"},
    {"強暴", "rape"}, {"強姦", "rape"}, {"輪奸", "gang rape"},
    {"調教", "bdsm"}, {"束縛", "bondage"}, {"巫女", "miko"},
    {"女僕", "maid"}, {"修女", "nun"}, {"護士", "nurse"},
    {"死庫水", "school swimsuit"}, {"學校泳裝", "school swimsuit"},
    {"緊身衣", "leotard"}, {"乳膠衣", "latex"}, {"乳環", "nipple piercing"},
    {"穿刺", "piercing"}, {"人體彩繪", "body writing"}, {"身體寫字", "body writing"},
    {"懷孕", "pregnant"}, {"受孕", "impregnation"}, {"熟女", "milf"},
    {"正太", "shotacon"}, {"獸交", "bestiality"}, {"亂倫", "incest"},
    {"雙胞胎", "twins"}, {"侄女", "niece"}, {"教師", "teacher"},
    {"啦啦隊", "cheerleader"}, {"泳裝", "swimsuit"}, {"高跟鞋", "high heels"},
    {"手套", "gloves"}, {"項圈", "collar"}, {"催眠", "mind control"},
    {"藥物", "drugs"}, {"觸手", "tentacles"}, {"女巨人", "giantess"},
    {"迷你女孩", "minigirl"}, {"乳頭交", "nipple fuck"},
    {"著衣乳交", "clothed paizuri"}, {"獵奇", "guro"}, {"截肢", "amputee"},
    {"虐待", "torture"}, {"虐殺", "snuff"}, {"塞口器", "gag"},
    {"墮落", "corruption"}, {"NTR", "netorare"}, {"ntr", "netorare"},
    {"出軌", "cheating"}, {"援交", "prostitution"}, {"性勒索", "blackmail"},
    {"偷拍", "voyeurism"}, {"隱蔽做愛", "hidden sex"}, {"隱藏做愛", "hidden sex"},
    {"野外露出", "exhibitionism"}, {"露出", "exhibitionism"}, {"拍攝", "filming"},
    {"角色扮演", "cosplay"}, {"cosplay", "cosplay"}, {"Cosplay", "cosplay"},
};

// 少量固定译法（EH 没有对应词条，但含义明确）
typedef struct { const char *ours; const char *zh; } Alias;
static const Alias ALIAS[] = {
    {"cg", "CG"}, {"CG", "CG"}, {"3d", "3D"}, {"3D", "3D"},
    {"sex", "性爱"}, {"SEX", "性爱"}, {"futa", "扶他"},
    {"bbw", "BBW"}, {"BBW", "BBW"}, {"ts", "TS"}, {"TS", "TS"},
    {"sm", "SM"}, {"SM", "SM"}, {"jk", "JK"}, {"JK", "JK"},
    {"ol", "OL"}, {"OL", "OL"},
    {"girl", "女孩"}, {"apparel", "服饰"},
    {"vaginal", "阴道性交"},
};

// 字典能命中、但直接采用会译错的标签（语义可疑或缩写）。
// 这些一律保留原文并进问题清单，附上字典给出的候选，等人工定。
typedef struct { const char *ours; const char *note; } Doubtful;
static const Doubtful DOUBTFUL[] = {
    {"gang", "Danbooru 给「不良集团」，但本库只有 1 部，疑似 gangbang（轮奸）缩写"},
    {"low", "Pixiv 给「低」，词义不明确，疑似画质/视角缩写"},
    {"multiple", "Pixiv 给「多数」，疑似 multiple partners/penises 的截断"},
    {"full-packaged", "EH 有 full-packaged futanari = 有蛋扶她，本条疑似截断"},
    {"ntl", "无词典命中，疑似 NTR 拼错"},
    {"Byron", "无词典命中，疑似画师/人名"},
};

static const char *lookup_doubt(const char *canon, const char **note) {
    for (size_t i = 0; i < sizeof DOUBTFUL / sizeof DOUBTFUL[0]; i++)
        if (!strcmp(DOUBTFUL[i].ours, canon)) { *note = DOUBTFUL[i].note; return canon; }
    return NULL;
}

static const char *lookup_alias(const char *canon) {
    for (size_t i = 0; i < sizeof ALIAS / sizeof ALIAS[0]; i++)
        if (!strcmp(ALIAS[i].ours, canon)) return ALIAS[i].zh;
    return NULL;
}

static const char *lookup_keymap(const char *canon) {
    for (size_t i = 0; i < sizeof KEYMAP / sizeof KEYMAP[0]; i++)
        if (!strcmp(KEYMAP[i].ours, canon)) return KEYMAP[i].key;
    return NULL;
}

// ---------- 输入 ----------

typedef struct { char *id; char *canon; int count; } Tag;
typedef struct { char *id; char *name; } Named;
typedef struct { char *aid; char *tid; } Link;

static Tag g_tags[MAX_TAGS];
static int g_ntags;
static Named *g_named;
static int g_nnamed;
static Link *g_links;
static int g_nlinks;

static void load_seed(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "打不开 %s\n", path); exit(1); }
    char line[8192];
    while (fgets(line, sizeof line, f) && g_ntags < MAX_TAGS) {
        char *p = strstr(line, "INSERT OR IGNORE INTO tag(id,canonical,kind) VALUES('");
        if (!p) continue;
        char *id = p + strlen("INSERT OR IGNORE INTO tag(id,canonical,kind) VALUES('");
        char *id_end = strchr(id, '\'');
        if (!id_end) continue;
        char *canon = id_end + 3;   // 跳过 ,' 
        char *canon_end = strstr(canon, "','");
        if (!canon_end) continue;
        char *count_p = strstr(canon_end, "-- ");
        if (!count_p) continue;
        *id_end = 0;
        *canon_end = 0;
        g_tags[g_ntags].id = xstrdup(id);
        g_tags[g_ntags].canon = xstrdup(canon);
        g_tags[g_ntags].count = atoi(count_p + 3);
        g_ntags++;
    }
    fclose(f);
    fprintf(stderr, "seed：%d 个标签\n", g_ntags);
}

static void load_names(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    size_t cap = 1024;
    g_named = xmalloc(cap * sizeof(Named));
    while (fgets(line, sizeof line, f)) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        size_t L = strcspn(tab + 1, "\r\n");
        tab[1 + L] = 0;
        if (g_nnamed == (int)cap) { cap *= 2; g_named = realloc(g_named, cap * sizeof(Named)); }
        g_named[g_nnamed].id = xstrdup(line);
        g_named[g_nnamed].name = xstrdup(tab + 1);
        g_nnamed++;
    }
    fclose(f);
}

static void load_links(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    size_t cap = 4096;
    g_links = xmalloc(cap * sizeof(Link));
    while (fgets(line, sizeof line, f)) {
        char *p = strstr(line, "tag_link(aid,tag_id");
        if (!p) continue;
        char *v = strstr(line, "VALUES('");
        if (!v) continue;
        v += 8;
        char *aid_end = strchr(v, '\'');
        if (!aid_end) continue;
        char *tid = aid_end + 3;   // ',' 后
        char *tid_end = strchr(tid, '\'');
        if (!tid_end) continue;
        *aid_end = 0;
        *tid_end = 0;
        if (g_nlinks == (int)cap) { cap *= 2; g_links = realloc(g_links, cap * sizeof(Link)); }
        g_links[g_nlinks].aid = xstrdup(v);
        g_links[g_nlinks].tid = xstrdup(tid);
        g_nlinks++;
    }
    fclose(f);
    fprintf(stderr, "links：%d 条关联\n", g_nlinks);
}

static const char *named_get(const char *id) {
    for (int i = 0; i < g_nnamed; i++)
        if (!strcmp(g_named[i].id, id)) return g_named[i].name;
    return NULL;
}

// ---------- EH 词库 ----------

static void load_eh(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "缺 EH 词库 %s（先跑 tools/fetch_ehdb.sh）\n", path); exit(1); }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = xmalloc((size_t)sz + 1);
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { fprintf(stderr, "读 EH 词库失败\n"); exit(1); }
    buf[sz] = 0;
    fclose(f);

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) { fprintf(stderr, "EH 词库 JSON 解析失败\n"); exit(1); }
    cJSON *data = cJSON_GetObjectItem(root, "data");
    int nzh = 0, nkey = 0;
    cJSON *ns;
    cJSON_ArrayForEach(ns, data) {
        cJSON *nsname = cJSON_GetObjectItem(ns, "namespace");
        if (!nsname || !cJSON_IsString(nsname)) continue;
        const char *name = nsname->valuestring;
        if (!strcmp(name, "rows")) continue;
        int is_meta = !strcmp(name, "parody") || !strcmp(name, "character") ||
                      !strcmp(name, "group") || !strcmp(name, "artist") || !strcmp(name, "cosplayer");
        cJSON *tags = cJSON_GetObjectItem(ns, "data");
        cJSON *it;
        cJSON_ArrayForEach(it, tags) {
            cJSON *nm = cJSON_GetObjectItem(it, "name");
            if (!nm || !cJSON_IsString(nm)) continue;
            char *plain = html_text(nm->valuestring);
            char *simp = simplify(plain);
            free(plain);
            if (!simp[0]) { free(simp); continue; }
            map_put(&g_by_zh, xstrdup(simp), xstrdup(simp));   // 中文名 → 自身
            nzh++;
            if (!is_meta) { map_put(&g_by_key, xstrdup(it->string), xstrdup(simp)); nkey++; }
            free(simp);
        }
    }
    cJSON_Delete(root);
    fprintf(stderr, "EH 词库：%d 条中文名，%d 个英文 key\n", nzh, nkey);
}

// ---------- 问题检测 ----------

static int has_separator(const char *s) {
    if (strstr(s, "\\n") || strstr(s, "\\r")) return 1;
    for (const char *p = s; *p; p++)
        if (*p == ',' || *p == '\n' || *p == '\r' || *p == '\t') return 1;
    return 0;
}

// 这些拉丁/代号标签本身就是规范写法（Comic Market 场次、CG、3D、SM…），
// 不是"没命中"，不该进问题清单。
static int known_latin(const char *s) {
    static const char *ok[] = {"CG", "CG集", "CG圖集", "3D", "SM", "TS", "BL", "BBW",
                               "JK", "OL", "BBC", "NTR", "NTU", "VTuber", "Vtuber",
                               "AI生成", "AI繪圖", "AI繪畫", "AI翻譯", "AI绘图", "ai", "AI"};
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++)
        if (!strcmp(ok[i], s)) return 1;
    if (s[0] == 'C') {   // C76 / C93 / C108 …
        int all = 1;
        for (const char *p = s + 1; *p; p++) if (!isdigit((unsigned char)*p)) { all = 0; break; }
        if (all) return 1;
    }
    return 0;
}

static int all_latin(const char *s) {
    int any = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p >= 0x80) return 0;               // 有中文就不是
        if (isalnum(*p) || *p == ' ' || *p == '.' || *p == '_' || *p == '+' || *p == '&' || *p == '/' || *p == '-') { any = 1; continue; }
        return 0;
    }
    return any;
}

int main(int argc, char **argv) {
    if (argc < 6) {
        fprintf(stderr, "用法: %s <seed.sql> <links.sql|-> <names.tsv> <review.tsv> <problems.tsv> [ehdb.json] [t2s.tsv]\n", argv[0]);
        return 1;
    }
    if (argc > 6) g_ehdb = argv[6];
    if (argc > 7) g_t2s_path = argv[7];

    map_init(&g_by_zh, 1u << 18);
    map_init(&g_by_key, 1u << 14);
    map_init(&g_by_db, 1u << 20);
    map_init(&g_by_pv, 1u << 19);

    load_t2s(g_t2s_path);
    load_seed(argv[1]);
    load_names(argv[3]);
    if (strcmp(argv[2], "-")) load_links(argv[2]);
    load_eh(g_ehdb);
    load_dict_tsv(&g_by_db, ".cache/danbooru.tsv");
    load_dict_tsv(&g_by_pv, ".cache/pixiv.tsv");

    // 1) 逐条定名
    typedef struct { const char *id, *canon, *name, *src; int count; int eh; int resolved; int doubt; const char *dnote; } Row;
    Row *rows = xmalloc(sizeof(Row) * (size_t)g_ntags);
    for (int i = 0; i < g_ntags; i++) {
        const char *canon = g_tags[i].canon;
        char *simp = simplify(canon);
        const char *name = NULL;
        static char src[64];
        const char *existing = named_get(g_tags[i].id);
        int eh_hit = 0;
        const char *hit_zh = map_get(&g_by_zh, simp);
        if (hit_zh) eh_hit = 1;
        const char *key = lookup_keymap(canon);
        if (!key) key = lookup_keymap(simp);
        const char *hit_key = key ? map_get(&g_by_key, key) : NULL;
        if (hit_key) eh_hit = 1;
        const char *alias = lookup_alias(canon);
        if (!alias) alias = lookup_alias(simp);
        const char *hit_db = map_get(&g_by_db, canon);
        if (!hit_db) hit_db = map_get(&g_by_db, simp);
        const char *hit_pv = hit_db ? NULL : map_get(&g_by_pv, canon);
        if (!hit_pv && !hit_db) hit_pv = map_get(&g_by_pv, simp);

        const char *doubt_note = NULL;
        int doubtful = lookup_doubt(canon, &doubt_note) != NULL;
        if (doubtful) { name = canon; snprintf(src, sizeof src, "原文"); }
        else if (existing) { name = existing; snprintf(src, sizeof src, "已有"); }
        else if (alias) { name = alias; snprintf(src, sizeof src, "词表"); }
        else if (hit_zh) { name = hit_zh; snprintf(src, sizeof src, "EH一致"); }
        else if (hit_key) { name = hit_key; snprintf(src, sizeof src, "EH·%s", key); }
        else if (hit_db) { name = hit_db; snprintf(src, sizeof src, "Danbooru"); }
        else if (hit_pv) { name = hit_pv; snprintf(src, sizeof src, "Pixiv"); }
        if (!name) {
            name = simp;
            snprintf(src, sizeof src, "%s", strcmp(canon, simp) ? "繁转简" : "原文");
        }
        rows[i].id = g_tags[i].id;
        rows[i].canon = canon;
        rows[i].name = name;
        rows[i].src = xstrdup(src);
        rows[i].count = g_tags[i].count;
        rows[i].eh = eh_hit;
        rows[i].resolved = (existing != NULL) || (alias != NULL) || eh_hit || (hit_db != NULL) || (hit_pv != NULL);
        rows[i].doubt = doubtful;
        rows[i].dnote = doubt_note;
    }

    // 2) 同名**不算冲突**：同一个中文名可以对应多个 canonical（NTR/ntr、CG/cg 这类
    //    大小写或异体写法就是同一个概念），一条都不排除。

    // 3) 写 names.tsv / review.tsv / problems.tsv
    char names_tmp[1024];
    snprintf(names_tmp, sizeof names_tmp, "%s.tmp", argv[3]);
    FILE *fn = fopen(names_tmp, "w");
    FILE *fr = fopen(argv[4], "w");
    FILE *fp = fopen(argv[5], "w");
    if (!fn || !fr || !fp) { fprintf(stderr, "写文件失败\n"); return 1; }
    fprintf(fr, "作品数\t原文\t拟用译名\t来源\t备注\n");
    fprintf(fp, "作品数\t原文\t当前译名\t来源\t问题\t建议\t本子号\n");

    int named_n = 0, prob_n = 0;
    for (int i = 0; i < g_ntags; i++) {
        char reasons[256] = "", hint[256] = "";
        if (rows[i].doubt) {
            snprintf(reasons, sizeof reasons, "译名存疑，暂保留原文");
            snprintf(hint, sizeof hint, "%s", rows[i].dnote ? rows[i].dnote : "");
        } else
        if (!strcmp(rows[i].canon, "vaginal")) {
            snprintf(reasons, sizeof reasons, "译名有争议：字典=阴道性交，但本库 12 部全部同时带「出產」");
            snprintf(hint, sizeof hint, "按字典取「阴道性交」，如果本库语境是分娩改成「顺产」");
        } else if (has_separator(rows[i].canon)) {
            snprintf(reasons, sizeof reasons, "含分隔符（多条标签被塞进一条）");
            snprintf(hint, sizeof hint, "入库前拆开");
        } else if (all_latin(rows[i].canon) && !known_latin(rows[i].canon) &&
                   (!rows[i].resolved || !strcmp(rows[i].name, rows[i].canon))) {
            snprintf(reasons, sizeof reasons, "纯拉丁标签，EH 与词表都没命中");
            snprintf(hint, sizeof hint, "保留原文，等人工确认");
        } else if (strlen(rows[i].canon) > 30) {
            snprintf(reasons, sizeof reasons, "过长");
            snprintf(hint, sizeof hint, "检查是否被拼接");
        }
        fprintf(fr, "%d\t%s\t%s\t%s\t%s\n", rows[i].count, rows[i].canon, rows[i].name,
                rows[i].src, reasons);

        if (reasons[0]) {
            char aids[1024] = "";
            int shown = 0, total = 0;
            for (int k = 0; k < g_nlinks; k++) {
                if (strcmp(g_links[k].tid, rows[i].id)) continue;
                total++;
                if (shown < 20) {
                    if (aids[0]) strncat(aids, " ", sizeof aids - strlen(aids) - 1);
                    strncat(aids, g_links[k].aid, sizeof aids - strlen(aids) - 1);
                    shown++;
                }
            }
            if (total > shown) {
                char tail[64];
                snprintf(tail, sizeof tail, " …(共 %d 部)", total);
                strncat(aids, tail, sizeof aids - strlen(aids) - 1);
            }
            fprintf(fp, "%d\t%s\t%s\t%s\t%s\t%s\t%s\n", rows[i].count, rows[i].canon, rows[i].name,
                    rows[i].src, reasons, hint, aids);
            prob_n++;
        }

        fprintf(fn, "%s\t%s\n", rows[i].id, rows[i].name);
        named_n++;
    }
    fclose(fn);
    fclose(fr);
    fclose(fp);
    rename(names_tmp, argv[3]);
    printf("标签 %d 个，写入译名 %d 条，问题 %d 条\n", g_ntags, named_n, prob_n);
    printf("names   → %s\nreview  → %s\n问题清单 → %s\n", argv[3], argv[4], argv[5]);
    return 0;
}

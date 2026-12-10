// JMNeXt 标签本地化 TUI
//
// 读取 sources/jm/seed.sql（或任意由 ingest 生成的种子），列出全部标签与出现次数，
// 在终端里逐条填写译名，实时写入 names.tsv（id<TAB>译名），随时退出随时续。
//
// 设计目标：给不写代码的同学用 —— 打开就能按提示操作，不需要懂 SQL 或 git。
//
// 编译：make names_tui
// 运行：./names_tui ../../sources/jm/seed.sql ../../sources/jm/names.tsv

#define _GNU_SOURCE
#include <locale.h>
#include <ncurses.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef struct {
    char *id;
    char *canon;
    char *name;   // 译名，NULL 表示未译
    long count;
} Tag;

static Tag *tags = NULL;
static int ntags = 0, cap_tags = 0;
static int *view = NULL;      // 当前可见的索引
static int nview = 0;
static int sel = 0, top = 0;
static char search[128] = "";
static int only_untranslated = 1;
static const char *names_path = NULL;
static int dirty = 0;

static void die(const char *m) {
    endwin();
    fprintf(stderr, "%s\n", m);
    exit(1);
}

static char *xstrdup(const char *s) {
    char *p = strdup(s);
    if (!p) die("out of memory");
    return p;
}

static void add_tag(const char *id, const char *canon, long count) {
    if (ntags == cap_tags) {
        cap_tags = cap_tags ? cap_tags * 2 : 256;
        tags = realloc(tags, (size_t)cap_tags * sizeof(Tag));
    }
    tags[ntags].id = xstrdup(id);
    tags[ntags].canon = xstrdup(canon);
    tags[ntags].name = NULL;
    tags[ntags].count = count;
    ntags++;
}

static void load_seed(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) die("打不开种子文件（先用 tools/ingest 生成 seed.sql）");
    char line[8192];
    while (fgets(line, sizeof line, f)) {
        char *p = strstr(line, "INSERT OR IGNORE INTO tag(");
        if (!p) continue;
        char *v = strstr(p, "VALUES('");
        if (!v) continue;
        v += 8;
        char *id_end = strchr(v, '\'');
        if (!id_end) continue;
        *id_end = 0;
        char *c1 = id_end + 3;              // 跳过 ',' 后是 canonical
        char *c_end = strchr(c1, '\'');
        if (!c_end) continue;
        *c_end = 0;
        long count = 0;
        char *cm = strstr(c_end + 1, "-- ");
        if (cm) count = atol(cm + 3);
        add_tag(v, c1, count);
    }
    fclose(f);
}

static void load_names(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[4096];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        const char *id = line;
        const char *name = tab + 1;
        for (int i = 0; i < ntags; i++)
            if (!strcmp(tags[i].id, id)) { free(tags[i].name); tags[i].name = xstrdup(name); break; }
    }
    fclose(f);
}

static void save_names(void) {
    FILE *f = fopen(names_path, "w");
    if (!f) return;
    for (int i = 0; i < ntags; i++)
        if (tags[i].name && tags[i].name[0]) fprintf(f, "%s\t%s\n", tags[i].id, tags[i].name);
    fclose(f);
    dirty = 0;
}

static int translated_count(void) {
    int n = 0;
    for (int i = 0; i < ntags; i++)
        if (tags[i].name && tags[i].name[0]) n++;
    return n;
}

static int matches(int i) {
    if (only_untranslated && tags[i].name && tags[i].name[0]) return 0;
    if (search[0] && !strcasestr(tags[i].canon, search)) return 0;
    return 1;
}

static void rebuild_view(void) {
    nview = 0;
    view = realloc(view, (size_t)(ntags ? ntags : 1) * sizeof(int));
    for (int i = 0; i < ntags; i++)
        if (matches(i)) view[nview++] = i;
    if (sel >= nview) sel = nview > 0 ? nview - 1 : 0;
    if (sel < 0) sel = 0;
}

static char *prompt_line(const char *prompt, const char *initial) {
    static char buf[1024];
    snprintf(buf, sizeof buf, "%s", initial ? initial : "");
    echo();
    curs_set(1);
    move(LINES - 1, 0);
    clrtoeol();
    attron(A_BOLD);
    mvprintw(LINES - 1, 0, "%s", prompt);
    attroff(A_BOLD);
    mvprintw(LINES - 1, (int)strlen(prompt), "%s", buf);
    move(LINES - 1, (int)strlen(prompt) + (int)strlen(buf));
    int ch;
    size_t len = strlen(buf);
    while ((ch = getch()) != '\n' && ch != '\r' && ch != ERR) {
        if (ch == 27) { buf[0] = 0; break; }
        if ((ch == KEY_BACKSPACE || ch == 127) && len > 0) {
            buf[--len] = 0;
        } else if (ch >= 32 && ch < 256 && len < sizeof buf - 1) {
            buf[len++] = (char)ch;
            buf[len] = 0;
        }
        move(LINES - 1, (int)strlen(prompt));
        clrtoeol();
        mvprintw(LINES - 1, (int)strlen(prompt), "%s", buf);
        move(LINES - 1, (int)strlen(prompt) + (int)strlen(buf));
    }
    noecho();
    curs_set(0);
    return buf;
}

static void draw(void) {
    rebuild_view();
    erase();
    int translated = translated_count();
    attron(A_REVERSE);
    mvprintw(0, 0, " JMNeXt 标签本地化   已译 %d/%d   筛选: %s%s ", translated, ntags,
             only_untranslated ? "未译" : "全部", search[0] ? "  搜索中" : "");
    clrtoeol();
    attroff(A_REVERSE);

    int rows = LINES - 3;
    if (sel < top) top = sel;
    if (sel >= top + rows) top = sel - rows + 1;

    for (int r = 0; r < rows && top + r < nview; r++) {
        int i = view[top + r];
        int y = r + 1;
        if (top + r == sel) attron(A_REVERSE);
        char mark = (tags[i].name && tags[i].name[0]) ? '*' : ' ';
        mvprintw(y, 1, "%c %6ld  %-28s", mark, tags[i].count, tags[i].canon);
        if (tags[i].name && tags[i].name[0]) {
            attroff(A_REVERSE);
            attron(COLOR_PAIR(1));
            printw(" → %s", tags[i].name);
            attroff(COLOR_PAIR(1));
            if (top + r == sel) attron(A_REVERSE);
        }
        clrtoeol();
        if (top + r == sel) attroff(A_REVERSE);
    }
    if (nview == 0) mvprintw(1, 2, "（没有匹配的标签；按 t 显示全部）");

    attron(A_DIM);
    mvprintw(LINES - 2, 0, "j/k 移动  Enter 填写译名  t 全部/未译  / 搜索  n 下一个未译  q 保存退出  第 %d/%d 条", sel + 1, nview);
    clrtoeol();
    attroff(A_DIM);
    move(0, 0);
    refresh();
}

static void next_untranslated(void) {
    for (int k = 1; k <= nview; k++) {
        int idx = (sel + k) % (nview ? nview : 1);
        int i = view[idx];
        if (!(tags[i].name && tags[i].name[0])) { sel = idx; return; }
    }
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "用法: %s <seed.sql> <names.tsv>\n", argv[0]);
        return 2;
    }
    setlocale(LC_ALL, "");
    load_seed(argv[1]);
    names_path = argv[2];
    load_names(names_path);

    initscr();
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    curs_set(0);
    if (has_colors()) {
        start_color();
        init_pair(1, COLOR_GREEN, -1);
    }

    int ch;
    while ((ch = getch()) != 'q') {
        switch (ch) {
            case 'j': case KEY_DOWN:
                if (sel + 1 < nview) sel++;
                break;
            case 'k': case KEY_UP:
                if (sel > 0) sel--;
                break;
            case KEY_NPAGE: sel += LINES - 4; if (sel >= nview) sel = nview ? nview - 1 : 0; break;
            case KEY_PPAGE: sel -= LINES - 4; if (sel < 0) sel = 0; break;
            case 't':
                only_untranslated = !only_untranslated;
                sel = top = 0;
                break;
            case 'n':
                next_untranslated();
                break;
            case '/': {
                char *q = prompt_line("搜索: ", search);
                snprintf(search, sizeof search, "%s", q);
                sel = top = 0;
                break;
            }
            case 'g': sel = top = 0; break;
            case 'G': sel = nview ? nview - 1 : 0; break;
            case '\n': case '\r': case KEY_ENTER: {
                if (nview == 0) break;
                int i = view[sel];
                char label[256];
                snprintf(label, sizeof label, "译名[%s]: ", tags[i].canon);
                char *v = prompt_line(label, tags[i].name);
                if (v[0]) {
                    free(tags[i].name);
                    tags[i].name = xstrdup(v);
                    dirty = 1;
                    save_names();
                    next_untranslated();
                }
                break;
            }
            default: break;
        }
        draw();
    }
    save_names();
    endwin();
    printf("已保存 %s（%d/%d 已译）\n", names_path, translated_count(), ntags);
    return 0;
}

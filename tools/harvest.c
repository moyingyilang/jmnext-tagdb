// JMNeXt 主动标签采集器（C 版）
//
// 为什么是 C：用户要求；采集本身是网络 I/O 密集，任何一个成熟实现都能跑满
// 4 个并发连接，语言选型对吞吐影响很小，但 C 版本没有解释器启动/依赖问题。
//
// 数据流：
//   主机发现（BytePlus 清单，AES-256-ECB + md5 密钥）
//     → latest 列表分页拿 aid
//     → album 详情拿 tags（列表接口不带 tags，这是站点设计）
//     → SQLite 去重/待打包
//     → jsonl.gz 按 sha256 命名，落 inbox/<日期>/
//     → 可选 git 提交到私有数据仓库
//
// 依赖：libcurl libssl libcjson libsqlite3 zlib
// 编译：见同目录 Makefile
//
// 用法：./harvest --limit 500 --pages 20 --workers 4 [--commit]

#define _GNU_SOURCE
#include <curl/curl.h>
#include <cjson/cJSON.h>
#include <openssl/evp.h>
#include <sqlite3.h>
#include <zlib.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TOKEN_SEED     "185Hcomic3PAPP7R"
#define TOKEN_SEED_ALT "18comicAPPContent"
#define HOST_SEED      "diosfjckwpqpdfjkvnqQjsik"
#define CLIENT_VERSION "2.1.14"
#define UA             "okhttp/4.12.0"

static const char *HOST_SOURCES[] = {
    "https://rup4a04-c01.tos-ap-southeast-1.bytepluses.com/newsvr-2025.txt",
    "https://rup4a04-c02.tos-cn-hongkong.bytepluses.com/newsvr-2025.txt",
};

// ---------- 小工具 ----------

static void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static char *xstrdup(const char *s) {
    char *p = strdup(s);
    if (!p) die("out of memory");
    return p;
}

// 十六进制小写
static void hex_digest(const unsigned char *d, size_t n, char *out) {
    static const char *H = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2] = H[d[i] >> 4];
        out[i * 2 + 1] = H[d[i] & 15];
    }
    out[n * 2] = '\0';
}

// md5(字符串) 的小写十六进制，32 字节 + NUL
static void md5_hex(const char *in, char out[33]) {
    unsigned char d[16];
    unsigned int len = 0;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_md5(), NULL);
    EVP_DigestUpdate(ctx, in, strlen(in));
    EVP_DigestFinal_ex(ctx, d, &len);
    EVP_MD_CTX_free(ctx);
    hex_digest(d, 16, out);
}

static void sha256_hex(const unsigned char *in, size_t n, char out[65]) {
    unsigned char d[32];
    unsigned int len = 0;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), NULL);
    EVP_DigestUpdate(ctx, in, n);
    EVP_DigestFinal_ex(ctx, d, &len);
    EVP_MD_CTX_free(ctx);
    hex_digest(d, 32, out);
}

// base64 解码（标准字母表，允许尾部换行）；失败返回 -1
static int b64_decode(const char *in, size_t inlen, unsigned char **out, size_t *outlen) {
    size_t cap = inlen / 4 * 3 + 3;
    unsigned char *buf = malloc(cap);
    if (!buf) return -1;
    size_t o = 0;
    int quart[4], qi = 0;
    for (size_t i = 0; i < inlen; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '=' ) { quart[qi++] = -2; }
        else if (c >= 'A' && c <= 'Z') quart[qi++] = c - 'A';
        else if (c >= 'a' && c <= 'z') quart[qi++] = c - 'a' + 26;
        else if (c >= '0' && c <= '9') quart[qi++] = c - '0' + 52;
        else if (c == '+') quart[qi++] = 62;
        else if (c == '/') quart[qi++] = 63;
        else continue;  // 空白/换行
        if (qi == 4) {
            int pad = 0;
            if (quart[2] == -2) pad = 2;
            else if (quart[3] == -2) pad = 1;
            int v = (quart[0] << 18) | (quart[1] << 12) | ((quart[2] < 0 ? 0 : quart[2]) << 6) |
                    (quart[3] < 0 ? 0 : quart[3]);
            buf[o++] = (v >> 16) & 0xFF;
            if (pad < 2) buf[o++] = (v >> 8) & 0xFF;
            if (pad < 1) buf[o++] = v & 0xFF;
            qi = 0;
        }
    }
    *out = buf;
    *outlen = o;
    return 0;
}

// AES-256-ECB/PKCS5Padding 解密；key 为 32 字符字符串（按 UTF-8 取 32 字节）
static char *aes_decrypt(const unsigned char *cipher, size_t clen, const char *keyhex) {
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    unsigned char *out = malloc(clen + 16);
    int outl = 0, tmpl = 0;
    EVP_DecryptInit_ex(ctx, EVP_aes_256_ecb(), NULL, (const unsigned char *)keyhex, NULL);
    EVP_CIPHER_CTX_set_padding(ctx, 1);
    if (EVP_DecryptUpdate(ctx, out, &outl, cipher, (int)clen) != 1 ||
        EVP_DecryptFinal_ex(ctx, out + outl, &tmpl) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        free(out);
        return NULL;
    }
    EVP_CIPHER_CTX_free(ctx);
    outl += tmpl;
    out[outl] = '\0';
    return (char *)out;
}

// 解密「密文 base64 文本」，密钥 = md5(时间戳 + seed)
static char *decrypt_api_data(const char *b64, long ts, const char *seed) {
    unsigned char *raw = NULL;
    size_t rawlen = 0;
    if (b64_decode(b64, strlen(b64), &raw, &rawlen) != 0) return NULL;
    if (rawlen == 0 || rawlen % 16 != 0) { free(raw); return NULL; }
    char key[33];
    char buf[64];
    snprintf(buf, sizeof buf, "%ld%s", ts, seed);
    md5_hex(buf, key);
    char *plain = aes_decrypt(raw, rawlen, key);
    free(raw);
    if (!plain) return NULL;
    // 去掉首尾空白
    char *s = plain;
    while (*s == ' ' || *s == '\n' || *s == '\r' || *s == '\t') s++;
    char *e = plain + strlen(plain);
    while (e > s && (e[-1] == ' ' || e[-1] == '\n' || e[-1] == '\r' || e[-1] == '\t')) e--;
    *e = '\0';
    if (s != plain) memmove(plain, s, strlen(s) + 1);
    return plain;
}


// 全局节流：用户要求「一秒两个本子」，即所有请求合计 ≤2 次/秒。
// workers 可以开多个，但真正的节奏由这里卡住，避免把站点打疼。
static pthread_mutex_t g_throttle_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_next_slot_us = 0;

static void throttle_wait(void) {
    const int64_t interval_us = 500 * 1000;  // 2 req/s
    pthread_mutex_lock(&g_throttle_mu);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t now_us = (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
    if (g_next_slot_us < now_us) g_next_slot_us = now_us;
    int64_t slot = g_next_slot_us;
    g_next_slot_us += interval_us;
    pthread_mutex_unlock(&g_throttle_mu);
    int64_t wait_us = slot - now_us;
    if (wait_us > 0) usleep((useconds_t)wait_us);
}

// ---------- HTTP ----------

typedef struct {
    char *data;
    size_t len;
} Buf;

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
    Buf *b = ud;
    size_t n = size * nmemb;
    char *p = realloc(b->data, b->len + n + 1);
    if (!p) return 0;
    b->data = p;
    memcpy(b->data + b->len, ptr, n);
    b->len += n;
    b->data[b->len] = '\0';
    return n;
}

struct curl_slist *common_headers(long ts) {
    char token[33], tp[64];
    char buf[64];
    snprintf(buf, sizeof buf, "%ld%s", ts, TOKEN_SEED);
    md5_hex(buf, token);
    snprintf(tp, sizeof tp, "%ld,%s", ts, CLIENT_VERSION);
    struct curl_slist *h = NULL;
    char line[128];
    snprintf(line, sizeof line, "Token: %s", token);
    h = curl_slist_append(h, line);
    snprintf(line, sizeof line, "Tokenparam: %s", tp);
    h = curl_slist_append(h, line);
    h = curl_slist_append(h, "Accept: application/json, text/plain, */*");
    snprintf(line, sizeof line, "User-Agent: %s", UA);
    h = curl_slist_append(h, line);
    return h;
}

// 同步 GET，成功返回 0 并填充 buf（调用方 free）
static int http_get(const char *url, struct curl_slist *headers, Buf *buf, long *status) {
    CURL *ch = curl_easy_init();
    if (!ch) return -1;
    memset(buf, 0, sizeof *buf);
    curl_easy_setopt(ch, CURLOPT_URL, url);
    curl_easy_setopt(ch, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(ch, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(ch, CURLOPT_WRITEDATA, buf);
    curl_easy_setopt(ch, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(ch, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(ch, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(ch, CURLOPT_NOSIGNAL, 1L);
    CURLcode rc = curl_easy_perform(ch);
    long code = 0;
    curl_easy_getinfo(ch, CURLINFO_RESPONSE_CODE, &code);
    if (status) *status = code;
    curl_easy_cleanup(ch);
    if (rc != CURLE_OK) {
        free(buf->data);
        memset(buf, 0, sizeof *buf);
        return -1;
    }
    return 0;
}

// ---------- 主机发现 ----------

typedef struct {
    char **hosts;
    int n;
    int idx;
    int fails[16];
} Api;

static int host_discover(Api *api) {
    api->hosts = calloc(16, sizeof(char *));
    if (!api->hosts) return -1;
    for (size_t s = 0; s < sizeof HOST_SOURCES / sizeof *HOST_SOURCES; s++) {
        Buf b;
        long status;
        struct curl_slist *h = NULL;
        h = curl_slist_append(h, "User-Agent: curl/8");
        if (http_get(HOST_SOURCES[s], h, &b, &status) != 0 || status != 200 || b.len == 0) {
            curl_slist_free_all(h);
            continue;
        }
        curl_slist_free_all(h);
        char key[33];
        md5_hex(HOST_SEED, key);
        unsigned char *raw = NULL;
        size_t rawlen = 0;
        if (b64_decode(b.data, b.len, &raw, &rawlen) != 0 || rawlen == 0) { free(b.data); continue; }
        char *plain = aes_decrypt(raw, rawlen, key);
        free(raw);
        free(b.data);
        if (!plain) continue;
        cJSON *j = cJSON_Parse(plain);
        free(plain);
        if (!j) continue;
        cJSON *servers = cJSON_GetObjectItem(j, "Server");
        int count = 0;
        if (cJSON_IsArray(servers)) {
            cJSON *it;
            cJSON_ArrayForEach(it, servers) {
                if (!cJSON_IsString(it) || count >= 16) continue;
                const char *h0 = it->valuestring;
                char *full = malloc(strlen(h0) + 16);
                if (strstr(h0, "://")) sprintf(full, "%s", h0);
                else sprintf(full, "https://%s", h0);
                size_t L = strlen(full);
                while (L > 0 && full[L - 1] == '/') full[--L] = '\0';
                api->hosts[count++] = full;
            }
        }
        cJSON_Delete(j);
        if (count > 0) {
            api->n = count;
            api->idx = 0;
            return 0;
        }
    }
    return -1;
}


// 启动时健康检查：主机清单里常有 500 的死节点，先探一次 latest 再决定用哪台，
// 否则并发首批请求全打在死节点上，重试轮次再好也会丢数据。
static int probe_host(const char *base) {
    char url[512];
    snprintf(url, sizeof url, "%s/latest?page=0", base);
    long ts = (long)time(NULL);
    struct curl_slist *h = common_headers(ts);
    Buf b;
    long status = 0;
    int rc = http_get(url, h, &b, &status);
    curl_slist_free_all(h);
    int ok = 0;
    if (rc == 0 && status == 200 && b.len > 0) {
        cJSON *env = cJSON_Parse(b.data);
        cJSON *data = env ? cJSON_GetObjectItem(env, "data") : NULL;
        if (data && cJSON_IsString(data)) {
            char *plain = decrypt_api_data(data->valuestring, ts, TOKEN_SEED);
            if (!plain) plain = decrypt_api_data(data->valuestring, ts, TOKEN_SEED_ALT);
            if (plain) {
                cJSON *arr = cJSON_Parse(plain);
                if (cJSON_IsArray(arr)) ok = 1;
                cJSON_Delete(arr);
            }
            free(plain);
        } else if (data) {
            ok = 1;
        }
        cJSON_Delete(env);
    }
    free(b.data);
    return ok;
}

static void pick_healthy(Api *api) {
    for (int i = 0; i < api->n; i++) {
        if (probe_host(api->hosts[i])) {
            api->idx = i;
            printf("健康检查：%s 可用\n", api->hosts[i]);
            return;
        }
        api->fails[i]++;
    }
    fprintf(stderr, "健康检查：没有主机通过，继续按清单顺序重试\n");
}

static void api_rotate(Api *api) {
    int cur = api->idx;
    api->fails[cur]++;
    int best = 0;
    for (int i = 1; i < api->n; i++)
        if (api->fails[i] < api->fails[best]) best = i;
    if (best == cur) best = (cur + 1) % api->n;
    api->idx = best;
}

// 调接口，返回已解密的 cJSON 数据（数组或对象）；失败返回 NULL。
static cJSON *api_get(Api *api, const char *path, const char *query) {
    for (int attempt = 0; attempt < 5; attempt++) {
        char url[1024];
        if (query && *query) snprintf(url, sizeof url, "%s/%s?%s", api->hosts[api->idx], path, query);
        else snprintf(url, sizeof url, "%s/%s", api->hosts[api->idx], path);
        throttle_wait();
        long ts = (long)time(NULL);
        struct curl_slist *h = common_headers(ts);
        Buf b;
        long status = 0;
        int rc = http_get(url, h, &b, &status);
        curl_slist_free_all(h);
        if (rc != 0 || status != 200 || b.len == 0) {
            fprintf(stderr, "  主机 %s 请求 %s 失败（rc=%d status=%ld）\n", api->hosts[api->idx], path, rc, status);
            free(b.data);
            if (status >= 500 || status == 0) api_rotate(api);
            else usleep(800 * 1000);
            continue;
        }
        cJSON *env = cJSON_Parse(b.data);
        free(b.data);
        if (!env) { usleep(500 * 1000); continue; }
        cJSON *data = cJSON_GetObjectItem(env, "data");
        if (!data) { cJSON_Delete(env); continue; }
        if (cJSON_IsString(data)) {
            const char *b64 = data->valuestring;
            char *plain = decrypt_api_data(b64, ts, TOKEN_SEED);
            if (!plain) plain = decrypt_api_data(b64, ts, TOKEN_SEED_ALT);
            cJSON_Delete(env);
            if (!plain) { usleep(500 * 1000); continue; }
            char *trim = plain;
            cJSON *parsed = NULL;
            if (*trim == '{' || *trim == '[') parsed = cJSON_Parse(trim);
            free(plain);
            if (parsed) return parsed;
            usleep(400 * 1000);
            continue;
        }
        // data 是明文对象/数组
        cJSON *copy = cJSON_Duplicate(data, 1);
        cJSON_Delete(env);
        return copy;
    }
    return NULL;
}

// ---------- SQLite 存储 ----------

typedef struct {
    sqlite3 *db;
    pthread_mutex_t mu;
} Store;

static void store_open(Store *st, const char *path) {
    pthread_mutex_init(&st->mu, NULL);
    if (sqlite3_open(path, &st->db) != SQLITE_OK) die("sqlite open: %s", sqlite3_errmsg(st->db));
    sqlite3_busy_timeout(st->db, 5000);
    const char *sql =
        "PRAGMA journal_mode=WAL;"
        "CREATE TABLE IF NOT EXISTS works(aid TEXT PRIMARY KEY, tags TEXT NOT NULL, fetched_at INTEGER NOT NULL);"
        "CREATE TABLE IF NOT EXISTS pending(aid TEXT PRIMARY KEY, tags TEXT NOT NULL, fetched_at INTEGER NOT NULL);"
        "CREATE TABLE IF NOT EXISTS meta(k TEXT PRIMARY KEY, v TEXT);"
        "CREATE TABLE IF NOT EXISTS seen_sig(sig TEXT PRIMARY KEY);";
    char *err = NULL;
    if (sqlite3_exec(st->db, sql, NULL, NULL, &err) != SQLITE_OK) die("sqlite schema: %s", err);
}

static bool store_known(Store *st, const char *aid) {
    sqlite3_stmt *q;
    bool found = false;
    pthread_mutex_lock(&st->mu);
    if (sqlite3_prepare_v2(st->db, "SELECT 1 FROM works WHERE aid=?1 UNION SELECT 1 FROM pending WHERE aid=?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, aid, -1, SQLITE_TRANSIENT);
        found = sqlite3_step(q) == SQLITE_ROW;
        sqlite3_finalize(q);
    }
    pthread_mutex_unlock(&st->mu);
    return found;
}


// 去重签名：返回 true 表示第一次见到（可以入库）。两种签名分别防「同作品不同 aid」和「同系列分话」。
static bool store_sig_new(Store *st, const char *sig) {
    sqlite3_stmt *q;
    bool fresh = false;
    pthread_mutex_lock(&st->mu);
    if (sqlite3_prepare_v2(st->db, "INSERT OR IGNORE INTO seen_sig(sig) VALUES(?1)", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, sig, -1, SQLITE_TRANSIENT);
        sqlite3_step(q);
        fresh = sqlite3_changes(st->db) > 0;
        sqlite3_finalize(q);
    }
    pthread_mutex_unlock(&st->mu);
    return fresh;
}

// 标题归一化：只保留字母数字与中日韩字符，转小写；用于「作者+标题」去重
static void norm_title(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 1 < cap; p++) {
        if (*p < 0x80) {
            if (isalnum(*p)) out[o++] = (char)tolower(*p);
        } else {
            out[o++] = (char)*p;
        }
    }
    out[o] = 0;
}

static void build_sigs(cJSON *payload, const char *aid, char *sig1, char *sig2) {
    sig1[0] = sig2[0] = 0;
    cJSON *author = cJSON_GetObjectItem(payload, "author");
    cJSON *name = cJSON_GetObjectItem(payload, "name");
    char author_norm[512] = "", title_norm[1024] = "";
    if (cJSON_IsString(author)) norm_title(author->valuestring, author_norm, sizeof author_norm);
    else if (cJSON_IsArray(author)) {
        cJSON *it;
        cJSON_ArrayForEach(it, author)
            if (cJSON_IsString(it) && it->valuestring[0]) {
                char part[256];
                norm_title(it->valuestring, part, sizeof part);
                strncat(author_norm, part, sizeof author_norm - strlen(author_norm) - 1);
                strncat(author_norm, "|", sizeof author_norm - strlen(author_norm) - 1);
            }
    }
    if (cJSON_IsString(name)) norm_title(name->valuestring, title_norm, sizeof title_norm);
    if (title_norm[0]) snprintf(sig1, 1200, "w:%s|%s", author_norm, title_norm);

    // 系列根：series 里的最小数字 id；没有系列就用自身 aid
    cJSON *series = cJSON_GetObjectItem(payload, "series");
    long root = atol(aid);
    if (cJSON_IsArray(series)) {
        cJSON *it;
        cJSON_ArrayForEach(it, series) {
            cJSON *sid = cJSON_GetObjectItem(it, "id");
            if (cJSON_IsString(sid)) {
                long v = atol(sid->valuestring);
                if (v > 0 && (root == 0 || v < root)) root = v;
            }
        }
    }
    if (root > 0) snprintf(sig2, 64, "s:%ld", root);
}

static void store_add(Store *st, const char *aid, const char *tags_json) {
    sqlite3_stmt *q;
    pthread_mutex_lock(&st->mu);
    if (sqlite3_prepare_v2(st->db, "INSERT OR IGNORE INTO pending(aid,tags,fetched_at) VALUES(?1,?2,?3)", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, aid, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(q, 2, tags_json, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(q, 3, (sqlite3_int64)time(NULL));
        sqlite3_step(q);
        sqlite3_finalize(q);
    }
    pthread_mutex_unlock(&st->mu);
}

static long store_pending_count(Store *st) {
    long n = 0;
    sqlite3_stmt *q;
    pthread_mutex_lock(&st->mu);
    if (sqlite3_prepare_v2(st->db, "SELECT COUNT(*) FROM pending", -1, &q, NULL) == SQLITE_OK) {
        if (sqlite3_step(q) == SQLITE_ROW) n = (long)sqlite3_column_int64(q, 0);
        sqlite3_finalize(q);
    }
    pthread_mutex_unlock(&st->mu);
    return n;
}

static char *store_meta_get(Store *st, const char *key) {
    char *v = NULL;
    sqlite3_stmt *q;
    pthread_mutex_lock(&st->mu);
    if (sqlite3_prepare_v2(st->db, "SELECT v FROM meta WHERE k=?1", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, key, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(q) == SQLITE_ROW) v = xstrdup((const char *)sqlite3_column_text(q, 0));
        sqlite3_finalize(q);
    }
    pthread_mutex_unlock(&st->mu);
    return v;
}

static void store_meta_set(Store *st, const char *key, const char *val) {
    sqlite3_stmt *q;
    pthread_mutex_lock(&st->mu);
    if (sqlite3_prepare_v2(st->db, "INSERT INTO meta(k,v) VALUES(?1,?2) ON CONFLICT(k) DO UPDATE SET v=excluded.v", -1, &q, NULL) == SQLITE_OK) {
        sqlite3_bind_text(q, 1, key, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(q, 2, val, -1, SQLITE_TRANSIENT);
        sqlite3_step(q);
        sqlite3_finalize(q);
    }
    pthread_mutex_unlock(&st->mu);
}


// ---------- 进度条 ----------
// 抓取总量未知（latest 可以一直翻），所以条按「当前这一页的 80 个」算，
// 旁边给累计新增、失败数和瞬时速度。非终端输出时退化成每 20 个打一行，避免日志被 \r 刷满。
static long g_run_added = 0;
static long g_filtered = 0;   // 标签太少而丢弃
static long g_dupe = 0;       // 同作品/同系列
static int g_min_tags = 2;
static bool g_dedup = true;
static long g_run_failed = 0;
static time_t g_run_start = 0;

static void progress_draw(int done, int total) {
    double secs = difftime(time(NULL), g_run_start);
    if (secs < 1) secs = 1;
    double rate = done / secs;
    if (!isatty(STDERR_FILENO)) {
        if (done % 20 == 0 || done == total)
            fprintf(stderr, "  进度 %d/%d，新增 %ld，失败 %ld（%.1f 个/秒）\n",
                    done, total, g_run_added, g_run_failed, rate);
        return;
    }
    int width = 24;
    int filled = total > 0 ? done * width / total : width;
    if (filled > width) filled = width;
    char bar[32];
    for (int i = 0; i < width; i++) bar[i] = i < filled ? '#' : '-';
    bar[width] = '\0';
    fprintf(stderr, "\r[%s] %3d/%3d  新增 %-6ld 失败 %-4ld %5.1f 个/秒",
            bar, done, total, g_run_added, g_run_failed, rate);
    fflush(stderr);
}

static void progress_finish_page(void) {
    if (isatty(STDERR_FILENO)) fprintf(stderr, "\n");
}


// ---------- 私有元数据（作者/原作/角色/系列） ----------
// 这些字段只落本地 packs/<日期>/meta.jsonl：不进 Worker、不进公开标签库、App 也没有入口。
// 用户明确要求「一个都不能缺」，所以默认开启，--no-meta 才能关掉。
static FILE *g_meta = NULL;
static long g_meta_lines = 0;

static void meta_open(const char *path) {
    g_meta = fopen(path, "a");
    if (!g_meta) fprintf(stderr, "警告：打不开 meta 文件 %s（%s）\\n", path, strerror(errno));
}

// 接口里 author/works/actors 既可能是字符串也可能是字符串数组，统一成数组
static cJSON *str_list(cJSON *src) {
    cJSON *arr = cJSON_CreateArray();
    if (cJSON_IsArray(src)) {
        cJSON *it;
        cJSON_ArrayForEach(it, src)
            if (cJSON_IsString(it) && it->valuestring[0]) cJSON_AddItemToArray(arr, cJSON_CreateString(it->valuestring));
    } else if (cJSON_IsString(src) && src->valuestring[0]) {
        cJSON_AddItemToArray(arr, cJSON_CreateString(src->valuestring));
    }
    return arr;
}

static void meta_write(cJSON *payload, const char *aid) {
    if (!g_meta) return;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "aid", aid);
    cJSON_AddItemToObject(o, "author", str_list(cJSON_GetObjectItem(payload, "author")));
    cJSON_AddItemToObject(o, "works", str_list(cJSON_GetObjectItem(payload, "works")));
    cJSON_AddItemToObject(o, "actors", str_list(cJSON_GetObjectItem(payload, "actors")));
    cJSON *series = cJSON_GetObjectItem(payload, "series");
    cJSON *sarr = cJSON_CreateArray();
    if (cJSON_IsArray(series)) {
        cJSON *it;
        cJSON_ArrayForEach(it, series) {
            if (!cJSON_IsObject(it)) continue;
            cJSON *so = cJSON_CreateObject();
            cJSON *sid = cJSON_GetObjectItem(it, "id");
            cJSON *sname = cJSON_GetObjectItem(it, "name");
            if (cJSON_IsString(sid)) cJSON_AddStringToObject(so, "id", sid->valuestring);
            if (cJSON_IsString(sname)) cJSON_AddStringToObject(so, "name", sname->valuestring);
            cJSON_AddItemToArray(sarr, so);
        }
    }
    cJSON_AddItemToObject(o, "series", sarr);
    cJSON *name = cJSON_GetObjectItem(payload, "name");
    if (cJSON_IsString(name)) cJSON_AddStringToObject(o, "name", name->valuestring);
    cJSON_AddItemToObject(o, "tags", str_list(cJSON_GetObjectItem(payload, "tags")));
    cJSON_AddNumberToObject(o, "fetched_at", (double)time(NULL));

    char *line = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (line) {
        fputs(line, g_meta);
        fputc('\n', g_meta);
        g_meta_lines++;
        if (g_meta_lines % 50 == 0) fflush(g_meta);
        free(line);
    }
}

// ---------- 采集 ----------

typedef struct {
    char *aid;
    char *tags_json;  // NULL 表示失败
} AlbumResult;

// 从 album 详情里取 tags，序列化成 JSON 数组字符串
static char *extract_tags(cJSON *payload) {
    cJSON *tags = cJSON_GetObjectItem(payload, "tags");
    cJSON *arr = cJSON_CreateArray();
    cJSON *seen[512];
    int nseen = 0;
    // 服务端两种形态：数组，或 "a,b,c" 逗号串；个别作品还会用换行分隔，
    // 甚至把多条标签塞进数组的一个元素里。统一按 , \n \r 再拆一次，
    // 否则会收进 `"大屁股,大胸,..."` 这种整条脏标签。
    char *buf = NULL;
    if (cJSON_IsString(tags)) {
        buf = xstrdup(tags->valuestring);
    } else if (cJSON_IsArray(tags)) {
        cJSON *t;
        cJSON_ArrayForEach(t, tags) {
            if (!cJSON_IsString(t)) continue;
            if (!buf) buf = xstrdup(t->valuestring);
            else {
                char *nb = NULL;
                if (asprintf(&nb, "%s\n%s", buf, t->valuestring) > 0) { free(buf); buf = nb; }
            }
        }
    }
    if (buf) {
        char *save = NULL;
        for (char *tok = strtok_r(buf, ",\n\r", &save); tok; tok = strtok_r(NULL, ",\n\r", &save)) {
            while (*tok == ' ' || *tok == '\t') tok++;
            size_t L = strlen(tok);
            while (L && (tok[L - 1] == ' ' || tok[L - 1] == '\t')) tok[--L] = 0;
            if (!L || L > 120) continue;
            bool ctrl = false;
            for (size_t i = 0; i < L; i++) if ((unsigned char)tok[i] < 0x20) { ctrl = true; break; }
            if (ctrl) continue;
            bool dup = false;
            for (int i = 0; i < nseen; i++)
                if (strcmp(seen[i]->valuestring, tok) == 0) { dup = true; break; }
            if (dup) continue;
            if (nseen < 512) { seen[nseen++] = cJSON_CreateString(tok); cJSON_AddItemToArray(arr, seen[nseen-1]); }
        }
        free(buf);
    }
    char *out = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return out;
}

// 批量抓 album（curl multi 并发 workers 个在途请求）
static void fetch_albums(Api *api, Store *st, char **aids, int n, int workers, int *added, int round);

static void fetch_albums(Api *api, Store *st, char **aids, int n, int workers, int *added, int round) {
    char **failed = calloc((size_t)n, sizeof(char *));
    int failed_n = 0;
    int i = 0;
    int in_flight = 0;
    CURLM *multi = curl_multi_init();
#define MAXP 16
    struct {
        CURL *easy;
        Buf buf;
        char *aid;
        long ts;
        struct curl_slist *hdr;
    } slots[MAXP];
    memset(slots, 0, sizeof slots);
    if (workers < 1) workers = 1;
    if (workers > MAXP) workers = MAXP;
    int processed = 0;

    while (i < n || in_flight > 0) {
        for (int s = 0; s < workers && i < n; s++) {
            if (slots[s].easy) continue;
            const char *aid = aids[i++];
            char url[512];
            char *esc = curl_easy_escape(NULL, aid, 0);
            snprintf(url, sizeof url, "%s/album?id=%s", api->hosts[api->idx], esc);
            curl_free(esc);
            throttle_wait();
            CURL *ch = curl_easy_init();
            long ts = (long)time(NULL);
            struct curl_slist *h = common_headers(ts);
            memset(&slots[s].buf, 0, sizeof slots[s].buf);
            slots[s].easy = ch;
            slots[s].aid = xstrdup(aid);
            slots[s].ts = ts;
            slots[s].hdr = h;
            curl_easy_setopt(ch, CURLOPT_URL, url);
            curl_easy_setopt(ch, CURLOPT_HTTPHEADER, h);
            curl_easy_setopt(ch, CURLOPT_WRITEFUNCTION, write_cb);
            curl_easy_setopt(ch, CURLOPT_WRITEDATA, &slots[s].buf);
            curl_easy_setopt(ch, CURLOPT_TIMEOUT, 30L);
            curl_easy_setopt(ch, CURLOPT_CONNECTTIMEOUT, 8L);
            curl_easy_setopt(ch, CURLOPT_NOSIGNAL, 1L);
            curl_multi_add_handle(multi, ch);
            in_flight++;
        }

        int still = 0;
        curl_multi_perform(multi, &still);
        int msgs = 0;
        CURLMsg *msg;
        while ((msg = curl_multi_info_read(multi, &msgs)) != NULL) {
            if (msg->msg != CURLMSG_DONE) continue;
            CURL *ch = msg->easy_handle;
            int s = -1;
            for (int k = 0; k < workers; k++)
                if (slots[k].easy == ch) { s = k; break; }
            if (s < 0) { curl_multi_remove_handle(multi, ch); curl_easy_cleanup(ch); continue; }
            long status = 0;
            curl_easy_getinfo(ch, CURLINFO_RESPONSE_CODE, &status);
            curl_multi_remove_handle(multi, ch);
            curl_easy_cleanup(ch);
            curl_slist_free_all(slots[s].hdr);
            slots[s].easy = NULL;
            slots[s].hdr = NULL;
            in_flight--;

            if (status == 200 && slots[s].buf.len > 0) {
                cJSON *env = cJSON_Parse(slots[s].buf.data);
                cJSON *data = env ? cJSON_GetObjectItem(env, "data") : NULL;
                cJSON *payload = NULL;
                if (data && cJSON_IsString(data)) {
                    char *plain = decrypt_api_data(data->valuestring, slots[s].ts, TOKEN_SEED);
                    if (!plain) plain = decrypt_api_data(data->valuestring, slots[s].ts, TOKEN_SEED_ALT);
                    if (plain) payload = cJSON_Parse(plain);
                    free(plain);
                } else if (data) {
                    payload = cJSON_Duplicate(data, 1);
                }
                if (payload) {
                    meta_write(payload, slots[s].aid);
                    char *tags = extract_tags(payload);
                    if (tags) {
                        cJSON *arr = cJSON_Parse(tags);
                        int ntags = cJSON_GetArraySize(arr);
                        if (ntags < g_min_tags) {
                            g_filtered++;  // 标签太少的作品不进标签库
                        } else {
                            char sig1[1200], sig2[64];
                            build_sigs(payload, slots[s].aid, sig1, sig2);
                            bool fresh = true;
                            if (g_dedup) {
                                if (sig1[0] && !store_sig_new(st, sig1)) fresh = false;
                                if (fresh && sig2[0] && !store_sig_new(st, sig2)) fresh = false;
                            }
                            if (fresh) {
                                store_add(st, slots[s].aid, tags);
                                (*added)++;
                                g_run_added++;
                            } else {
                                g_dupe++;
                            }
                        }
                        cJSON_Delete(arr);
                        free(tags);
                    }
                    cJSON_Delete(payload);
                }
                if (env) cJSON_Delete(env);
            } else {
                g_run_failed++;
                if (slots[s].aid && failed_n < n) failed[failed_n++] = xstrdup(slots[s].aid);
                if (status >= 500 || status == 0) api_rotate(api);
            }
            progress_draw(processed, n);
            free(slots[s].buf.data);
            free(slots[s].aid);
            slots[s].buf.data = NULL;
            slots[s].aid = NULL;
            processed++;
        }
        if (in_flight > 0) {
            curl_multi_poll(multi, NULL, 0, 200, NULL);
        }
    }
    progress_finish_page();
    curl_multi_cleanup(multi);

    // 失败重试：切换主机后再补一轮（最多 2 轮），否则一页里能丢掉一半请求
    if (round < 2 && failed_n > 0) {
        fprintf(stderr, "  本轮失败 %d 个，换主机重试（第 %d 轮）\n", failed_n, round + 1);
        for (int k = 0; k < failed_n; k++)
            if (store_known(st, failed[k])) { free(failed[k]); failed[k] = NULL; }
        char **retry = calloc((size_t)failed_n, sizeof(char *));
        int rn = 0;
        for (int k = 0; k < failed_n; k++)
            if (failed[k]) retry[rn++] = failed[k];
        fetch_albums(api, st, retry, rn, workers, added, round + 1);
        free(retry);
    }
    for (int k = 0; k < failed_n; k++) free(failed[k]);
    free(failed);
}

// 打包：把 pending 切成 gz 包写盘，返回文件列表
typedef struct {
    char **files;
    int n;
} FileList;

static void mkdir_p(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static char *gzip_bytes(const char *data, size_t len, size_t *outlen) {
    z_stream zs;
    memset(&zs, 0, sizeof zs);
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 31, 8, Z_DEFAULT_STRATEGY) != Z_OK) return NULL;
    size_t cap = deflateBound(&zs, len) + 32;
    char *out = malloc(cap);
    zs.next_in = (unsigned char *)data;
    zs.avail_in = (unsigned int)len;
    zs.next_out = (unsigned char *)out;
    zs.avail_out = (unsigned int)cap;
    int rc = deflate(&zs, Z_FINISH);
    *outlen = zs.total_out;
    deflateEnd(&zs);
    if (rc != Z_STREAM_END) { free(out); return NULL; }
    return out;
}

static FileList store_pack(Store *st, const char *outdir, int pack_size, int max_packs) {
    FileList fl = {0};
    fl.files = calloc(max_packs, sizeof(char *));
    mkdir_p(outdir);
    for (int pi = 0; pi < max_packs; pi++) {
        // 取一批 pending
        sqlite3_stmt *q;
        char **aids = NULL;
        char **tags = NULL;
        int n = 0;
        pthread_mutex_lock(&st->mu);
        if (sqlite3_prepare_v2(st->db, "SELECT aid,tags FROM pending ORDER BY fetched_at LIMIT ?1", -1, &q, NULL) == SQLITE_OK) {
            sqlite3_bind_int(q, 1, pack_size);
            while (sqlite3_step(q) == SQLITE_ROW) {
                if (n % 64 == 0) {
                    aids = realloc(aids, (n + 64) * sizeof(char *));
                    tags = realloc(tags, (n + 64) * sizeof(char *));
                }
                aids[n] = xstrdup((const char *)sqlite3_column_text(q, 0));
                tags[n] = xstrdup((const char *)sqlite3_column_text(q, 1));
                n++;
            }
            sqlite3_finalize(q);
        }
        pthread_mutex_unlock(&st->mu);
        if (n == 0) break;

        size_t cap = (size_t)pack_size * 512;
        char *jsonl = malloc(cap);
        size_t off = 0;
        for (int k = 0; k < n; k++) {
            int need = snprintf(NULL, 0, "{\"aid\":\"%s\",\"tags\":%s}\n", aids[k], tags[k]);
            if (off + need + 1 > cap) { cap *= 2; jsonl = realloc(jsonl, cap); }
            off += sprintf(jsonl + off, "{\"aid\":\"%s\",\"tags\":%s}\n", aids[k], tags[k]);
        }
        size_t gzlen = 0;
        char *gz = gzip_bytes(jsonl, off, &gzlen);
        free(jsonl);
        if (!gz) { for (int k = 0; k < n; k++) { free(aids[k]); free(tags[k]); } free(aids); free(tags); break; }
        char hash[65];
        sha256_hex((const unsigned char *)gz, gzlen, hash);
        char path[1200];
        snprintf(path, sizeof path, "%s/%s.jsonl.gz", outdir, hash);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(gz, 1, gzlen, f); fclose(f); }
        free(gz);

        // 标为已打包
        pthread_mutex_lock(&st->mu);
        sqlite3_exec(st->db, "BEGIN", NULL, NULL, NULL);
        if (sqlite3_prepare_v2(st->db, "INSERT OR IGNORE INTO works(aid,tags,fetched_at) SELECT aid,tags,fetched_at FROM pending WHERE aid=?1", -1, &q, NULL) == SQLITE_OK) {
            for (int k = 0; k < n; k++) {
                sqlite3_bind_text(q, 1, aids[k], -1, SQLITE_TRANSIENT);
                sqlite3_step(q);
                sqlite3_reset(q);
            }
            sqlite3_finalize(q);
        }
        if (sqlite3_prepare_v2(st->db, "DELETE FROM pending WHERE aid=?1", -1, &q, NULL) == SQLITE_OK) {
            for (int k = 0; k < n; k++) {
                sqlite3_bind_text(q, 1, aids[k], -1, SQLITE_TRANSIENT);
                sqlite3_step(q);
                sqlite3_reset(q);
            }
            sqlite3_finalize(q);
        }
        sqlite3_exec(st->db, "COMMIT", NULL, NULL, NULL);
        pthread_mutex_unlock(&st->mu);

        printf("打包 %s（%d 作品，%zu 字节）\n", path, n, gzlen);
        fl.files[fl.n++] = xstrdup(path);
        for (int k = 0; k < n; k++) { free(aids[k]); free(tags[k]); }
        free(aids); free(tags);
    }
    return fl;
}


// 把包 POST 到 Cloudflare Worker（/v1/upload，application/gzip）。
// 注意 Worker 的三道闸：单包 4MB、每 IP 每天 10 包、同一 client-code 30 分钟一次。
// 采集器每个包用新的随机 client-code，所以只需要关心每日上限。
static int worker_upload(const char *worker, const char *path, char *errbuf, size_t errlen) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        struct stat st;
        int e = errno;
        snprintf(errbuf, errlen, "打不开 %s（%s；stat=%d）", path, strerror(e), stat(path, &st));
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *body = malloc((size_t)len);
    if (!body || fread(body, 1, (size_t)len, f) != (size_t)len) {
        fclose(f); free(body); snprintf(errbuf, errlen, "读取失败"); return -1;
    }
    fclose(f);

    unsigned char rnd[16];
    FILE *ur = fopen("/dev/urandom", "rb");
    if (ur) { if (fread(rnd, 1, sizeof rnd, ur) != sizeof rnd) memset(rnd, 0, sizeof rnd); fclose(ur); }
    else memset(rnd, 0, sizeof rnd);
    char code[37];
    snprintf(code, sizeof code, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7],
             rnd[8], rnd[9], rnd[10], rnd[11], rnd[12], rnd[13], rnd[14], rnd[15]);

    CURL *ch = curl_easy_init();
    Buf resp = {0};
    struct curl_slist *h = NULL;
    char line[128];
    h = curl_slist_append(h, "content-type: application/gzip");
    snprintf(line, sizeof line, "x-client-code: %s", code);
    h = curl_slist_append(h, line);
    curl_easy_setopt(ch, CURLOPT_URL, worker);
    curl_easy_setopt(ch, CURLOPT_POST, 1L);
    curl_easy_setopt(ch, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(ch, CURLOPT_POSTFIELDSIZE, (long)len);
    curl_easy_setopt(ch, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(ch, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(ch, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(ch, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(ch, CURLOPT_CONNECTTIMEOUT, 10L);
    CURLcode rc = curl_easy_perform(ch);
    long status = 0;
    curl_easy_getinfo(ch, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(ch);
    curl_slist_free_all(h);
    free(body);

    int ok = 0;
    if (rc == CURLE_OK && status == 200) {
        ok = 0;
    } else if (rc == CURLE_OK && status == 409) {
        ok = 1;  // duplicate：服务端已有同 sha 的包，算成功
    } else {
        const char *msg = resp.data ? resp.data : "无响应";
        snprintf(errbuf, errlen, "HTTP %ld：%.180s", status, msg);
        ok = -1;
    }
    if (ok == 0 || ok == 1) printf("已上传 %s（%ld 字节）→ %s\n", path, len, status == 409 ? "重复包，服务端已存在" : "Worker 已落盘");
    free(resp.data);
    return ok;
}

static void commit_packs(FileList *fl, const char *repo, const char *date) {
    if (fl->n == 0) return;
    const char *token = getenv("GH_TOKEN");
    if (!token) die("--commit 需要 GH_TOKEN");
    char tmpl[] = "/tmp/jmnext-data-XXXXXX";
    char *dir = mkdtemp(tmpl);
    if (!dir) die("mkdtemp failed");
    char cmd[4096];
    snprintf(cmd, sizeof cmd, "git clone --depth 1 'https://x-access-token:%s@github.com/%s.git' '%s/data' 2>&1", token, repo, dir);
    if (system(cmd) != 0) die("git clone 失败");
    snprintf(cmd, sizeof cmd, "mkdir -p '%s/data/inbox/%s'", dir, date);
    if (system(cmd) != 0) die("mkdir 失败");
    for (int i = 0; i < fl->n; i++) {
        snprintf(cmd, sizeof cmd, "cp '%s' '%s/data/inbox/%s/'", fl->files[i], dir, date);
        if (system(cmd) != 0) die("cp 失败");
    }
    snprintf(cmd, sizeof cmd,
             "cd '%s/data' && git add 'inbox/%s' && "
             "git -c user.name=jmnext-harvest -c user.email=harvest@jmnext.local commit -m 'inbox: 主动采集 %s（%d 包）' && "
             "git push origin main 2>&1",
             dir, date, date, fl->n);
    if (system(cmd) != 0) die("git 提交失败（目录 %s）", dir);
    printf("已提交 %d 个包到 %s/inbox/%s\n", fl->n, repo, date);
}


// 从已下载的贡献包目录里取出 aid 列表（用于补 meta，见 --backfill）
static char **load_aids_from_dir(const char *dir, int *count) {
    DIR *d = opendir(dir);
    if (!d) die("打不开目录");
    char **aids = NULL;
    int n = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t L = strlen(de->d_name);
        if (L <= 9 || strcmp(de->d_name + L - 9, ".jsonl.gz")) continue;
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        gzFile gz = gzopen(path, "rb");
        if (!gz) continue;
        char line[1 << 20];
        while (gzgets(gz, line, sizeof line)) {
            cJSON *o = cJSON_Parse(line);
            if (!o) continue;
            cJSON *id = cJSON_GetObjectItem(o, "aid");
            if (cJSON_IsString(id)) {
                if (n + 1 > cap) { cap = cap ? cap * 2 : 256; aids = realloc(aids, (size_t)cap * sizeof(char *)); }
                aids[n++] = xstrdup(id->valuestring);
            }
            cJSON_Delete(o);
        }
        gzclose(gz);
    }
    closedir(d);
    *count = n;
    return aids;
}

// ---------- 主流程 ----------

int main(int argc, char **argv) {
    int limit = 0, pages = 50, tag_pages = 2, workers = 4, pack_size = 300, minutes = 0;
    const char *tags_arg = "";
    const char *db_path = "harvest.sqlite3";
    const char *out_root = "/sdcard/Download/JMNeXt-harvest/packs";
    const char *repo = getenv("DATA_REPO") ? getenv("DATA_REPO") : "moyingyilang/jmnext-tagdata";
    bool pack_only = false, do_commit = false, do_upload = true, with_meta = true;
    const char *backfill = NULL;
    const char *worker = "https://jmnext-tag-inbox.jmnext-tagdata.workers.dev/v1/upload";
    const char *host_override = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--limit") && i + 1 < argc) limit = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--pages") && i + 1 < argc) pages = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--tag-pages") && i + 1 < argc) tag_pages = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--tags") && i + 1 < argc) tags_arg = argv[++i];
        else if (!strcmp(argv[i], "--workers") && i + 1 < argc) workers = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--pack-size") && i + 1 < argc) pack_size = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--minutes") && i + 1 < argc) minutes = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--pack-only")) pack_only = true;
        else if (!strcmp(argv[i], "--commit")) { do_commit = true; do_upload = false; }
        else if (!strcmp(argv[i], "--no-upload")) do_upload = false;
        else if (!strcmp(argv[i], "--backfill") && i + 1 < argc) backfill = argv[++i];
        else if (!strcmp(argv[i], "--no-meta")) with_meta = false;
        else if (!strcmp(argv[i], "--no-dedup")) g_dedup = false;
        else if (!strcmp(argv[i], "--min-tags") && i + 1 < argc) g_min_tags = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--with-meta")) with_meta = true;
        else if (!strcmp(argv[i], "--worker") && i + 1 < argc) worker = argv[++i];
        else if (!strcmp(argv[i], "--host") && i + 1 < argc) host_override = argv[++i];
        else if (!strcmp(argv[i], "--db") && i + 1 < argc) db_path = argv[++i];
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out_root = argv[++i];
        else if (!strcmp(argv[i], "--repo") && i + 1 < argc) repo = argv[++i];
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("用法: %s [--limit N=0 不封顶] [--pages N] [--minutes N] [--tags a,b] [--tag-pages N] [--workers N] "
                   "[--pack-size N] [--pack-only] [--no-upload] [--no-meta] [--no-dedup] [--min-tags N] [--backfill DIR] [--worker URL] [--host URL] [--commit] [--db PATH] [--out DIR] [--repo OWNER/REPO]\n",
                   argv[0]);
            return 0;
        } else {
            fprintf(stderr, "未知参数 %s（--help 查看用法）\n", argv[i]);
            return 2;
        }
    }

    signal(SIGPIPE, SIG_IGN);
    g_run_start = time(NULL);
    curl_global_init(CURL_GLOBAL_DEFAULT);
    Store st;
    store_open(&st, db_path);

    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char date[32];
    strftime(date, sizeof date, "%Y-%m-%d", &tm);
    char outdir[1200];
    snprintf(outdir, sizeof outdir, "%s/%s", out_root, date);
    if (with_meta) {
        mkdir_p(outdir);
        char meta_path[1300];
        snprintf(meta_path, sizeof meta_path, "%s/meta.jsonl", outdir);
        meta_open(meta_path);
    }

    if (backfill) {
        Api api = {0};
        if (host_discover(&api) != 0) die("主机发现失败");
        pick_healthy(&api);
        int n = 0;
        char **aids = load_aids_from_dir(backfill, &n);
        printf("补 meta：%d 个 aid，按 2 个/秒约 %.0f 分钟\n", n, n / 2.0 / 60.0);
        int added = 0;
        fetch_albums(&api, &st, aids, n, workers > 0 ? workers : 4, &added, 0);
        for (int k = 0; k < n; k++) free(aids[k]);
        free(aids);
        if (g_meta) { fflush(g_meta); fclose(g_meta); g_meta = NULL; }
        printf("补 meta 完成：成功 %ld 条\n", g_meta_lines);
        sqlite3_close(st.db);
        curl_global_cleanup();
        return 0;
    }

    if (!pack_only) {
        Api api = {0};
        if (host_override && *host_override) {
            api.hosts = calloc(16, sizeof(char *));
            api.hosts[0] = xstrdup(host_override);
            size_t L = strlen(api.hosts[0]);
            while (L > 0 && api.hosts[0][L - 1] == '/') api.hosts[0][--L] = '\0';
            api.n = 1;
            api.idx = 0;
            if (!probe_host(api.hosts[0])) fprintf(stderr, "指定的主机不可用：%s\n", api.hosts[0]);
        } else if (host_discover(&api) != 0) {
            die("主机发现失败");
        }
        printf("可用主机 %d 台，先做健康检查…\n", api.n);
        pick_healthy(&api);
        printf("当前主机：%s\n", api.hosts[api.idx]);
        int added = 0;

        // 1) latest 分页
        if (pages > 0) {
            char *cur = store_meta_get(&st, "latest_page");
            int start = cur ? atoi(cur) : 0;
            free(cur);
            time_t t0 = time(NULL);
            for (int p = start; p < start + pages && (limit <= 0 || added < limit); p++) {
                if (minutes > 0 && time(NULL) - t0 > minutes * 60) { printf("已达 --minutes %d 分钟预算，停止\n", minutes); break; }
                char query[64];
                snprintf(query, sizeof query, "page=%d", p);
                cJSON *arr = api_get(&api, "latest", query);
                if (!arr) {
                    // 全主机都失败时重新发现一次再试，避免清单里某台刚好挂掉导致整轮空跑
                    printf("latest 第 %d 页首次失败，重新发现主机后重试\n", p);
                    if (host_discover(&api) == 0) arr = api_get(&api, "latest", query);
                }
                if (!arr) { printf("latest 第 %d 页失败，停止分页\n", p); cJSON_Delete(arr); break; }
                int n = cJSON_GetArraySize(arr);
                if (n == 0) { cJSON_Delete(arr); break; }
                char **aids = calloc(n, sizeof(char *));
                int m = 0;
                cJSON *it;
                cJSON_ArrayForEach(it, arr) {
                    cJSON *id = cJSON_GetObjectItem(it, "id");
                    if (cJSON_IsString(id) && id->valuestring[0] && !store_known(&st, id->valuestring))
                        aids[m++] = xstrdup(id->valuestring);
                }
                cJSON_Delete(arr);
                int take = m;
                if (limit > 0 && added + take > limit) take = limit - added;
                if (take > 0) fetch_albums(&api, &st, aids, take, workers, &added, 0);
                for (int k = 0; k < m; k++) free(aids[k]);
                free(aids);
                char buf[16];
                snprintf(buf, sizeof buf, "%d", p + 1);
                store_meta_set(&st, "latest_page", buf);
                printf("latest page %d: %d 个新 aid，累计新增 %d\n", p, m, added);
            }
        }

        // 2) 按标签搜索补量
        if (tags_arg[0] && (limit <= 0 || added < limit)) {
            char *copy = xstrdup(tags_arg);
            char *save = NULL;
            for (char *tag = strtok_r(copy, ",", &save); tag && (limit <= 0 || added < limit); tag = strtok_r(NULL, ",", &save)) {
                while (*tag == ' ') tag++;
                if (!*tag) continue;
                for (int p = 1; p <= tag_pages && (limit <= 0 || added < limit); p++) {
                    char *esc = curl_easy_escape(NULL, tag, 0);
                    char query[512];
                    snprintf(query, sizeof query,
                             "search_query=%s&page=%d&o=mr&search_type=tag&y=&m=", esc, p);
                    curl_free(esc);
                    cJSON *obj = api_get(&api, "search", query);
                    cJSON *content = cJSON_GetObjectItem(obj, "content");
                    int n = cJSON_GetArraySize(content);
                    if (n == 0) { cJSON_Delete(obj); break; }
                    char **aids = calloc(n, sizeof(char *));
                    int m = 0;
                    cJSON *it;
                    cJSON_ArrayForEach(it, content) {
                        cJSON *id = cJSON_GetObjectItem(it, "id");
                        if (cJSON_IsString(id) && id->valuestring[0] && !store_known(&st, id->valuestring))
                            aids[m++] = xstrdup(id->valuestring);
                    }
                    cJSON_Delete(obj);
                    int take = m;
                    if (limit > 0 && added + take > limit) take = limit - added;
                    if (take > 0) fetch_albums(&api, &st, aids, take, workers, &added, 0);
                    for (int k = 0; k < m; k++) free(aids[k]);
                    free(aids);
                    printf("tag %s page %d: %d 个新 aid，累计新增 %d\n", tag, p, m, added);
                }
            }
            free(copy);
        }
        printf("过滤：标签<%d 个 %ld 个；去重跳过 %ld 个\n", g_min_tags, g_filtered, g_dupe);
        printf("新增 %d 个作品的标签%s，待打包 %ld 条\n", added,
               (limit > 0 && added >= limit) ? "（达到 --limit 上限）" : "", store_pending_count(&st));
    }

    FileList packs = store_pack(&st, outdir, pack_size, 20);
    if (packs.n > 0) {
        if (do_upload) {
            int failed = 0;
            for (int i = 0; i < packs.n; i++) {
                char err[512] = "";
                int r = worker_upload(worker, packs.files[i], err, sizeof err);
                if (r < 0) {
                    fprintf(stderr, "上传失败 %s：%s\n", packs.files[i], err);
                    failed++;
                    if (strstr(err, "daily_limit")) { fprintf(stderr, "今日 IP 额度已用完，剩余包留在 %s\n", outdir); break; }
                }
            }
            if (!failed) printf("全部 %d 个包已交给 Worker\n", packs.n);
        } else if (do_commit) {
            commit_packs(&packs, repo, date);
        } else {
            printf("包已写到 %s（未上传；默认会上传 Worker，--commit 走 git，--no-upload 只留本地）\n", outdir);
        }
    }

    if (g_meta) {
        fflush(g_meta);
        fclose(g_meta);
        printf("私有元数据 meta.jsonl 追加 %ld 条（作者/原作/角色/系列，只在本机）\n", g_meta_lines);
    }
    for (int i = 0; i < packs.n; i++) free(packs.files[i]);
    free(packs.files);
    sqlite3_close(st.db);
    curl_global_cleanup();
    return 0;
}

/* Native system ABI for OW LLVM executables. No JVM or OW-specific Java bridge. */
#include <curl/curl.h>
#include <openssl/rand.h>
#include <sqlite3.h>
#include <yaml.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <stdio.h>

#define MAX_BODY (4u * 1024u * 1024u)
#define MAX_YAML 65536u

/* Positive bound, uniform distribution; -1 on invalid input/entropy failure. */
int ow_sys_secure_rand(int bound) {
    if (bound <= 0) return -1;
    uint32_t n = (uint32_t)bound, value;
    uint32_t threshold = (uint32_t)(0u - n) % n;
    do {
        if (RAND_bytes((unsigned char *)&value, sizeof(value)) != 1) return -1;
    } while (value < threshold);
    return (int)(value % n);
}

/* Caller owns the document. Node indices are valid until close. */
void *ow_sys_yaml_parse(const char *text) {
    if (!text || strlen(text) > MAX_YAML) return NULL;
    yaml_parser_t parser;
    if (!yaml_parser_initialize(&parser)) return NULL;
    yaml_parser_set_input_string(&parser, (const unsigned char *)text, strlen(text));
    yaml_document_t *doc = calloc(1, sizeof(*doc));
    if (!doc) { yaml_parser_delete(&parser); return NULL; }
    if (!yaml_parser_load(&parser, doc)) {
        free(doc); yaml_parser_delete(&parser); return NULL;
    }
    yaml_document_t extra;
    if (!yaml_document_get_root_node(doc) || !yaml_parser_load(&parser, &extra)) {
        yaml_document_delete(doc); free(doc); yaml_parser_delete(&parser); return NULL;
    }
    int multiple = yaml_document_get_root_node(&extra) != NULL;
    yaml_document_delete(&extra);
    yaml_parser_delete(&parser);
    if (multiple) { yaml_document_delete(doc); free(doc); return NULL; }
    return doc;
}

int ow_sys_yaml_root(void *handle) {
    return handle && yaml_document_get_root_node(handle) ? 1 : 0;
}
int ow_sys_yaml_kind(void *handle, int node) {
    yaml_node_t *n = handle ? yaml_document_get_node(handle, node) : NULL;
    return n ? (int)n->type : 0; /* scalar=1, sequence=2, mapping=3 */
}
int ow_sys_yaml_get(void *handle, int node, const char *key) {
    yaml_node_t *n = handle ? yaml_document_get_node(handle, node) : NULL;
    if (!n || n->type != YAML_MAPPING_NODE || !key) return 0;
    int match = 0;
    for (yaml_node_pair_t *p = n->data.mapping.pairs.start; p < n->data.mapping.pairs.top; ++p) {
        yaml_node_t *k = yaml_document_get_node(handle, p->key);
        if (!k || k->type != YAML_SCALAR_NODE) return 0;
        if (k->data.scalar.length == strlen(key) &&
            memcmp(k->data.scalar.value, key, k->data.scalar.length) == 0) {
            if (match) return 0; /* ambiguous duplicate key */
            match = p->value;
        }
    }
    return match;
}
int ow_sys_yaml_at(void *handle, int node, int index) {
    yaml_node_t *n = handle ? yaml_document_get_node(handle, node) : NULL;
    if (!n || n->type != YAML_SEQUENCE_NODE || index < 0 ||
        index >= n->data.sequence.items.top - n->data.sequence.items.start) return 0;
    return n->data.sequence.items.start[index];
}
const char *ow_sys_yaml_scalar(void *handle, int node) {
    yaml_node_t *n = handle ? yaml_document_get_node(handle, node) : NULL;
    if (!n || n->type != YAML_SCALAR_NODE ||
        memchr(n->data.scalar.value, 0, n->data.scalar.length)) return NULL;
    return (const char *)n->data.scalar.value;
}
int ow_sys_yaml_close(void *handle) {
    if (handle) { yaml_document_delete(handle); free(handle); }
    return 0;
}

/* Explicit process initialization before HTTP or WebSockets; call once. */
int ow_sys_net_init(void) { return curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK ? 0 : -1; }
int ow_sys_net_cleanup(void) { curl_global_cleanup(); return 0; }

struct response { char *body; size_t len; long status; };
static size_t receive(char *src, size_t size, size_t count, void *ctx) {
    struct response *r = ctx;
    if (size && count > SIZE_MAX / size) return 0;
    size_t bytes = size * count;
    if (bytes > MAX_BODY - r->len) return 0;
    char *next = realloc(r->body, r->len + bytes + 1);
    if (!next) return 0;
    r->body = next;
    memcpy(next + r->len, src, bytes);
    r->len += bytes;
    next[r->len] = 0;
    return bytes;
}
static int clean_header(const char *s) {
    return s && !strchr(s, '\r') && !strchr(s, '\n') && strlen(s) <= 8192;
}
static int tls(CURL *c, const char *protocol) {
    return curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, protocol) == CURLE_OK &&
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L) == CURLE_OK &&
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L) == CURLE_OK &&
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 5000L) == CURLE_OK &&
        curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, 15000L) == CURLE_OK &&
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L) == CURLE_OK;
}
void *ow_sys_http(const char *method, const char *url, const char *authorization, const char *body) {
    if (!method || !url || strncmp(url, "https://", 8) || !clean_header(authorization) || !body ||
        strlen(body) > MAX_BODY ||
        (strcmp(method, "GET") && strcmp(method, "POST") && strcmp(method, "PUT") &&
         strcmp(method, "PATCH") && strcmp(method, "DELETE"))) return NULL;
    CURL *c = curl_easy_init();
    struct response *r = calloc(1, sizeof(*r));
    struct curl_slist *headers = NULL;
    char *auth = NULL;
    if (!c || !r || !tls(c, "https")) goto fail;
    headers = curl_slist_append(NULL, "Content-Type: application/json");
    if (!headers) goto fail;
    if (*authorization) {
        size_t len = strlen(authorization) + sizeof("Authorization: ");
        auth = malloc(len);
        if (!auth) goto fail;
        snprintf(auth, len, "Authorization: %s", authorization);
        struct curl_slist *next = curl_slist_append(headers, auth);
        if (!next) goto fail;
        headers = next;
    }
    if (curl_easy_setopt(c, CURLOPT_URL, url) != CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers) != CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method) != CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, receive) != CURLE_OK ||
        curl_easy_setopt(c, CURLOPT_WRITEDATA, r) != CURLE_OK) goto fail;
    if (strcmp(method, "GET") && strcmp(method, "DELETE") &&
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, body) != CURLE_OK) goto fail;
    if (curl_easy_perform(c) != CURLE_OK ||
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r->status) != CURLE_OK) goto fail;
    if (!r->body) { r->body = calloc(1, 1); if (!r->body) goto fail; }
    curl_slist_free_all(headers); free(auth); curl_easy_cleanup(c); return r;
fail:
    curl_slist_free_all(headers); free(auth);
    if (c) curl_easy_cleanup(c);
    if (r) { free(r->body); free(r); }
    return NULL;
}
int ow_sys_http_status(void *handle) { return handle ? (int)((struct response *)handle)->status : -1; }
const char *ow_sys_http_body(void *handle) {
    struct response *r = handle;
    return r && !memchr(r->body, 0, r->len) ? r->body : NULL;
}
int ow_sys_http_close(void *handle) {
    struct response *r = handle;
    if (r) { free(r->body); free(r); }
    return 0;
}

/* Nonblocking WebSocket frame transport. No Discord protocol logic here. */
#if LIBCURL_VERSION_NUM >= 0x075600
struct ws { CURL *curl; char buffer[16385]; size_t len; int flags; int more; };
int ow_sys_ws_available(void) {
    const curl_version_info_data *v = curl_version_info(CURLVERSION_NOW);
    for (const char * const *p = v->protocols; p && *p; ++p)
        if (!strcmp(*p, "wss")) return 1;
    return 0;
}
/* header: one "Name: value" request header for the upgrade (e.g. an API key), or NULL. */
static void *ws_open(const char *url, const char *header) {
    if (!url || strncmp(url, "wss://", 6) || !ow_sys_ws_available()) return NULL;
    struct curl_slist *headers = NULL;
    if (header) {
        const char *colon = strchr(header, ':');
        if (!clean_header(header) || !colon || colon == header) return NULL;
        for (const char *p = header; p < colon; ++p)
            if (*p <= ' ' || *p >= 127) return NULL;
        headers = curl_slist_append(NULL, header);
        if (!headers) return NULL;
    }
    struct ws *w = calloc(1, sizeof(*w));
    if (!w) { curl_slist_free_all(headers); return NULL; }
    w->curl = curl_easy_init();
    if (!w->curl || !tls(w->curl, "wss") ||
        curl_easy_setopt(w->curl, CURLOPT_URL, url) != CURLE_OK ||
        (headers && curl_easy_setopt(w->curl, CURLOPT_HTTPHEADER, headers) != CURLE_OK) ||
        curl_easy_setopt(w->curl, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
        curl_easy_setopt(w->curl, CURLOPT_CONNECT_ONLY, 2L) != CURLE_OK ||
        curl_easy_perform(w->curl) != CURLE_OK) {
        if (w->curl) curl_easy_cleanup(w->curl);
        curl_slist_free_all(headers);
        free(w); return NULL;
    }
    /* The handshake is done; curl no longer reads the header list. */
    curl_easy_setopt(w->curl, CURLOPT_HTTPHEADER, NULL);
    curl_slist_free_all(headers);
    return w;
}
void *ow_sys_ws_open(const char *url) { return ws_open(url, NULL); }
void *ow_sys_ws_open_header(const char *url, const char *header) { return header ? ws_open(url, header) : NULL; }
int ow_sys_ws_send(void *handle, const char *text) {
    struct ws *w = handle;
    if (!w || !text || strlen(text) > 16384) return -1;
    size_t sent = 0, len = strlen(text);
    CURLcode rc = curl_ws_send(w->curl, text, len, &sent, 0, CURLWS_TEXT);
    /* Partial send is not replayable; caller must close the connection on failure. */
    return rc == CURLE_OK && sent == len ? 0 : -1;
}
int ow_sys_ws_poll(void *handle) {
    struct ws *w = handle;
    if (!w) return -1;
    const struct curl_ws_frame *frame = NULL;
    w->len = 0; w->flags = 0; w->more = 0;
    CURLcode rc = curl_ws_recv(w->curl, w->buffer, sizeof(w->buffer)-1, &w->len, &frame);
    if (rc == CURLE_AGAIN) return 0;
    if (rc != CURLE_OK || !frame) return -1;
    w->buffer[w->len] = 0; w->flags = frame->flags;
    w->more = frame->bytesleft != 0;
    return 1;
}
const char *ow_sys_ws_data(void *handle) {
    struct ws *w = handle;
    return w && !memchr(w->buffer, 0, w->len) ? w->buffer : NULL;
}
int ow_sys_ws_flags(void *handle) { return handle ? ((struct ws *)handle)->flags : 0; }
int ow_sys_ws_more(void *handle) { return handle ? ((struct ws *)handle)->more : 0; }
int ow_sys_ws_close(void *handle) {
    struct ws *w = handle;
    if (w) { curl_easy_cleanup(w->curl); free(w); }
    return 0;
}
#else
int ow_sys_ws_available(void) { return 0; }
void *ow_sys_ws_open(const char *url) { (void)url; return NULL; }
void *ow_sys_ws_open_header(const char *url, const char *header) { (void)url; (void)header; return NULL; }
int ow_sys_ws_send(void *h, const char *s) { (void)h; (void)s; return -1; }
int ow_sys_ws_poll(void *h) { (void)h; return -1; }
const char *ow_sys_ws_data(void *h) { (void)h; return NULL; }
int ow_sys_ws_flags(void *h) { (void)h; return 0; }
int ow_sys_ws_more(void *h) { (void)h; return 0; }
int ow_sys_ws_close(void *h) { (void)h; return 0; }
#endif

/* SQLite driver: prepared statements, bound parameters and explicit ownership. */
void *ow_sys_sqlite_open(const char *path) {
    sqlite3 *db = NULL;
    if (!path || sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return NULL;
    }
    if (sqlite3_busy_timeout(db, 5000) != SQLITE_OK) { sqlite3_close(db); return NULL; }
    return db;
}
void *ow_sys_sqlite_prepare(void *db, const char *sql) {
    sqlite3_stmt *stmt = NULL;
    const char *tail = NULL;
    if (!db || !sql || sqlite3_prepare_v2(db, sql, -1, &stmt, &tail) != SQLITE_OK) return NULL;
    while (tail && (*tail == ' ' || *tail == '\t' || *tail == '\r' || *tail == '\n')) ++tail;
    if (!stmt || (tail && *tail)) { if (stmt) sqlite3_finalize(stmt); return NULL; }
    return stmt;
}
int ow_sys_sqlite_bind_text(void *stmt, int index, const char *value) {
    return stmt && value ? sqlite3_bind_text(stmt, index, value, -1, SQLITE_TRANSIENT) : SQLITE_MISUSE;
}
int ow_sys_sqlite_bind_int(void *stmt, int index, int value) {
    return stmt ? sqlite3_bind_int(stmt, index, value) : SQLITE_MISUSE;
}
int ow_sys_sqlite_step(void *stmt) { return stmt ? sqlite3_step(stmt) : SQLITE_MISUSE; }
const char *ow_sys_sqlite_text(void *stmt, int col) {
    if (!stmt || col < 0 || col >= sqlite3_column_count(stmt)) return NULL;
    const unsigned char *s = sqlite3_column_text(stmt, col);
    return s && !memchr(s, 0, sqlite3_column_bytes(stmt, col)) ? (const char *)s : NULL;
}
int ow_sys_sqlite_int(void *stmt, int col) { return stmt ? sqlite3_column_int(stmt, col) : 0; }
int ow_sys_sqlite_finalize(void *stmt) { return sqlite3_finalize(stmt); }
int ow_sys_sqlite_close(void *db) { return sqlite3_close(db); }

int ow_sys_fail(const char *message) { fputs(message, stderr); fputc('\n', stderr); abort(); }

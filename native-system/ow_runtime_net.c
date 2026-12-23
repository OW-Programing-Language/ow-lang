/* OW native runtime: HTTP client and server, WebSocket, TCP and UDP.
 * Every call that can block lets other OW tasks run meanwhile. */
#include "ow_runtime.h"
#include <arpa/inet.h>
#include <curl/curl.h>
#include <errno.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <openssl/evp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

extern void *ow_rt_json_get(void *, const char *);
extern int ow_rt_json_as_int(void *);

static pthread_once_t net_once = PTHREAD_ONCE_INIT;
static void net_setup(void) { curl_global_init(CURL_GLOBAL_DEFAULT); }
static int wait_fd(int fd, short events, double timeout_ms) { /* caller has left the gate */
    struct pollfd p = { fd, events, 0 };
    double until = ow_rt_now_ms() + timeout_ms;
    for (;;) {
        double left = until - ow_rt_now_ms();
        int r = poll(&p, 1, timeout_ms < 0 ? -1 : left < 0 ? 0 : left > 1e9 ? 1000000000 : (int)left + 1);
        if (r >= 0 || errno != EINTR) return r;
    }
}
static int write_all(int fd, const void *src, size_t n, double timeout_ms) {
    const char *p = src;
    while (n) {
        ssize_t k = send(fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (k > 0) { p += k; n -= (size_t)k; continue; }
        if (k < 0 && errno == EINTR) continue;
        if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && wait_fd(fd, POLLOUT, timeout_ms) > 0) continue;
        return -1;
    }
    return 0;
}
/* Unpooled buffers, usable from threads that never run OW code. */
static void raw_free(struct ow_blob *b) { if (b) { free(b->data); free(b); } }
static struct ow_blob *raw_new(void) {
    struct ow_blob *b = ow_rt_must(calloc(1, sizeof(*b)));
    b->cap = 1; b->data = ow_rt_must(calloc(1, 1));
    return b;
}
static void *blob_copy(const struct ow_blob *from) {
    struct ow_blob *b = ow_rt_blob(0);
    if (from) ow_rt_blob_add(b, from->data, from->len);
    return b;
}

/* ---- HTTP client ---- */
struct reply { long status; struct ow_blob *headers, *body; size_t limit; char error[CURL_ERROR_SIZE]; };
static void reply_free(void *p) { struct reply *r = p; raw_free(r->headers); raw_free(r->body); free(r); }
static size_t on_body(char *src, size_t size, size_t n, void *ctx) {
    struct reply *r = ctx;
    if (size * n > r->limit - r->body->len) return 0;
    ow_rt_blob_add(r->body, src, size * n);
    return size * n;
}
static size_t on_header(char *src, size_t size, size_t n, void *ctx) {
    struct reply *r = ctx;
    if (size * n > 5 && !memcmp(src, "HTTP/", 5)) r->headers->len = 0; /* keep the final response only */
    if (r->headers->len + size * n > 262144) return 0;
    ow_rt_blob_add(r->headers, src, size * n);
    return size * n;
}
/* Idle handles keep their connections open for reuse. */
static CURL *idle[16];
static int idle_count;
static CURL *client_take(void) { /* both run under the gate */
    pthread_once(&net_once, net_setup);
    return idle_count ? idle[--idle_count] : curl_easy_init();
}
static void client_give(CURL *c) {
    curl_easy_reset(c);
    if (idle_count < 16) idle[idle_count++] = c;
    else curl_easy_cleanup(c);
}
/* "Name: value" lines. A bad line fails the request instead of being sent. */
static int header_list(const char *lines, struct curl_slist **out) {
    while (lines && *lines) {
        size_t n = strcspn(lines, "\n");
        const char *colon = memchr(lines, ':', n);
        if (!colon || colon == lines || memchr(lines, '\r', n)) return 0;
        char *line = ow_rt_must(strndup(lines, n));
        struct curl_slist *next = curl_slist_append(*out, line);
        free(line);
        if (!next) return 0;
        *out = next;
        lines += n + (lines[n] == '\n');
    }
    return 1;
}
struct part { struct part *next; char *name, *file, *type; struct ow_blob *data; };
struct form { struct part *first, **last; };
/* options: timeout_ms, max_bytes, redirects (a JSON object, all optional).
 * Always returns a reply; status 0 means no complete response arrived. */
static struct reply *perform(const char *method, const char *url, const char *headers,
                             struct ow_blob *body, struct form *form, void *options) {
    struct reply *r = ow_rt_must(calloc(1, sizeof(*r)));
    r->headers = raw_new(); r->body = raw_new();
    ow_rt_auto(r, reply_free);
    int timeout = ow_rt_json_as_int(ow_rt_json_get(options, "timeout_ms"));
    int max = ow_rt_json_as_int(ow_rt_json_get(options, "max_bytes"));
    int redirects = ow_rt_json_as_int(ow_rt_json_get(options, "redirects"));
    r->limit = max > 0 ? (size_t)max : 16u << 20;
    CURL *c = client_take();
    struct curl_slist *list = NULL;
    curl_mime *mime = NULL;
    if (!c || !method || !url || !header_list(headers, &list)) {
        strcpy(r->error, "invalid request");
        goto done;
    }
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_PATH_AS_IS, 1L); /* "a/../b" typed by a user must not become "b" */
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, strncasecmp(url, "https:", 6) ? "http,https" : "https");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, redirects > 0 ? 1L : 0L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, (long)redirects);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, timeout > 0 ? (long)timeout : 30000L);
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, r->error);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, r);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, r);
    if (form) {
        mime = ow_rt_must(curl_mime_init(c));
        for (struct part *p = form->first; p; p = p->next) {
            curl_mimepart *m = ow_rt_must(curl_mime_addpart(mime));
            curl_mime_name(m, p->name);
            curl_mime_data(m, (char *)p->data->data, p->data->len);
            if (*p->file) curl_mime_filename(m, p->file);
            if (*p->type) curl_mime_type(m, p->type);
        }
        curl_easy_setopt(c, CURLOPT_MIMEPOST, mime);
    } else if (body) {
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)body->len);
        curl_easy_setopt(c, CURLOPT_COPYPOSTFIELDS, (char *)body->data);
    }
    if (!strcmp(method, "HEAD")) curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
    else curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
    ow_rt_leave();
    CURLcode rc = curl_easy_perform(c);
    ow_rt_enter();
    if (rc == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r->status);
    else if (!*r->error) snprintf(r->error, sizeof(r->error), "%s", curl_easy_strerror(rc));
done:
    if (c) client_give(c);
    curl_mime_free(mime);
    curl_slist_free_all(list);
    return r;
}
void *ow_rt_http(const char *method, const char *url, const char *headers, void *body, void *options) {
    return perform(method, url, headers, body, NULL, options);
}
int ow_rt_http_status(void *h) { return h ? (int)((struct reply *)h)->status : 0; }
const char *ow_rt_http_error(void *h) { return h ? ((struct reply *)h)->error : "no request"; }
const char *ow_rt_http_body(void *h) {
    struct reply *r = h;
    return r ? ow_rt_textn((char *)r->body->data, r->body->len) : NULL;
}
void *ow_rt_http_blob(void *h) { return blob_copy(h ? ((struct reply *)h)->body : NULL); }
static const char *find_header(const struct ow_blob *b, const char *name) {
    size_t n = strlen(name);
    for (size_t i = 0; i < b->len;) {
        const char *line = (const char *)b->data + i;
        size_t left = b->len - i;
        const char *eol = memchr(line, '\n', left);
        size_t len = eol ? (size_t)(eol - line) : left;
        if (len > n && line[n] == ':' && !strncasecmp(line, name, n)) {
            size_t a = n + 1, z = len;
            while (a < z && (line[a] == ' ' || line[a] == '\t')) a++;
            while (z > a && (line[z - 1] == '\r' || line[z - 1] == ' ')) z--;
            return ow_rt_textn(line + a, z - a);
        }
        i += len + 1;
    }
    return NULL;
}
const char *ow_rt_http_header(void *h, const char *name) {
    return h && name ? find_header(((struct reply *)h)->headers, name) : NULL;
}

static void form_free(void *v) {
    struct form *f = v;
    for (struct part *p = f->first, *n; p; p = n) {
        n = p->next;
        free(p->name); free(p->file); free(p->type); raw_free(p->data); free(p);
    }
    free(f);
}
void *ow_rt_form(void) {
    struct form *f = ow_rt_must(calloc(1, sizeof(*f)));
    f->last = &f->first;
    return ow_rt_auto(f, form_free);
}
int ow_rt_form_add(void *h, const char *name, const char *file, const char *type, void *blob) {
    struct form *f = h;
    struct ow_blob *b = blob;
    if (!f || !name || !b) return -1;
    struct part *p = ow_rt_must(calloc(1, sizeof(*p)));
    p->name = ow_rt_must(strdup(name));
    p->file = ow_rt_must(strdup(file ? file : ""));
    p->type = ow_rt_must(strdup(type ? type : ""));
    p->data = raw_new();
    ow_rt_blob_add(p->data, b->data, b->len);
    *f->last = p;
    f->last = &p->next;
    return 0;
}
void *ow_rt_http_form(const char *method, const char *url, const char *headers, void *form, void *options) {
    return perform(method, url, headers, NULL, form, options);
}

/* ---- WebSocket: client through libcurl, server side over an accepted socket ---- */
#define WS_LIMIT (64u << 20)
struct ws {
    CURL *curl;
    int fd, users, closed, code, done, binary;
    struct ow_blob *in;  /* message being assembled, then the last message */
    struct ow_blob *raw; /* server side: undecoded bytes */
    char reason[128];    /* text of the close frame */
    struct ws *next;     /* sockets with a name */
    char *name;
};
static struct ws *named;
static void ws_unname(struct ws *w) {
    struct ws **at = &named;
    while (*at && *at != w) at = &(*at)->next;
    if (*at) *at = w->next;
    free(w->name); w->name = NULL;
}
static void ws_drop(struct ws *w) {
    if (--w->users) return;
    ws_unname(w);
    if (w->curl) curl_easy_cleanup(w->curl);
    else if (w->fd >= 0) close(w->fd);
    raw_free(w->in); raw_free(w->raw); free(w);
}
static struct ws *ws_new(CURL *c, int fd) {
    struct ws *w = ow_rt_must(calloc(1, sizeof(*w)));
    w->curl = c; w->fd = fd; w->users = 1; w->code = 1006;
    w->in = raw_new(); w->raw = raw_new();
    return w;
}
/* NULL when the connection or the upgrade fails. Close with ow_rt_ws_close. */
void *ow_rt_ws_connect(const char *url, const char *headers, int timeout_ms) {
    if (!url || (strncmp(url, "wss://", 6) && strncmp(url, "ws://", 5))) return NULL;
    pthread_once(&net_once, net_setup);
    CURL *c = curl_easy_init();
    struct curl_slist *list = NULL;
    curl_socket_t fd = CURL_SOCKET_BAD;
    if (!c || !header_list(headers, &list)) goto fail;
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(c, CURLOPT_CONNECT_ONLY, 2L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, (long)(timeout_ms > 0 ? timeout_ms : 15000));
    ow_rt_leave();
    CURLcode rc = curl_easy_perform(c);
    ow_rt_enter();
    if (rc != CURLE_OK || curl_easy_getinfo(c, CURLINFO_ACTIVESOCKET, &fd) != CURLE_OK || fd == CURL_SOCKET_BAD) goto fail;
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, NULL);
    curl_slist_free_all(list);
    return ws_new(c, (int)fd);
fail:
    curl_slist_free_all(list);
    if (c) curl_easy_cleanup(c);
    return NULL;
}
/* Sends keep the gate, so frames from two tasks never interleave. */
static int ws_frame(struct ws *w, int op, const void *data, size_t n) { /* unmasked server frame */
    unsigned char head[10];
    size_t h = 2;
    head[0] = (unsigned char)(0x80 | op);
    if (n < 126) head[1] = (unsigned char)n;
    else if (n < 65536) { head[1] = 126; head[2] = (unsigned char)(n >> 8); head[3] = (unsigned char)n; h = 4; }
    else { head[1] = 127; for (int i = 0; i < 8; i++) head[2 + i] = (unsigned char)((uint64_t)n >> (56 - 8 * i)); h = 10; }
    if (write_all(w->fd, head, h, 5000) || write_all(w->fd, data, n, 5000)) { w->closed = 1; return -1; }
    return 0;
}
static int ws_send(struct ws *w, const void *data, size_t n, int binary) {
    if (!w || w->closed) return -1;
    if (!w->curl) return ws_frame(w, binary ? 2 : 1, data, n);
    const char *p = data;
    double until = ow_rt_now_ms() + 5000;
    for (;;) {
        size_t sent = 0;
        CURLcode rc = curl_ws_send(w->curl, p, n, &sent, 0, binary ? CURLWS_BINARY : CURLWS_TEXT);
        p += sent; n -= sent;
        if (rc == CURLE_OK && !n) return 0;
        if ((rc != CURLE_OK && rc != CURLE_AGAIN) || ow_rt_now_ms() > until || wait_fd(w->fd, POLLOUT, 1000) < 0) {
            w->closed = 1;
            return -1;
        }
    }
}
int ow_rt_ws_send(void *h, const char *text) { return text ? ws_send(h, text, strlen(text), 0) : -1; }
int ow_rt_ws_send_blob(void *h, void *blob) {
    struct ow_blob *b = blob;
    return b ? ws_send(h, b->data, b->len, 1) : -1;
}
static int ws_fail(struct ws *w, int code) { w->closed = 1; w->code = code; return -1; }
static int ws_closed(struct ws *w, const unsigned char *p, size_t n) {
    if (n > 2) memcpy(w->reason, p + 2, n - 2 < sizeof(w->reason) ? n - 2 : sizeof(w->reason) - 1);
    return ws_fail(w, n >= 2 ? p[0] << 8 | p[1] : 1005);
}
/* One step: 1 message ready, 0 would block, -1 closed, 2 progress. */
static int ws_step_client(struct ws *w) {
    char buf[16384];
    size_t n = 0;
    const struct curl_ws_frame *f = NULL;
    CURLcode rc = curl_ws_recv(w->curl, buf, sizeof(buf), &n, &f);
    if (rc == CURLE_AGAIN) return 0;
    if (rc != CURLE_OK || !f) return ws_fail(w, 1006);
    if (f->flags & CURLWS_CLOSE) return ws_closed(w, (unsigned char *)buf, n);
    if (f->flags & (CURLWS_PING | CURLWS_PONG)) return 2;
    if (f->flags & CURLWS_BINARY) w->binary = 1;
    if (w->in->len + n > WS_LIMIT) return ws_fail(w, 1009);
    ow_rt_blob_add(w->in, buf, n);
    return f->bytesleft == 0 && !(f->flags & CURLWS_CONT) ? 1 : 2;
}
static int ws_step_server(struct ws *w) {
    unsigned char *d = w->raw->data;
    size_t have = w->raw->len;
    if (have >= 2) {
        uint64_t n = d[1] & 127;
        size_t h = n == 126 ? 4 : n == 127 ? 10 : 2;
        if (!(d[1] & 128) || (d[0] & 0x70)) return ws_fail(w, 1002);
        if (have >= h) {
            if (h == 4) n = (uint64_t)(d[2] << 8 | d[3]);
            if (h == 10) { n = 0; for (int i = 0; i < 8; i++) n = n << 8 | d[2 + i]; }
            if (n > WS_LIMIT || w->in->len + n > WS_LIMIT) return ws_fail(w, 1009);
            if (have >= h + 4 + n) {
                int op = d[0] & 15, result = 2;
                unsigned char *mask = d + h, *body = mask + 4;
                for (uint64_t i = 0; i < n; i++) body[i] ^= mask[i & 3];
                if (op == 8) return ws_closed(w, body, (size_t)n);
                if (op == 9) ws_frame(w, 10, body, (size_t)n);
                if (op <= 2) {
                    if (op) w->binary = op == 2;
                    ow_rt_blob_add(w->in, body, (size_t)n);
                    if (d[0] & 128) result = 1;
                }
                size_t used = h + 4 + (size_t)n;
                memmove(d, d + used, have - used);
                w->raw->len = have - used;
                return result;
            }
        }
    }
    char buf[16384];
    ssize_t k = recv(w->fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    if (k <= 0) return ws_fail(w, 1006);
    ow_rt_blob_add(w->raw, buf, (size_t)k);
    return 2;
}
/* 1 text, 2 binary, 0 timeout, -1 closed. One receiving task per socket. */
int ow_rt_ws_receive(void *h, double timeout_ms) {
    struct ws *w = h;
    if (!w) return -1;
    if (w->done) { w->in->len = 0; w->done = w->binary = 0; }
    double until = ow_rt_now_ms() + timeout_ms;
    int result;
    w->users++;
    for (;;) {
        int s = w->closed ? -1 : w->curl ? ws_step_client(w) : ws_step_server(w);
        if (s == 1) { w->done = 1; result = w->binary ? 2 : 1; break; }
        if (s < 0) { result = -1; break; }
        if (s == 2) continue;
        double left = timeout_ms < 0 ? 250 : until - ow_rt_now_ms();
        if (left <= 0) { result = 0; break; }
        int fd = w->fd;
        ow_rt_leave();
        wait_fd(fd, POLLIN, left > 250 ? 250 : left); /* short waits notice a close from another task */
        ow_rt_enter();
    }
    ws_drop(w);
    return result;
}
const char *ow_rt_ws_text(void *h) {
    struct ws *w = h;
    return w && w->done ? ow_rt_textn((char *)w->in->data, w->in->len) : NULL;
}
void *ow_rt_ws_blob(void *h) { struct ws *w = h; return blob_copy(w && w->done ? w->in : NULL); }
int ow_rt_ws_code(void *h) { return h ? ((struct ws *)h)->code : 1006; }
const char *ow_rt_ws_reason(void *h) { /* text the other side closed with */
    struct ws *w = h;
    return w ? ow_rt_text(ow_rt_utf8(w->reason, strlen(w->reason))) : NULL;
}
/* Lets other tasks reach an open socket. A name belongs to the socket that took it last. */
int ow_rt_ws_name(void *h, const char *name) {
    struct ws *w = h;
    if (!w || !name) return -1;
    for (struct ws *o = named; o; o = o->next) if (!strcmp(o->name, name)) { ws_unname(o); break; }
    if (w->name) ws_unname(w);
    w->name = ow_rt_must(strdup(name));
    w->next = named; named = w;
    return 0;
}
/* NULL when no open socket has the name. Use the result before the next waiting call. */
void *ow_rt_ws_named(const char *name) {
    struct ws *w = named;
    while (w && name && strcmp(w->name, name)) w = w->next;
    return w && name && !w->closed ? w : NULL;
}
/* Sends a close frame with a short explanation. A task waiting on the socket returns -1. */
int ow_rt_ws_refuse(void *h, int code, const char *reason) {
    struct ws *w = h;
    if (!w || w->closed) return 0;
    unsigned char body[125] = { (unsigned char)(code >> 8), (unsigned char)code };
    size_t sent, n = code ? 2 : 0, text = n && reason ? strlen(reason) : 0;
    if (text > sizeof(body) - 2) text = sizeof(body) - 2;
    if (text) memcpy(body + 2, reason, text);
    if (!w->curl) ws_frame(w, 8, body, n + text);
    else curl_ws_send(w->curl, body, n + text, &sent, 0, CURLWS_CLOSE);
    w->closed = 1;
    return 0;
}
int ow_rt_ws_shutdown(void *h, int code) { return ow_rt_ws_refuse(h, code, NULL); }
/* Frees the handle; it must not be used afterwards. */
int ow_rt_ws_close(void *h, int code) {
    if (h) { ow_rt_ws_shutdown(h, code); ws_drop(h); }
    return 0;
}

/* ---- HTTP server: one request per connection, handled by any OW task ---- */
struct request {
    struct request *next;
    int fd, answered, refs;
    char *method, *path, *query, peer[64];
    struct ow_blob *head, *body;
};
struct server {
    int fd, port, connections;
    size_t max_body;
    struct request *first, **last;
    pthread_mutex_t lock;
    pthread_cond_t arrived;
};
struct accepted { struct server *server; int fd; char peer[64]; };

static const char *reason(int s) {
    switch (s) {
        case 200: return "OK"; case 201: return "Created"; case 202: return "Accepted"; case 204: return "No Content";
        case 302: return "Found"; case 400: return "Bad Request"; case 401: return "Unauthorized"; case 403: return "Forbidden";
        case 404: return "Not Found"; case 405: return "Method Not Allowed"; case 408: return "Request Timeout";
        case 413: return "Payload Too Large"; case 429: return "Too Many Requests"; case 500: return "Internal Server Error";
        case 503: return "Service Unavailable"; default: return "Status";
    }
}
static void answer(int fd, int status, const char *headers, const void *body, size_t n) {
    char head[4096 + 256]; /* room for ow_rt_request_reply_with */
    int h = snprintf(head, sizeof(head), "HTTP/1.1 %d %s\r\n%sContent-Length: %zu\r\nConnection: close\r\n\r\n", status, reason(status), headers, n);
    if (!write_all(fd, head, (size_t)h, 5000)) write_all(fd, body, n, 5000);
}
static void hang_up(int fd) { /* unread input would turn close() into a reset that loses the reply */
    char buf[4096];
    shutdown(fd, SHUT_WR);
    for (int i = 0; i < 64 && wait_fd(fd, POLLIN, 200) > 0 && recv(fd, buf, sizeof(buf), MSG_DONTWAIT) > 0; i++) {}
    close(fd);
}
static void request_drop(void *p) {
    struct request *r = p;
    if (--r->refs) return;
    if (r->fd >= 0) {
        if (!r->answered) answer(r->fd, 500, "", "", 0); /* a handler that never replied */
        close(r->fd);
    }
    free(r->method); free(r->path); free(r->query);
    raw_free(r->head); raw_free(r->body); free(r);
}
/* Reads one request with a 10 s budget. Returns 0, an HTTP error status, or -1. */
static int read_request(int fd, size_t max_body, struct request *r) {
    double until = ow_rt_now_ms() + 10000;
    char buf[8192];
    size_t end = 0;
    while (!end) {
        double left = until - ow_rt_now_ms();
        if (left <= 0 || wait_fd(fd, POLLIN, left) <= 0) return 408;
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) return -1;
        ow_rt_blob_add(r->head, buf, (size_t)n);
        char *hit = memmem(r->head->data, r->head->len, "\r\n\r\n", 4);
        if (hit) end = (size_t)(hit - (char *)r->head->data) + 2;
        else if (r->head->len > 65536) return 413;
    }
    ow_rt_blob_add(r->body, r->head->data + end + 2, r->head->len - end - 2);
    r->head->len = end;
    r->head->data[end] = 0; /* every line, the last included, ends in CRLF */
    char *line = (char *)r->head->data;
    if (strlen(line) != end) return 400;
    char *eol = strstr(line, "\r\n");
    char *sp = memchr(line, ' ', (size_t)(eol - line));
    char *sp2 = sp ? memchr(sp + 1, ' ', (size_t)(eol - sp - 1)) : NULL;
    if (!sp2 || sp == line || sp[1] != '/' || strncmp(sp2 + 1, "HTTP/1.", 7)) return 400;
    char *q = memchr(sp + 1, '?', (size_t)(sp2 - sp - 1));
    r->method = ow_rt_must(strndup(line, (size_t)(sp - line)));
    r->path = ow_rt_must(strndup(sp + 1, (size_t)((q ? q : sp2) - sp - 1)));
    r->query = ow_rt_must(q ? strndup(q + 1, (size_t)(sp2 - q - 1)) : strdup(""));
    size_t want = 0;
    int lengths = 0, expect = 0;
    for (char *h = eol + 2; *h; h = strstr(h, "\r\n") + 2) {
        if (!strncasecmp(h, "Transfer-Encoding:", 18)) return 400; /* no chunked bodies, so no smuggling */
        if (!strncasecmp(h, "Expect:", 7)) expect = 1;
        if (strncasecmp(h, "Content-Length:", 15)) continue;
        char *v = h + 15, *stop;
        while (*v == ' ') v++;
        if (*v < '0' || *v > '9' || lengths++) return 400;
        errno = 0;
        unsigned long long size = strtoull(v, &stop, 10);
        if (errno || *stop != '\r') return 400;
        if (size > max_body) return 413;
        want = (size_t)size;
    }
    if (expect && r->body->len < want) write_all(fd, "HTTP/1.1 100 Continue\r\n\r\n", 25, 1000);
    while (r->body->len < want) {
        double left = until - ow_rt_now_ms();
        if (left <= 0 || wait_fd(fd, POLLIN, left) <= 0) return 408;
        size_t ask = want - r->body->len;
        ssize_t n = recv(fd, buf, ask < sizeof(buf) ? ask : sizeof(buf), 0);
        if (n <= 0) return -1;
        ow_rt_blob_add(r->body, buf, (size_t)n);
    }
    return 0;
}
static void *connection_main(void *arg) {
    struct accepted *a = arg;
    struct server *s = a->server;
    struct request *r = ow_rt_must(calloc(1, sizeof(*r)));
    r->fd = a->fd; r->refs = 1; r->head = raw_new(); r->body = raw_new();
    memcpy(r->peer, a->peer, sizeof(r->peer));
    free(a);
    int bad = read_request(r->fd, s->max_body, r);
    if (bad) { /* answered here, never seen by OW code */
        if (bad > 0) { answer(r->fd, bad, "", "", 0); hang_up(r->fd); }
        else close(r->fd);
        r->fd = -1;
        request_drop(r);
    }
    pthread_mutex_lock(&s->lock);
    s->connections--;
    if (!bad) { *s->last = r; s->last = &r->next; pthread_cond_signal(&s->arrived); }
    pthread_mutex_unlock(&s->lock);
    return NULL;
}
static int thread_start(void *(*fn)(void *), void *arg) {
    pthread_t id;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 512u << 10);
    int rc = pthread_create(&id, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return rc;
}
static void *accept_main(void *arg) {
    struct server *s = arg;
    for (;;) {
        struct sockaddr_storage peer;
        socklen_t len = sizeof(peer);
        int fd = accept4(s->fd, (struct sockaddr *)&peer, &len, SOCK_CLOEXEC);
        if (fd < 0) { if (errno == EMFILE || errno == ENFILE) usleep(100000); continue; }
        pthread_mutex_lock(&s->lock);
        int busy = s->connections >= 128;
        if (!busy) s->connections++;
        pthread_mutex_unlock(&s->lock);
        if (busy) { close(fd); continue; }
        struct accepted *a = ow_rt_must(calloc(1, sizeof(*a)));
        a->server = s; a->fd = fd;
        getnameinfo((struct sockaddr *)&peer, len, a->peer, sizeof(a->peer), NULL, 0, NI_NUMERICHOST);
        if (thread_start(connection_main, a)) {
            close(fd); free(a);
            pthread_mutex_lock(&s->lock); s->connections--; pthread_mutex_unlock(&s->lock);
        }
    }
    return NULL;
}
static int listen_on(const char *host, int port) {
    struct addrinfo hints = { .ai_flags = AI_PASSIVE, .ai_socktype = SOCK_STREAM, .ai_family = AF_UNSPEC }, *list = NULL;
    char p[16];
    int fd = -1;
    snprintf(p, sizeof(p), "%d", port);
    if (getaddrinfo(host && *host ? host : NULL, p, &hints, &list)) return -1;
    for (int family = AF_INET6; fd < 0; family = AF_INET) { /* dual-stack IPv6 first */
        for (struct addrinfo *a = list; a && fd < 0; a = a->ai_next) {
            if (a->ai_family != family || (fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, 0)) < 0) continue;
            int on = 1, off = 0;
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
            if (family == AF_INET6) setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
            if (bind(fd, a->ai_addr, a->ai_addrlen) || listen(fd, 64)) { close(fd); fd = -1; }
        }
        if (family == AF_INET) break;
    }
    freeaddrinfo(list);
    return fd;
}
/* An empty host listens on every interface; port 0 picks a free one.
 * NULL when the port cannot be bound. The server lives until the process exits. */
void *ow_rt_serve(const char *host, int port, int max_body) {
    int fd = port < 0 || port > 65535 ? -1 : listen_on(host, port);
    if (fd < 0) return NULL;
    struct server *s = ow_rt_must(calloc(1, sizeof(*s)));
    s->fd = fd; s->max_body = max_body > 0 ? (size_t)max_body : 1u << 20; s->last = &s->first;
    pthread_mutex_init(&s->lock, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&s->arrived, &ca);
    pthread_condattr_destroy(&ca);
    struct sockaddr_storage me;
    socklen_t n = sizeof(me);
    getsockname(fd, (struct sockaddr *)&me, &n);
    s->port = ntohs(me.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&me)->sin6_port : ((struct sockaddr_in *)&me)->sin_port);
    if (thread_start(accept_main, s)) { close(fd); free(s); return NULL; }
    return s;
}
int ow_rt_serve_port(void *h) { return h ? ((struct server *)h)->port : -1; }
/* Next request, or NULL on timeout. */
void *ow_rt_serve_next(void *h, double timeout_ms) {
    struct server *s = h;
    if (!s) return NULL;
    double until = ow_rt_now_ms() + (timeout_ms < 0 ? 1e11 : timeout_ms);
    struct timespec t = { (time_t)(until / 1000), 0 };
    t.tv_nsec = (long)((until - (double)t.tv_sec * 1000) * 1e6);
    ow_rt_leave();
    pthread_mutex_lock(&s->lock);
    while (!s->first && pthread_cond_timedwait(&s->arrived, &s->lock, &t) != ETIMEDOUT) {}
    struct request *r = s->first;
    if (r) {
        s->first = r->next;
        if (!s->first) s->last = &s->first;
        r->next = NULL;
    }
    pthread_mutex_unlock(&s->lock);
    ow_rt_enter();
    return r ? ow_rt_auto(r, request_drop) : NULL;
}
/* Hands a request to another task: share it here, adopt the token exactly once there. */
const char *ow_rt_request_share(void *h) {
    char b[32];
    if (!h) return NULL;
    ((struct request *)h)->refs++;
    snprintf(b, sizeof(b), "%p", h);
    return ow_rt_text(strdup(b));
}
void *ow_rt_request_adopt(const char *token) {
    void *h = NULL;
    return token && sscanf(token, "%p", &h) == 1 ? ow_rt_auto(h, request_drop) : NULL;
}
const char *ow_rt_request_method(void *h) { return h ? ((struct request *)h)->method : NULL; }
const char *ow_rt_request_path(void *h) { return h ? ((struct request *)h)->path : NULL; }
const char *ow_rt_request_query(void *h) { return h ? ((struct request *)h)->query : NULL; }
const char *ow_rt_request_peer(void *h) { return h ? ((struct request *)h)->peer : NULL; }
const char *ow_rt_request_header(void *h, const char *name) {
    return h && name ? find_header(((struct request *)h)->head, name) : NULL;
}
void *ow_rt_request_body(void *h) { return blob_copy(h ? ((struct request *)h)->body : NULL); }
int ow_rt_request_reply_with(void *h, int status, const char *headers, void *blob);
int ow_rt_request_reply(void *h, int status, const char *type, void *blob) {
    char head[256] = "";
    if (!type || strlen(type) > 200 || strpbrk(type, "\r\n")) return -1;
    if (*type) snprintf(head, sizeof(head), "Content-Type: %s", type);
    return ow_rt_request_reply_with(h, status, head, blob);
}
/* headers: "Name: value" lines. Content-Length and Connection are added. */
int ow_rt_request_reply_with(void *h, int status, const char *headers, void *blob) {
    struct request *r = h;
    struct ow_blob *b = blob;
    if (!r || r->answered || status < 200 || status > 599 || !headers || strchr(headers, '\r')) return -1;
    char head[4096];
    size_t used = 0;
    for (const char *line = headers; *line;) {
        size_t n = strcspn(line, "\n");
        if (n && (!memchr(line, ':', n) || used + n + 3 > sizeof(head))) return -1;
        if (n) used += (size_t)snprintf(head + used, sizeof(head) - used, "%.*s\r\n", (int)n, line);
        line += n + (line[n] == '\n');
    }
    head[used] = 0;
    r->answered = 1;
    ow_rt_leave();
    answer(r->fd, status, head, b ? (void *)b->data : "", b ? b->len : 0);
    ow_rt_enter();
    return 0;
}
/* Turns an upgrade request into a server-side WebSocket; NULL if it is not one. */
void *ow_rt_request_websocket(void *h) {
    struct request *r = h;
    const char *key = r && !r->answered ? find_header(r->head, "Sec-WebSocket-Key") : NULL;
    if (!key || strlen(key) != 24) return NULL;
    char text[80], out[200];
    unsigned char sum[EVP_MAX_MD_SIZE], b64[32];
    unsigned n = 0;
    snprintf(text, sizeof(text), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    if (!EVP_Digest(text, strlen(text), sum, &n, EVP_sha1(), NULL)) return NULL;
    EVP_EncodeBlock(b64, sum, (int)n);
    int len = snprintf(out, sizeof(out), "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", (char *)b64);
    r->answered = 1;
    if (write_all(r->fd, out, (size_t)len, 5000)) return NULL;
    struct ws *w = ws_new(NULL, r->fd);
    r->fd = -1;
    ow_rt_blob_add(w->raw, r->body->data, r->body->len); /* frames that came with the request */
    return w;
}

/* ---- TCP and UDP ---- */
struct sock { int fd, users, closed; };
/* Why this task's last socket call failed. */
static __thread char sock_reason[400];
static void sock_cause(int err, char *out, size_t size) { /* "connection refused": lower case, so it reads well in a sentence */
    snprintf(out, size, "%s", strerror(err));
    if (out[0] >= 'A' && out[0] <= 'Z' && !(out[1] >= 'A' && out[1] <= 'Z')) out[0] += 'a' - 'A';
}
static void sock_name(const struct sockaddr *a, socklen_t len, char *out, size_t size) { /* 1.2.3.4:80 or [::1]:80 */
    char host[80] = "", port[8] = "";
    getnameinfo(a, len, host, sizeof(host), port, sizeof(port), NI_NUMERICHOST | NI_NUMERICSERV);
    snprintf(out, size, strchr(host, ':') ? "[%s]:%s" : "%s:%s", host, port);
}
static void sock_failed(int fd, const char *what, int err) { /* err 0: the wait timed out */
    struct sockaddr_storage here, there;
    socklen_t n = sizeof(here), m = sizeof(there);
    char from[100] = "", to[100] = "", why[100];
    if (!getsockname(fd, (struct sockaddr *)&here, &n)) sock_name((struct sockaddr *)&here, n, from, sizeof(from));
    if (!getpeername(fd, (struct sockaddr *)&there, &m)) sock_name((struct sockaddr *)&there, m, to, sizeof(to));
    sock_cause(err, why, sizeof(why));
    if (err) snprintf(sock_reason, sizeof(sock_reason), "%s tcp %s->%s: %s: %s", what, from, to, what, why);
    else snprintf(sock_reason, sizeof(sock_reason), "%s tcp %s->%s: i/o timeout", what, from, to);
}
const char *ow_rt_sock_error(void) { return ow_rt_textn(sock_reason, strlen(sock_reason)); }

static int dial_failed(const struct addrinfo *a, int err) { /* err 0: the wait timed out */
    if (sock_reason[0]) return -1; /* the first address explains the failure best */
    char name[100], why[100];
    sock_name(a->ai_addr, a->ai_addrlen, name, sizeof(name));
    sock_cause(err, why, sizeof(why));
    if (err) snprintf(sock_reason, sizeof(sock_reason), "dial tcp %s: connect: %s", name, why);
    else snprintf(sock_reason, sizeof(sock_reason), "dial tcp %s: i/o timeout", name);
    return -1;
}
static int dial(const char *host, int port, int type, int timeout_ms) { /* caller has left the gate */
    struct addrinfo hints = { .ai_socktype = type, .ai_family = AF_UNSPEC }, *list = NULL;
    char p[16];
    int fd = -1, on = 1;
    sock_reason[0] = 0;
    snprintf(p, sizeof(p), "%d", port);
    if (getaddrinfo(host, p, &hints, &list)) {
        snprintf(sock_reason, sizeof(sock_reason), "dial tcp: lookup %.200s: no such host", host);
        return -1;
    }
    for (struct addrinfo *a = list; a && fd < 0; a = a->ai_next) {
        if ((fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, a->ai_protocol)) < 0) continue;
        if (!connect(fd, a->ai_addr, a->ai_addrlen)) break;
        int err = errno, late = 0;
        socklen_t n = sizeof(err);
        if (err == EINPROGRESS) {
            late = wait_fd(fd, POLLOUT, timeout_ms) <= 0;
            if (!late && !getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &n) && !err) break;
        }
        close(fd);
        fd = dial_failed(a, late ? 0 : err);
    }
    freeaddrinfo(list);
    if (fd >= 0 && type == SOCK_STREAM) setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    return fd;
}
static struct sock *sock_new(int fd) {
    struct sock *s = ow_rt_must(calloc(1, sizeof(*s)));
    s->fd = fd; s->users = 1;
    return s;
}
static void *sock_open(const char *host, int port, int type, int timeout_ms) {
    snprintf(sock_reason, sizeof(sock_reason), "dial tcp: invalid address");
    if (!host || !*host || port < 1 || port > 65535) return NULL;
    char *name = ow_rt_must(strdup(host)); /* the OW string may go away while others run */
    ow_rt_leave();
    int fd = dial(name, port, type, timeout_ms > 0 ? timeout_ms : 10000);
    ow_rt_enter();
    free(name);
    return fd < 0 ? NULL : sock_new(fd);
}
static void sock_drop(struct sock *s) { if (!--s->users) { close(s->fd); free(s); } }
void *ow_rt_tcp_connect(const char *host, int port, int timeout_ms) { return sock_open(host, port, SOCK_STREAM, timeout_ms); }
void *ow_rt_udp_connect(const char *host, int port) { return sock_open(host, port, SOCK_DGRAM, 5000); }
/* A listening socket: an empty host means every interface, port 0 picks a free one. */
void *ow_rt_tcp_listen(const char *host, int port) {
    int fd = port < 0 || port > 65535 ? -1 : listen_on(host, port);
    return fd < 0 ? NULL : sock_new(fd);
}
int ow_rt_sock_port(void *h) { /* the local port */
    struct sockaddr_storage me;
    socklen_t n = sizeof(me);
    if (!h || getsockname(((struct sock *)h)->fd, (struct sockaddr *)&me, &n)) return -1;
    return ntohs(me.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&me)->sin6_port : ((struct sockaddr_in *)&me)->sin_port);
}
/* The next connection; NULL on timeout or when the listener was closed. */
void *ow_rt_tcp_accept(void *h, double timeout_ms) {
    struct sock *s = h;
    if (!s || s->closed) return NULL;
    s->users++;
    ow_rt_leave();
    int fd = wait_fd(s->fd, POLLIN, timeout_ms) > 0 ? accept4(s->fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK) : -1;
    ow_rt_enter();
    sock_drop(s);
    return fd < 0 ? NULL : sock_new(fd);
}
int ow_rt_sock_send(void *h, void *blob) {
    struct sock *s = h;
    struct ow_blob *b = blob;
    if (!s || s->closed || !b) return -1;
    s->users++;
    ow_rt_leave();
    int rc = write_all(s->fd, b->data, b->len, 10000);
    if (rc) sock_failed(s->fd, "write", errno == EAGAIN || errno == EWOULDBLOCK ? 0 : errno);
    ow_rt_enter();
    sock_drop(s);
    return rc;
}
/* exact 1: exactly max bytes; exact 0: whatever arrives first (one datagram for UDP).
 * NULL on timeout, error, or end of stream: ow_rt_sock_error tells which. */
void *ow_rt_sock_receive(void *h, int max, int exact, double timeout_ms) {
    struct sock *s = h;
    if (!s || s->closed || max <= 0 || max > 64 << 20) return NULL;
    struct ow_blob *b = ow_rt_blob((size_t)max);
    double until = ow_rt_now_ms() + timeout_ms;
    int ok = 0;
    s->users++;
    ow_rt_leave();
    while (!ok) {
        double left = until - ow_rt_now_ms();
        if (wait_fd(s->fd, POLLIN, left > 0 ? left : 0) <= 0) { sock_failed(s->fd, "read", 0); break; }
        ssize_t n = recv(s->fd, b->data + b->len, (size_t)max - b->len, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n < 0) sock_failed(s->fd, "read", errno);
        if (!n) snprintf(sock_reason, sizeof(sock_reason), b->len ? "unexpected EOF" : "EOF");
        if (n <= 0) break;
        b->len += (size_t)n;
        ok = !exact || b->len == (size_t)max;
    }
    ow_rt_enter();
    sock_drop(s);
    return ok ? b : NULL;
}
/* The numeric addresses of a host, one per line; empty when it is unknown.
 * Connecting to one of them reaches exactly the address that was checked. */
const char *ow_rt_net_lookup(const char *host) {
    struct addrinfo hints = { .ai_socktype = SOCK_STREAM, .ai_family = AF_UNSPEC }, *list = NULL;
    char out[4096] = "", one[NI_MAXHOST];
    size_t used = 0;
    if (!host || !*host) return ow_rt_text(strdup(""));
    char *name = ow_rt_must(strdup(host));
    ow_rt_leave();
    if (getaddrinfo(name, NULL, &hints, &list)) list = NULL;
    for (struct addrinfo *a = list; a; a = a->ai_next) {
        if (getnameinfo(a->ai_addr, a->ai_addrlen, one, sizeof(one), NULL, 0, NI_NUMERICHOST)) continue;
        size_t n = strlen(one);
        if (used + n + 2 > sizeof(out)) break;
        used += (size_t)snprintf(out + used, sizeof(out) - used, "%s%s", used ? "\n" : "", one);
    }
    if (list) freeaddrinfo(list);
    free(name);
    ow_rt_enter();
    return ow_rt_text(strdup(out));
}
/* Copies both ways between two connections until one side ends; everything it
 * sent has been passed on by then. 0 at such an end, -1 when a connection fails
 * or nothing moves for idle_ms. Close both afterwards. */
struct flow { char data[65536]; size_t at, len; };
static int relay(const int fd[2], struct flow *way, double idle_ms) { /* way[i]: what fd[i] sent */
    for (;;) {
        struct pollfd p[2];
        for (int i = 0; i < 2; i++) {
            p[i].events = (short)((way[i].len ? 0 : POLLIN) | (way[!i].len ? POLLOUT : 0));
            p[i].fd = p[i].events ? fd[i] : -1; /* else a hang-up would be reported again and again */
            p[i].revents = 0;
        }
        int ready = poll(p, 2, idle_ms > 1e9 ? 1000000000 : (int)idle_ms + 1);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) return -1;
        for (int i = 0; i < 2; i++) {
            struct flow *in = &way[i], *out = &way[!i];
            if (out->len && p[i].revents) {
                ssize_t n = send(fd[i], out->data + out->at, out->len, MSG_NOSIGNAL | MSG_DONTWAIT);
                if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return -1;
                if (n > 0) { out->at += (size_t)n; out->len -= (size_t)n; }
            }
            if ((p[i].events & POLLIN) && p[i].revents) {
                ssize_t n = recv(fd[i], in->data, sizeof(in->data), MSG_DONTWAIT);
                if (!n) return 0;
                if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return -1;
                if (n > 0) { in->at = 0; in->len = (size_t)n; }
            }
        }
    }
}
int ow_rt_sock_relay(void *a, void *b, double idle_ms) {
    struct sock *s = a, *t = b;
    if (!s || !t || s == t || s->closed || t->closed || idle_ms <= 0) return -1;
    struct flow *way = ow_rt_must(calloc(2, sizeof(*way)));
    int fd[2] = { s->fd, t->fd };
    s->users++; t->users++;
    ow_rt_leave();
    int rc = relay(fd, way, idle_ms);
    ow_rt_enter();
    sock_drop(s); sock_drop(t);
    free(way);
    return rc;
}
/* Wakes a task blocked on the socket, then frees the handle. */
int ow_rt_sock_close(void *h) {
    struct sock *s = h;
    if (s && !s->closed) { s->closed = 1; shutdown(s->fd, SHUT_RDWR); sock_drop(s); }
    return 0;
}

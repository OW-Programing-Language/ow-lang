/* OW native runtime, optional part: AMQP 0-9-1 client (RabbitMQ) through librabbitmq.
 * Link only with programs that import Amqp.ow. */
#include "ow_runtime.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/framing.h>
#include <rabbitmq-c/ssl_socket.h>
#include <rabbitmq-c/tcp_socket.h>
#include <stdio.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define CHANNEL 1
#define FRAME_MAX 131072
#define TICK_MS 200 /* how soon an idle connection notices heartbeats and a close */

/* A message as it left the socket; "info" is the JSON that amqp_message returns. */
struct delivery { struct delivery *next; struct json_object *info; unsigned char *data; size_t len; };
struct server { char *url, *ca, *cert, *key; struct amqp_connection_info at; int heartbeat, timeout_ms; };
struct amqp {
    /* "lock" guards everything below it. Never wait for it while holding the runtime gate. */
    pthread_mutex_t lock;
    pthread_cond_t changed;
    amqp_connection_state_t link;      /* NULL while disconnected */
    struct delivery *first, **last;
    int refs, connecting, closed, generation;
    char reason[256];
    struct server server;              /* set once */
    struct delivery *current;          /* guarded by the gate: what the receiving task reads */
};

static __thread char open_reason[256];
static struct timeval to_timeval(int ms) { return (struct timeval){ ms / 1000, (ms % 1000) * 1000 }; }
static amqp_bytes_t bytes(const char *s) { return amqp_cstring_bytes(s ? s : ""); }
static char *copy(const char *s) { return ow_rt_must(strdup(s ? s : "")); }

static void delivery_free(struct delivery *d) {
    if (!d) return;
    json_object_put(d->info); free(d->data); free(d);
}
static void inbox_clear(struct amqp *c) {
    for (struct delivery *d = c->first, *n; d; d = n) { n = d->next; delivery_free(d); }
    c->first = NULL; c->last = &c->first;
}
static void server_free(struct server *s) { free(s->url); free(s->ca); free(s->cert); free(s->key); }

/* ---- locking: leave the gate, then take the connection ---- */
static void hold(struct amqp *c) { c->refs++; } /* caller has c->lock */
static void drop(struct amqp *c) {              /* caller has c->lock, which is released */
    int last = !--c->refs;
    pthread_mutex_unlock(&c->lock);
    if (!last) return;
    inbox_clear(c); delivery_free(c->current); server_free(&c->server);
    pthread_mutex_destroy(&c->lock); pthread_cond_destroy(&c->changed);
    free(c);
}
static void begin(struct amqp *c) { ow_rt_leave(); pthread_mutex_lock(&c->lock); hold(c); }
static void end(struct amqp *c) { drop(c); ow_rt_enter(); }

static void disconnect(struct amqp *c, const char *why) {
    if (!c->link) return;
    snprintf(c->reason, sizeof(c->reason), "%s", why);
    amqp_destroy_connection(c->link);
    c->link = NULL;
    pthread_cond_broadcast(&c->changed);
}

/* ---- errors ---- */
static void close_text(int code, amqp_bytes_t text, char *out, size_t size) {
    snprintf(out, size, "%d %.*s", code, (int)(text.len > 200 ? 200 : text.len), (const char *)text.bytes);
}
/* 1 when the reply is a success; otherwise explains it. */
static int reply_ok(amqp_rpc_reply_t r, char *why, size_t size) {
    switch (r.reply_type) {
        case AMQP_RESPONSE_NORMAL: return 1;
        case AMQP_RESPONSE_LIBRARY_EXCEPTION: snprintf(why, size, "%s", amqp_error_string2(r.library_error)); return 0;
        case AMQP_RESPONSE_SERVER_EXCEPTION:
            if (r.reply.id == AMQP_CONNECTION_CLOSE_METHOD) {
                amqp_connection_close_t *m = r.reply.decoded;
                close_text(m->reply_code, m->reply_text, why, size);
            } else if (r.reply.id == AMQP_CHANNEL_CLOSE_METHOD) {
                amqp_channel_close_t *m = r.reply.decoded;
                close_text(m->reply_code, m->reply_text, why, size);
            } else snprintf(why, size, "the server refused the request");
            return 0;
        default: snprintf(why, size, "no reply from the server"); return 0;
    }
}
/* After a refused request the channel is gone, so the connection starts over. */
static int settled(struct amqp *c) {
    char why[256];
    if (reply_ok(amqp_get_rpc_reply(c->link), why, sizeof(why))) return 1;
    disconnect(c, why);
    return 0;
}

/* ---- incoming messages ---- */
static void put_bytes(struct json_object *o, const char *key, amqp_bytes_t v) {
    char *text = ow_rt_utf8(v.bytes ? v.bytes : "", v.len);
    json_object_object_add(o, key, json_object_new_string(text));
    free(text);
}
static struct json_object *field_json(const amqp_field_value_t *v) {
    switch (v->kind) {
        case AMQP_FIELD_KIND_BOOLEAN: return json_object_new_boolean(v->value.boolean);
        case AMQP_FIELD_KIND_I8: return json_object_new_int(v->value.i8);
        case AMQP_FIELD_KIND_U8: return json_object_new_int(v->value.u8);
        case AMQP_FIELD_KIND_I16: return json_object_new_int(v->value.i16);
        case AMQP_FIELD_KIND_U16: return json_object_new_int(v->value.u16);
        case AMQP_FIELD_KIND_I32: return json_object_new_int(v->value.i32);
        case AMQP_FIELD_KIND_U32: return json_object_new_int64(v->value.u32);
        case AMQP_FIELD_KIND_I64: return json_object_new_int64(v->value.i64);
        case AMQP_FIELD_KIND_U64: case AMQP_FIELD_KIND_TIMESTAMP: return json_object_new_int64((int64_t)v->value.u64);
        case AMQP_FIELD_KIND_F32: return json_object_new_double(v->value.f32);
        case AMQP_FIELD_KIND_F64: return json_object_new_double(v->value.f64);
        case AMQP_FIELD_KIND_UTF8: case AMQP_FIELD_KIND_BYTES: {
            char *text = ow_rt_utf8(v->value.bytes.bytes ? v->value.bytes.bytes : "", v->value.bytes.len);
            struct json_object *o = json_object_new_string(text);
            free(text);
            return o;
        }
        default: return NULL; /* nested tables and decimals */
    }
}
static struct json_object *info_json(const amqp_envelope_t *e) {
    const amqp_basic_properties_t *p = &e->message.properties;
    struct json_object *o = json_object_new_object();
    char tag[24];
    snprintf(tag, sizeof(tag), "%llu", (unsigned long long)e->delivery_tag);
    json_object_object_add(o, "tag", json_object_new_string(tag));
    json_object_object_add(o, "redelivered", json_object_new_boolean(e->redelivered));
    put_bytes(o, "exchange", e->exchange);
    put_bytes(o, "key", e->routing_key);
    struct { amqp_flags_t flag; const char *name; amqp_bytes_t value; } texts[] = {
        { AMQP_BASIC_CONTENT_TYPE_FLAG, "content_type", p->content_type },
        { AMQP_BASIC_CONTENT_ENCODING_FLAG, "content_encoding", p->content_encoding },
        { AMQP_BASIC_CORRELATION_ID_FLAG, "correlation_id", p->correlation_id },
        { AMQP_BASIC_REPLY_TO_FLAG, "reply_to", p->reply_to },
        { AMQP_BASIC_EXPIRATION_FLAG, "expiration", p->expiration },
        { AMQP_BASIC_MESSAGE_ID_FLAG, "message_id", p->message_id },
        { AMQP_BASIC_TYPE_FLAG, "type", p->type },
        { AMQP_BASIC_USER_ID_FLAG, "user_id", p->user_id },
        { AMQP_BASIC_APP_ID_FLAG, "app_id", p->app_id },
    };
    for (size_t i = 0; i < sizeof(texts) / sizeof(*texts); i++) if (p->_flags & texts[i].flag) put_bytes(o, texts[i].name, texts[i].value);
    if (p->_flags & AMQP_BASIC_DELIVERY_MODE_FLAG) json_object_object_add(o, "delivery_mode", json_object_new_int(p->delivery_mode));
    if (p->_flags & AMQP_BASIC_PRIORITY_FLAG) json_object_object_add(o, "priority", json_object_new_int(p->priority));
    if (p->_flags & AMQP_BASIC_TIMESTAMP_FLAG) json_object_object_add(o, "timestamp", json_object_new_int64((int64_t)p->timestamp));
    if (p->_flags & AMQP_BASIC_HEADERS_FLAG) {
        struct json_object *headers = json_object_new_object();
        for (int i = 0; i < p->headers.num_entries; i++) {
            char *name = ow_rt_utf8(p->headers.entries[i].key.bytes, p->headers.entries[i].key.len);
            json_object_object_add(headers, name, field_json(&p->headers.entries[i].value));
            free(name);
        }
        json_object_object_add(o, "headers", headers);
    }
    return o;
}
static void inbox_add(struct amqp *c, const amqp_envelope_t *e) {
    struct delivery *d = ow_rt_must(calloc(1, sizeof(*d)));
    d->info = info_json(e);
    d->len = e->message.body.len;
    d->data = ow_rt_must(malloc(d->len + 1));
    if (d->len) memcpy(d->data, e->message.body.bytes, d->len);
    *c->last = d; c->last = &d->next;
    pthread_cond_broadcast(&c->changed);
}
/* Something other than a message: the server closed the channel, returned a message, ... */
static void other_frame(struct amqp *c) {
    amqp_frame_t f;
    struct timeval now = { 0, 0 };
    char why[256];
    int rc = amqp_simple_wait_frame_noblock(c->link, &f, &now);
    if (rc == AMQP_STATUS_TIMEOUT) return;
    if (rc != AMQP_STATUS_OK) { disconnect(c, amqp_error_string2(rc)); return; }
    if (f.frame_type != AMQP_FRAME_METHOD) return;
    if (f.payload.method.id == AMQP_CONNECTION_CLOSE_METHOD) {
        amqp_connection_close_t *m = f.payload.method.decoded;
        amqp_connection_close_ok_t done = { 0 };
        close_text(m->reply_code, m->reply_text, why, sizeof(why));
        amqp_send_method(c->link, 0, AMQP_CONNECTION_CLOSE_OK_METHOD, &done);
        disconnect(c, why);
    } else if (f.payload.method.id == AMQP_CHANNEL_CLOSE_METHOD) {
        amqp_channel_close_t *m = f.payload.method.decoded;
        close_text(m->reply_code, m->reply_text, why, sizeof(why));
        disconnect(c, why);
    } else if (f.payload.method.id == AMQP_BASIC_CANCEL_METHOD) disconnect(c, "the server cancelled the consumer");
}
/* Reads all that has arrived. librabbitmq also sends and checks heartbeats in here. */
static void pump(struct amqp *c) {
    while (c->link) {
        amqp_envelope_t e;
        struct timeval now = { 0, 0 };
        amqp_maybe_release_buffers(c->link);
        amqp_rpc_reply_t r = amqp_consume_message(c->link, &e, &now, 0);
        if (r.reply_type == AMQP_RESPONSE_NORMAL) { inbox_add(c, &e); amqp_destroy_envelope(&e); continue; }
        if (r.reply_type == AMQP_RESPONSE_LIBRARY_EXCEPTION && r.library_error == AMQP_STATUS_TIMEOUT) return;
        if (r.reply_type == AMQP_RESPONSE_LIBRARY_EXCEPTION && r.library_error == AMQP_STATUS_UNEXPECTED_STATE) { other_frame(c); continue; }
        char why[256];
        reply_ok(r, why, sizeof(why));
        disconnect(c, why);
    }
}
/* One thread per handle keeps the connection alive while no task uses it. It waits on
 * its own duplicate of the socket, so nobody can close the descriptor under it. */
static void *service_main(void *arg) {
    struct amqp *c = arg;
    int fd = -1, seen = 0;
    pthread_mutex_lock(&c->lock);
    while (!c->closed) {
        pump(c);
        if (!c->link || seen != c->generation) {
            if (fd >= 0) close(fd);
            fd = c->link ? fcntl(amqp_get_sockfd(c->link), F_DUPFD_CLOEXEC, 0) : -1;
            seen = c->generation;
        }
        pthread_mutex_unlock(&c->lock);
        struct pollfd p = { fd, POLLIN, 0 };
        poll(&p, 1, TICK_MS);
        pthread_mutex_lock(&c->lock);
    }
    if (fd >= 0) close(fd);
    drop(c);
    return NULL;
}

/* ---- connecting ---- */
static int dial(const struct server *s, amqp_connection_state_t *out, char *why, size_t size) {
    struct timeval t = to_timeval(s->timeout_ms);
    amqp_connection_state_t link = ow_rt_must(amqp_new_connection());
    amqp_set_handshake_timeout(link, &t);
    amqp_set_rpc_timeout(link, &t);
    amqp_socket_t *socket = s->at.ssl ? amqp_ssl_socket_new(link) : amqp_tcp_socket_new(link);
    int rc = socket ? AMQP_STATUS_OK : AMQP_STATUS_NO_MEMORY;
    if (rc == AMQP_STATUS_OK && s->at.ssl) {
        amqp_ssl_socket_set_verify_peer(socket, 1);
        amqp_ssl_socket_set_verify_hostname(socket, 1);
        rc = amqp_ssl_socket_set_ssl_versions(socket, AMQP_TLSv1_2, AMQP_TLSvLATEST);
        if (rc == AMQP_STATUS_OK) rc = *s->ca ? amqp_ssl_socket_set_cacert(socket, s->ca) : amqp_ssl_socket_enable_default_verify_paths(socket);
        if (rc == AMQP_STATUS_OK && *s->cert) rc = amqp_ssl_socket_set_key(socket, s->cert, s->key);
    }
    if (rc == AMQP_STATUS_OK) rc = amqp_socket_open_noblock(socket, s->at.host, s->at.port, &t);
    if (rc != AMQP_STATUS_OK) {
        snprintf(why, size, "%s", amqp_error_string2(rc));
    } else if (reply_ok(amqp_login(link, s->at.vhost, 0, FRAME_MAX, s->heartbeat, AMQP_SASL_METHOD_PLAIN, s->at.user, s->at.password), why, size)) {
        amqp_channel_open(link, CHANNEL);
        if (reply_ok(amqp_get_rpc_reply(link), why, size)) { *out = link; return 1; }
    }
    amqp_destroy_connection(link);
    return 0;
}
/* Caller has c->lock; it is free while the network is slow. 0 when connected. */
static int connect_now(struct amqp *c) {
    while (c->connecting) pthread_cond_wait(&c->changed, &c->lock);
    if (c->link) return 0;
    if (c->closed) return -1;
    amqp_connection_state_t link = NULL;
    char why[256] = "";
    c->connecting = 1;
    pthread_mutex_unlock(&c->lock);
    int ok = dial(&c->server, &link, why, sizeof(why));
    pthread_mutex_lock(&c->lock);
    c->connecting = 0;
    if (ok && c->closed) { amqp_destroy_connection(link); ok = 0; }
    else if (ok) { inbox_clear(c); c->link = link; c->generation++; c->reason[0] = 0; }
    else snprintf(c->reason, sizeof(c->reason), "%s", why);
    pthread_cond_broadcast(&c->changed);
    return ok ? 0 : -1;
}

/* Options after "?", named as in RabbitMQ's URI specification. */
static int read_option(struct server *s, const char *name, const char *value) {
    char *end = NULL;
    long n = strtol(value, &end, 10);
    int number = *value && !*end && n >= 0 && n <= 600000;
    if (!strcmp(name, "heartbeat")) { s->heartbeat = (int)n; return number && n <= 65535; }
    if (!strcmp(name, "connection_timeout")) { if (n) s->timeout_ms = (int)n; return number; }
    char **file = !strcmp(name, "cacertfile") ? &s->ca : !strcmp(name, "certfile") ? &s->cert : !strcmp(name, "keyfile") ? &s->key : NULL;
    if (file) { free(*file); *file = copy(value); }
    return 1;
}
extern const char *ow_rt_url_decode(const char *value);
static int read_url(struct server *s, const char *url) {
    s->url = copy(url); s->ca = copy(""); s->cert = copy(""); s->key = copy("");
    char *query = strchr(s->url, '?');
    if (query) *query++ = 0;
    if (strchr(s->url, ' ') || amqp_parse_url(s->url, &s->at) != AMQP_STATUS_OK) return 0;
    if (!*s->at.vhost) s->at.vhost = "/"; /* "amqp://host/" means the default virtual host */
    char *rest = query;
    for (char *part; rest && (part = strsep(&rest, "&"));) {
        char *value = strchr(part, '=');
        if (value) *value++ = 0;
        if (!read_option(s, part, ow_rt_url_decode(value ? value : ""))) return 0;
    }
    return 1;
}

/* amqp://user:password@host:port/vhost or amqps://, whose certificate is always checked.
 * Heartbeats run every 10 s. NULL when it cannot connect: amqp_error(null) tells why. */
void *ow_rt_amqp_connect(const char *url, int timeout_ms) {
    struct amqp *c = ow_rt_must(calloc(1, sizeof(*c)));
    c->server.heartbeat = 10;
    c->server.timeout_ms = timeout_ms > 0 ? timeout_ms : 30000;
    c->last = &c->first; c->refs = 1;
    pthread_condattr_t monotonic;
    pthread_condattr_init(&monotonic);
    pthread_condattr_setclock(&monotonic, CLOCK_MONOTONIC);
    pthread_cond_init(&c->changed, &monotonic);
    pthread_condattr_destroy(&monotonic);
    pthread_mutex_init(&c->lock, NULL);
    int valid = read_url(&c->server, url);
    ow_rt_leave();
    pthread_mutex_lock(&c->lock);
    int ok = valid && !connect_now(c);
    snprintf(open_reason, sizeof(open_reason), "%s", valid ? c->reason : "invalid AMQP address");
    if (ok) {
        pthread_t id;
        hold(c);
        ok = !pthread_create(&id, NULL, service_main, c);
        if (ok) pthread_detach(id);
        else { c->refs--; disconnect(c, "cannot start a thread"); }
    }
    if (ok) pthread_mutex_unlock(&c->lock); else { drop(c); c = NULL; }
    ow_rt_enter();
    return c;
}
/* Connects again after the connection was lost; 0 at once when it is up. Exchanges that
 * are not durable, queues and consumers have to be declared again. */
int ow_rt_amqp_reconnect(void *h) {
    struct amqp *c = h;
    if (!c) return -1;
    begin(c);
    int rc = connect_now(c);
    end(c);
    return rc;
}
int ow_rt_amqp_connected(void *h) {
    struct amqp *c = h;
    if (!c) return 0;
    begin(c);
    int up = c->link != NULL;
    end(c);
    return up;
}
/* Why the connection was lost or refused. */
const char *ow_rt_amqp_error(void *h) {
    struct amqp *c = h;
    char why[256];
    if (!c) return ow_rt_textn(open_reason, strlen(open_reason));
    begin(c);
    memcpy(why, c->reason, sizeof(why));
    end(c);
    return ow_rt_textn(why, strlen(why));
}
static void goodbye(struct amqp *c) {
    c->closed = 1;
    if (c->link) {
        struct timeval t = to_timeval(2000);
        amqp_set_rpc_timeout(c->link, &t);
        amqp_channel_close(c->link, CHANNEL, AMQP_REPLY_SUCCESS);
        amqp_connection_close(c->link, AMQP_REPLY_SUCCESS);
        disconnect(c, "closed");
    }
    pthread_cond_broadcast(&c->changed);
}
/* Says goodbye to the server for good: a waiting task gets -1 and later calls fail, but
 * the handle stays valid until ow_rt_amqp_close. For handles that several tasks use. */
int ow_rt_amqp_shutdown(void *h) {
    struct amqp *c = h;
    if (!c) return 0;
    begin(c);
    goodbye(c);
    end(c);
    return 0;
}
/* The same, and frees the handle. */
int ow_rt_amqp_close(void *h) {
    struct amqp *c = h;
    if (!c) return 0;
    ow_rt_leave();
    pthread_mutex_lock(&c->lock);
    goodbye(c);
    drop(c);
    ow_rt_enter();
    return 0;
}

/* ---- topology ---- */
static int has(const char *flags, const char *flag) { return flags && strstr(flags, flag) != NULL; }
/* kind: direct, fanout, topic, headers. flags: any of "durable auto-delete internal passive". */
int ow_rt_amqp_exchange(void *h, const char *name, const char *kind, const char *flags) {
    struct amqp *c = h;
    if (!c) return -1;
    char *n = copy(name), *k = copy(kind), *f = copy(flags);
    begin(c);
    int ok = c->link != NULL;
    if (ok) {
        amqp_exchange_declare(c->link, CHANNEL, bytes(n), bytes(k), has(f, "passive"), has(f, "durable"), has(f, "auto-delete"), has(f, "internal"), amqp_empty_table);
        ok = settled(c);
    }
    end(c);
    free(n); free(k); free(f);
    return ok ? 0 : -1;
}
/* An empty name lets the server choose one. flags: any of "durable exclusive auto-delete
 * passive". Returns the queue's name, "" on failure. */
const char *ow_rt_amqp_queue(void *h, const char *name, const char *flags) {
    struct amqp *c = h;
    if (!c) return NULL;
    char *n = copy(name), *f = copy(flags), *made = NULL;
    begin(c);
    if (c->link) {
        amqp_queue_declare_ok_t *r = amqp_queue_declare(c->link, CHANNEL, bytes(n), has(f, "passive"), has(f, "durable"), has(f, "exclusive"), has(f, "auto-delete"), amqp_empty_table);
        if (settled(c) && r) made = ow_rt_must(strndup(r->queue.bytes, r->queue.len));
    }
    end(c);
    free(n); free(f);
    return ow_rt_text(made);
}
int ow_rt_amqp_bind(void *h, const char *queue, const char *exchange, const char *key) {
    struct amqp *c = h;
    if (!c) return -1;
    char *q = copy(queue), *x = copy(exchange), *k = copy(key);
    begin(c);
    int ok = c->link != NULL;
    if (ok) { amqp_queue_bind(c->link, CHANNEL, bytes(q), bytes(x), bytes(k), amqp_empty_table); ok = settled(c); }
    end(c);
    free(q); free(x); free(k);
    return ok ? 0 : -1;
}
/* auto_ack 1: the server forgets a message once sent. 0: call amqp_ack or amqp_reject for
 * each one. prefetch limits how many unanswered messages it sends ahead; 0 means no limit. */
int ow_rt_amqp_consume(void *h, const char *queue, int auto_ack, int prefetch) {
    struct amqp *c = h;
    if (!c || prefetch < 0 || prefetch > 65535) return -1;
    char *q = copy(queue);
    begin(c);
    int ok = c->link != NULL;
    if (ok && prefetch) { amqp_basic_qos(c->link, CHANNEL, 0, (uint16_t)prefetch, 0); ok = settled(c); }
    if (ok) { amqp_basic_consume(c->link, CHANNEL, bytes(q), amqp_empty_bytes, 0, auto_ack != 0, 0, amqp_empty_table); ok = settled(c); }
    end(c);
    free(q);
    return ok ? 0 : -1;
}

/* ---- receiving ---- */
/* 1 a message is ready for amqp_text, amqp_blob and amqp_message; 0 timeout; -1 the
 * connection is gone. Messages that arrived before that are handed out first. One
 * receiving task per connection. timeout_ms < 0 waits forever. */
int ow_rt_amqp_receive(void *h, double timeout_ms) {
    struct amqp *c = h;
    if (!c) return -1;
    double until = ow_rt_now_ms() + (timeout_ms < 0 ? 1e11 : timeout_ms);
    struct timespec t = { (time_t)(until / 1000), 0 };
    t.tv_nsec = (long)((until - (double)t.tv_sec * 1000) * 1e6);
    begin(c);
    while (!c->first && c->link && !c->closed && pthread_cond_timedwait(&c->changed, &c->lock, &t) != ETIMEDOUT) {}
    struct delivery *d = c->closed ? NULL : c->first;
    int rc = d ? 1 : c->link && !c->closed ? 0 : -1;
    if (d) {
        c->first = d->next;
        if (!c->first) c->last = &c->first;
    }
    /* The gate guards "current", and it may not be awaited with the lock held. */
    pthread_mutex_unlock(&c->lock);
    ow_rt_enter();
    if (d) { delivery_free(c->current); c->current = d; }
    ow_rt_leave();
    pthread_mutex_lock(&c->lock);
    end(c);
    return rc;
}
const char *ow_rt_amqp_text(void *h) {
    struct amqp *c = h;
    return c && c->current ? ow_rt_text(ow_rt_utf8((char *)c->current->data, c->current->len)) : NULL;
}
void *ow_rt_amqp_blob(void *h) {
    struct amqp *c = h;
    if (!c || !c->current) return NULL;
    struct ow_blob *b = ow_rt_blob(c->current->len);
    ow_rt_blob_add(b, c->current->data, c->current->len);
    return b;
}
/* {"tag", "exchange", "key", "redelivered", "content_type", ..., "headers": {...}} */
void *ow_rt_amqp_message(void *h) { struct amqp *c = h; return c && c->current ? ow_rt_borrow(c->current->info) : NULL; }
static int answer(struct amqp *c, const char *tag, int accept, int requeue) {
    char *end_of_number = NULL;
    uint64_t t = tag ? strtoull(tag, &end_of_number, 10) : 0;
    if (!c || !t || *end_of_number) return -1;
    begin(c);
    int rc = !c->link ? -1 : accept ? amqp_basic_ack(c->link, CHANNEL, t, 0) : amqp_basic_reject(c->link, CHANNEL, t, requeue != 0);
    if (c->link && rc != AMQP_STATUS_OK) disconnect(c, amqp_error_string2(rc));
    end(c);
    return rc ? -1 : 0;
}
/* tag: from amqp_message. A lost connection returns unanswered messages to the queue. */
int ow_rt_amqp_ack(void *h, const char *tag) { return answer(h, tag, 1, 0); }
int ow_rt_amqp_reject(void *h, const char *tag, int requeue) { return answer(h, tag, 0, requeue); }

/* ---- publishing ---- */
static amqp_bytes_t text_of(struct json_object *o) {
    return (amqp_bytes_t){ (size_t)json_object_get_string_len(o), (void *)json_object_get_string(o) };
}
static amqp_field_value_t field_of(struct json_object *o) {
    amqp_field_value_t v = { .kind = AMQP_FIELD_KIND_UTF8 };
    switch (json_object_get_type(o)) {
        case json_type_boolean: v.kind = AMQP_FIELD_KIND_BOOLEAN; v.value.boolean = json_object_get_boolean(o); break;
        case json_type_int: v.kind = AMQP_FIELD_KIND_I64; v.value.i64 = json_object_get_int64(o); break;
        case json_type_double: v.kind = AMQP_FIELD_KIND_F64; v.value.f64 = json_object_get_double(o); break;
        case json_type_string: v.value.bytes = text_of(o); break;
        default: v.value.bytes = bytes(json_object_to_json_string(o));
    }
    return v;
}
/* p borrows from o; free p->headers.entries afterwards. */
static void read_properties(struct json_object *o, amqp_basic_properties_t *p) {
    struct { const char *name; amqp_flags_t flag; amqp_bytes_t *at; } texts[] = {
        { "content_type", AMQP_BASIC_CONTENT_TYPE_FLAG, &p->content_type },
        { "content_encoding", AMQP_BASIC_CONTENT_ENCODING_FLAG, &p->content_encoding },
        { "correlation_id", AMQP_BASIC_CORRELATION_ID_FLAG, &p->correlation_id },
        { "reply_to", AMQP_BASIC_REPLY_TO_FLAG, &p->reply_to },
        { "expiration", AMQP_BASIC_EXPIRATION_FLAG, &p->expiration },
        { "message_id", AMQP_BASIC_MESSAGE_ID_FLAG, &p->message_id },
        { "type", AMQP_BASIC_TYPE_FLAG, &p->type },
        { "user_id", AMQP_BASIC_USER_ID_FLAG, &p->user_id },
        { "app_id", AMQP_BASIC_APP_ID_FLAG, &p->app_id },
    };
    struct json_object *v;
    if (!o || !json_object_is_type(o, json_type_object)) return;
    for (size_t i = 0; i < sizeof(texts) / sizeof(*texts); i++)
        if (json_object_object_get_ex(o, texts[i].name, &v) && v) { p->_flags |= texts[i].flag; *texts[i].at = text_of(v); }
    if (json_object_object_get_ex(o, "delivery_mode", &v)) { p->_flags |= AMQP_BASIC_DELIVERY_MODE_FLAG; p->delivery_mode = (uint8_t)json_object_get_int(v); }
    if (json_object_object_get_ex(o, "priority", &v)) { p->_flags |= AMQP_BASIC_PRIORITY_FLAG; p->priority = (uint8_t)json_object_get_int(v); }
    if (json_object_object_get_ex(o, "timestamp", &v)) { p->_flags |= AMQP_BASIC_TIMESTAMP_FLAG; p->timestamp = (uint64_t)json_object_get_int64(v); }
    if (!json_object_object_get_ex(o, "headers", &v) || !json_object_is_type(v, json_type_object)) return;
    p->_flags |= AMQP_BASIC_HEADERS_FLAG;
    p->headers.entries = ow_rt_must(calloc((size_t)json_object_object_length(v) + 1, sizeof(*p->headers.entries)));
    json_object_object_foreach(v, name, item) {
        amqp_table_entry_t *e = &p->headers.entries[p->headers.num_entries++];
        e->key = bytes(name);
        e->value = field_of(item);
    }
}
/* properties: JSON object with the names amqp_message uses, or null. delivery_mode 2 keeps
 * the message on disk. 0 means it was written to the connection, not that a queue took it. */
int ow_rt_amqp_publish(void *h, const char *exchange, const char *key, void *properties, void *blob) {
    struct amqp *c = h;
    struct ow_blob *b = blob;
    if (!c || !b) return -1;
    char *x = copy(exchange), *k = copy(key);
    struct json_object *mine = NULL; /* others may change the caller's object meanwhile */
    amqp_basic_properties_t p = { 0 };
    if (properties) json_object_deep_copy(properties, &mine, NULL);
    read_properties(mine, &p);
    begin(c);
    int ok = c->link != NULL;
    if (ok) {
        int rc = amqp_basic_publish(c->link, CHANNEL, bytes(x), bytes(k), 0, 0, &p, (amqp_bytes_t){ b->len, b->data });
        ok = rc == AMQP_STATUS_OK;
        if (!ok) disconnect(c, amqp_error_string2(rc));
    }
    end(c);
    free(x); free(k); free(p.headers.entries);
    json_object_put(mine);
    return ok ? 0 : -1;
}

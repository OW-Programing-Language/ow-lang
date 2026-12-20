/* OW native runtime, optional part: sends Opus audio to a Discord voice server.
 * Empty unless compiled with -DOW_VOICE; then it also needs libsodium and
 * OpenSSL 3.2 or newer. Each connection has a name, so any task can use it.
 * A sender thread paces the packets; it never touches OW values or the gate. */
#ifdef OW_VOICE
#include "ow_runtime_voice.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <poll.h>
#include <signal.h>
#include <sodium.h>
#include <stdio.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define FRAME_MS 20
#define FRAME_SAMPLES 960
#define KEEPALIVE_MS 5000
#define PACKET_MAX 4000 /* Opus packets are at most 1275 bytes a frame, 3 frames here */
#define QUEUE_MAX 15000 /* five minutes; callers stop far earlier */
#define TRAILING_SILENCE 5

static const unsigned char silence[3] = { 0xF8, 0xFF, 0xFE };

/* ---- crypto shared with the test peer ---- */
int ow_voice_mode(const char *name) {
    if (!name) return 0;
    if (!strcmp(name, "aead_aes256_gcm_rtpsize")) return VOICE_AES256_GCM;
    if (!strcmp(name, "aead_xchacha20_poly1305_rtpsize")) return VOICE_XCHACHA20;
    return 0;
}
static int gcm(int seal, const unsigned char *key, int bits, const unsigned char *nonce, const void *aad, size_t aad_len,
               const void *src, size_t n, unsigned char *out, unsigned char *tag, int tag_len) {
    EVP_CIPHER_CTX *c = ow_rt_must(EVP_CIPHER_CTX_new());
    int k = 0, ok = EVP_CipherInit_ex(c, bits == 256 ? EVP_aes_256_gcm() : EVP_aes_128_gcm(), NULL, key, nonce, seal);
    if (ok && aad_len) ok = EVP_CipherUpdate(c, NULL, &k, aad, (int)aad_len);
    if (ok && n) ok = EVP_CipherUpdate(c, out, &k, src, (int)n);
    if (ok && !seal) ok = EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_TAG, tag_len, tag);
    unsigned char rest[16];
    if (ok) ok = EVP_CipherFinal_ex(c, rest, &k) > 0;
    if (ok && seal) ok = EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, tag_len, tag);
    EVP_CIPHER_CTX_free(c);
    return ok > 0;
}
int ow_gcm_seal(const unsigned char *key, int bits, const unsigned char nonce[12], const void *aad, size_t aad_len,
                const void *src, size_t n, unsigned char *out, unsigned char *tag, int tag_len) {
    return gcm(1, key, bits, nonce, aad, aad_len, src, n, out, tag, tag_len);
}
int ow_gcm_open(const unsigned char *key, int bits, const unsigned char nonce[12], const void *aad, size_t aad_len,
                const void *src, size_t n, unsigned char *out, const unsigned char *tag, int tag_len) {
    unsigned char copy[16];
    if (tag_len > 16) return 0;
    memcpy(copy, tag, (size_t)tag_len);
    return gcm(0, key, bits, nonce, aad, aad_len, src, n, out, copy, tag_len);
}

/* ---- MLS (RFC 9420), cipher suite 2: P-256, AES-128-GCM, SHA-256 ---- */
const OSSL_HPKE_SUITE ow_mls_suite = { OSSL_HPKE_KEM_ID_P256, OSSL_HPKE_KDF_ID_HKDF_SHA256, OSSL_HPKE_AEAD_ID_AES_GCM_128 };

size_t ow_mls_length(unsigned char *out, size_t n) {
    if (n < 64) { out[0] = (unsigned char)n; return 1; }
    if (n < 16384) { out[0] = (unsigned char)(0x40 | n >> 8); out[1] = (unsigned char)n; return 2; }
    out[0] = (unsigned char)(0x80 | (n >> 24 & 0x3F)); out[1] = (unsigned char)(n >> 16);
    out[2] = (unsigned char)(n >> 8); out[3] = (unsigned char)n;
    return 4;
}
uint64_t ow_mls_number(struct ow_mls_reader *r, int width) {
    uint64_t v = 0;
    if (r->bad || r->end - r->at < width) { r->bad = 1; return 0; }
    while (width--) v = v << 8 | *r->at++;
    return v;
}
struct ow_mls_reader ow_mls_vector(struct ow_mls_reader *r) {
    struct ow_mls_reader none = { NULL, NULL, 1 };
    if (r->bad || r->at == r->end) { r->bad = 1; return none; }
    int width = 1 << (*r->at >> 6);
    uint64_t n = ow_mls_number(r, width) & (((uint64_t)1 << (8 * width - 2)) - 1);
    if (r->bad || n > (uint64_t)(r->end - r->at)) { r->bad = 1; return none; }
    struct ow_mls_reader v = { r->at, r->at + n, 0 };
    r->at += n;
    return v;
}
void ow_mls_vec(struct ow_blob *b, const void *src, size_t n) {
    unsigned char head[4];
    ow_rt_blob_add(b, head, ow_mls_length(head, n));
    if (n) ow_rt_blob_add(b, src, n);
}
int ow_mls_expand(const unsigned char *secret, size_t secret_len, const char *label,
                  const void *context, size_t context_len, unsigned char *out, size_t n) {
    char full[64];
    int label_len = snprintf(full, sizeof(full), "MLS 1.0 %s", label);
    if (n > 32 || label_len >= (int)sizeof(full)) return 0;
    unsigned char *info = ow_rt_must(malloc(context_len + sizeof(full) + 16)), digest[32];
    size_t at = 0;
    info[at++] = 0; info[at++] = (unsigned char)n;
    at += ow_mls_length(info + at, (size_t)label_len);
    memcpy(info + at, full, (size_t)label_len); at += (size_t)label_len;
    at += ow_mls_length(info + at, context_len);
    if (context_len) memcpy(info + at, context, context_len);
    at += context_len;
    info[at++] = 1; /* HKDF-Expand: one block is enough for 32 bytes */
    int ok = HMAC(EVP_sha256(), secret, (int)secret_len, info, at, digest, NULL) != NULL;
    if (ok) memcpy(out, digest, n);
    OPENSSL_cleanse(digest, sizeof(digest));
    free(info);
    return ok;
}
int ow_mls_extract(const unsigned char *salt, size_t salt_len, const unsigned char *ikm, size_t ikm_len, unsigned char out[32]) {
    return HMAC(EVP_sha256(), salt, (int)salt_len, ikm, ikm_len, out, NULL) != NULL;
}
static void big64(unsigned char *out, uint64_t v) { for (int i = 7; i >= 0; i--) { out[i] = (unsigned char)v; v >>= 8; } }

int ow_dave_base(const unsigned char exporter[32], uint64_t user, unsigned char base[16]) {
    unsigned char derived[32], context[8], hash[32];
    for (int i = 0; i < 8; i++) context[i] = (unsigned char)(user >> (8 * i));
    return ow_mls_expand(exporter, 32, "Discord Secure Frames v0", "", 0, derived, 32) &&
        SHA256(context, 8, hash) && ow_mls_expand(derived, 32, "exported", hash, 32, base, 16);
}
int ow_dave_key(const unsigned char base[16], uint32_t generation, unsigned char key[16]) {
    unsigned char secret[32], context[4];
    size_t n = 16;
    memcpy(secret, base, 16);
    for (uint32_t i = 0;; i++) {
        uint32_t be = htonl(i);
        memcpy(context, &be, 4);
        if (i == generation) break;
        if (!ow_mls_expand(secret, n, "secret", context, 4, secret, 32)) return 0;
        n = 32;
    }
    int ok = ow_mls_expand(secret, n, "key", context, 4, key, 16);
    OPENSSL_cleanse(secret, sizeof(secret));
    return ok;
}

/* ---- connections ---- */
struct frame { struct frame *next; size_t len; unsigned char data[]; };
struct voice {
    struct voice *next;
    char *name;
    int users; /* under the gate */
    pthread_mutex_t lock; /* everything below */
    pthread_cond_t wake;
    pthread_t thread;
    int threaded, stop, ready, paused, failures, fd;
    unsigned char ssrc[4];
    int mode;
    unsigned char key[32];
    uint16_t sequence;
    uint32_t timestamp, nonce; /* never restart while the name lives: a nonce must not repeat under one key */
    uint64_t keepalives;
    struct frame *first, **last;
    int queued, silence, sent;
    struct ow_blob pages, packet; /* Ogg bytes not decoded yet, and a packet that continues */
    /* end-to-end encryption */
    int dave, dave_generation;
    uint32_t dave_nonce;
    unsigned char dave_base[16], dave_key[16];
    EVP_PKEY *init_key;
    unsigned char reference[32];
};
static struct voice *voices;

static struct voice *find(const char *name) {
    struct voice *v = voices;
    while (v && name && strcmp(v->name, name)) v = v->next;
    return name ? v : NULL;
}
static void drop_frames(struct voice *v) {
    for (struct frame *f = v->first, *n; f; f = n) { n = f->next; free(f); }
    v->first = NULL; v->last = &v->first; v->queued = 0;
    v->pages.len = v->packet.len = 0;
}
static void voice_drop(struct voice *v) {
    if (--v->users) return;
    drop_frames(v);
    if (v->fd >= 0) close(v->fd);
    EVP_PKEY_free(v->init_key);
    pthread_mutex_destroy(&v->lock); pthread_cond_destroy(&v->wake);
    free(v->pages.data); free(v->packet.data); free(v->name);
    OPENSSL_cleanse(v, sizeof(*v));
    free(v);
}
static struct voice *create(const char *name) {
    struct voice *v = ow_rt_must(calloc(1, sizeof(*v)));
    pthread_condattr_t a;
    pthread_condattr_init(&a); pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_mutex_init(&v->lock, NULL); pthread_cond_init(&v->wake, &a);
    pthread_condattr_destroy(&a);
    v->name = ow_rt_must(strdup(name)); v->users = 1; v->fd = -1; v->last = &v->first;
    v->next = voices; voices = v;
    return v;
}

/* ---- sending ---- */
static struct timespec at_ms(double ms) {
    struct timespec t = { (time_t)(ms / 1000), 0 };
    t.tv_nsec = (long)((ms - (double)t.tv_sec * 1000) * 1e6);
    return t;
}
static void little32(unsigned char *out, uint32_t v) { for (int i = 0; i < 4; i++) out[i] = (unsigned char)(v >> (8 * i)); }

/* DAVE frame: ciphertext, 8 byte tag, nonce as ULEB128, size of this trailer, magic. */
static size_t dave_seal(struct voice *v, const unsigned char *src, size_t n, unsigned char *out) {
    unsigned char nonce[12] = {0};
    uint32_t count = ++v->dave_nonce;
    if ((int)(count >> 24) != v->dave_generation) {
        v->dave_generation = (int)(count >> 24);
        if (!ow_dave_key(v->dave_base, count >> 24, v->dave_key)) return 0;
    }
    little32(nonce + 8, count);
    if (!ow_gcm_seal(v->dave_key, 128, nonce, NULL, 0, src, n, out, out + n, 8)) return 0;
    size_t at = n + 8;
    do { out[at++] = (unsigned char)((count & 127) | (count > 127 ? 128 : 0)); count >>= 7; } while (count);
    out[at] = (unsigned char)(at - n + 3); at++;
    out[at++] = 0xFA; out[at++] = 0xFA;
    return at;
}
static int send_audio(struct voice *v, const unsigned char *opus, size_t n, int encrypt) {
    unsigned char sealed[PACKET_MAX + 32], out[PACKET_MAX + 80], nonce[24] = {0};
    if (encrypt && v->dave) {
        if (!(n = dave_seal(v, opus, n, sealed))) return -1; /* never fall back to plain audio */
        opus = sealed;
    }
    out[0] = 0x80; out[1] = 0x78;
    out[2] = (unsigned char)(v->sequence >> 8); out[3] = (unsigned char)v->sequence;
    uint32_t t = htonl(v->timestamp);
    memcpy(out + 4, &t, 4); memcpy(out + 8, v->ssrc, 4);
    little32(nonce, v->nonce);
    int ok = 1;
    if (v->mode == VOICE_AES256_GCM) ok = ow_gcm_seal(v->key, 256, nonce, out, 12, opus, n, out + 12, out + 12 + n, 16);
    else crypto_aead_xchacha20poly1305_ietf_encrypt(out + 12, NULL, opus, n, out, 12, NULL, nonce, v->key);
    memcpy(out + 12 + n + 16, nonce, 4);
    v->nonce++; v->sequence++; v->timestamp += FRAME_SAMPLES;
    return ok && send(v->fd, out, n + 32, MSG_NOSIGNAL) > 0 ? 0 : -1;
}
static void keepalive(struct voice *v) {
    unsigned char b[8];
    for (int i = 0; i < 8; i++) b[i] = (unsigned char)(v->keepalives >> (8 * i));
    v->keepalives++;
    if (send(v->fd, b, 8, MSG_NOSIGNAL) < 0) { /* the next audio packet reports it */ }
}
/* One packet every 20 ms on an absolute schedule, so waiting errors do not add up. */
static void *sender(void *arg) {
    struct voice *v = arg;
    double next = 0, alive = 0;
    pthread_mutex_lock(&v->lock);
    while (!v->stop) {
        double now = ow_rt_now_ms();
        if (v->ready && now >= alive) { keepalive(v); alive = now + KEEPALIVE_MS; }
        int audio = v->first && !v->paused;
        if (!v->ready || (!audio && !v->silence)) {
            struct timespec until = at_ms(v->ready ? alive : now + KEEPALIVE_MS);
            pthread_cond_timedwait(&v->wake, &v->lock, &until);
            now = ow_rt_now_ms();
            if (next < now) next = now;
            continue;
        }
        if (next < now - 3 * FRAME_MS) next = now; /* after a stall, do not send a burst */
        if (next > now) {
            struct timespec until = at_ms(next);
            pthread_mutex_unlock(&v->lock);
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL) == EINTR) {}
            pthread_mutex_lock(&v->lock);
            continue;
        }
        int rc;
        if (audio) {
            struct frame *f = v->first;
            v->first = f->next;
            if (!v->first) v->last = &v->first;
            v->queued--; v->sent++;
            v->silence = TRAILING_SILENCE;
            rc = send_audio(v, f->data, f->len, 1);
            free(f);
        } else {
            /* Tells listeners' decoders that the audio stopped. Receivers accept it unencrypted. */
            v->silence--;
            rc = send_audio(v, silence, sizeof(silence), 0);
        }
        v->failures = rc ? v->failures + 1 : 0;
        next += FRAME_MS;
    }
    pthread_mutex_unlock(&v->lock);
    return NULL;
}

/* ---- setting up ---- */
/* Connects the named voice connection to a server. Using a name again moves it: queued
 * audio stays and continues once the new server sent a key. ssrc is a 32-bit number as text. */
int ow_rt_voice_open(const char *name, const char *host, int port, const char *ssrc) {
    if (!name || !host || !ssrc || port < 1 || port > 65535 || sodium_init() < 0) return -1;
    struct addrinfo hints = { .ai_socktype = SOCK_DGRAM, .ai_family = AF_UNSPEC }, *list = NULL;
    char p[16], *server = ow_rt_must(strdup(host));
    uint32_t id = htonl((uint32_t)strtoul(ssrc, NULL, 10));
    struct voice *v = find(name);
    if (!v) v = create(name);
    v->users++;
    snprintf(p, sizeof(p), "%d", port);
    ow_rt_leave();
    int fd = -1;
    if (!getaddrinfo(server, p, &hints, &list))
        for (struct addrinfo *a = list; a && fd < 0; a = a->ai_next) {
            fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
            if (fd >= 0 && connect(fd, a->ai_addr, a->ai_addrlen)) { close(fd); fd = -1; }
        }
    if (list) freeaddrinfo(list);
    free(server);
    pthread_mutex_lock(&v->lock);
    if (v->fd >= 0) close(v->fd);
    v->fd = fd; v->ready = 0; v->failures = 0;
    memcpy(v->ssrc, &id, 4);
    pthread_mutex_unlock(&v->lock);
    ow_rt_enter();
    voice_drop(v);
    return fd < 0 ? -1 : 0;
}
/* Asks the server for this machine's public address: "ip port", NULL when it does not answer. */
const char *ow_rt_voice_discover(const char *name, double timeout_ms) {
    struct voice *v = find(name);
    if (!v) return NULL;
    unsigned char ask[74] = { 0, 1, 0, 70 }, got[128];
    pthread_mutex_lock(&v->lock);
    int fd = v->fd < 0 ? -1 : fcntl(v->fd, F_DUPFD_CLOEXEC, 0);
    memcpy(ask + 4, v->ssrc, 4);
    pthread_mutex_unlock(&v->lock);
    double until = ow_rt_now_ms() + timeout_ms;
    ssize_t n = 0;
    ow_rt_leave();
    while (fd >= 0 && ow_rt_now_ms() < until) {
        struct pollfd f = { fd, POLLIN, 0 };
        if (send(fd, ask, sizeof(ask), MSG_NOSIGNAL) < 0 && errno != ECONNREFUSED) break;
        if (poll(&f, 1, 1000) <= 0) continue; /* a lost datagram: ask again */
        n = recv(fd, got, sizeof(got), MSG_DONTWAIT);
        if (n >= 74 && got[0] == 0 && got[1] == 2) break;
        n = 0;
    }
    if (fd >= 0) close(fd);
    ow_rt_enter();
    if (n < 74) return NULL;
    char text[96];
    got[71] = 0; /* 64 bytes of text */
    int len = snprintf(text, sizeof(text), "%s %d", (char *)got + 8, got[72] << 8 | got[73]);
    return ow_rt_textn(text, (size_t)len);
}
/* The server's session key: audio starts to flow. -1 for an unknown mode or a wrong key. */
int ow_rt_voice_key(const char *name, const char *mode, void *blob) {
    struct voice *v = find(name);
    struct ow_blob *b = blob;
    int kind = ow_voice_mode(mode);
    if (!v || !kind || !b || b->len != 32) return -1;
    pthread_mutex_lock(&v->lock);
    memcpy(v->key, b->data, 32);
    v->mode = kind; v->ready = 1;
    pthread_cond_signal(&v->wake);
    pthread_mutex_unlock(&v->lock);
    if (v->threaded) return 0;
    sigset_t all, old;
    sigfillset(&all); pthread_sigmask(SIG_SETMASK, &all, &old);
    v->threaded = !pthread_create(&v->thread, NULL, sender, v);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    return v->threaded ? 0 : -1;
}
int ow_rt_voice_close(const char *name) {
    struct voice *v = find(name), **at = &voices;
    if (!v) return -1;
    while (*at != v) at = &(*at)->next;
    *at = v->next;
    pthread_mutex_lock(&v->lock);
    v->stop = 1;
    pthread_cond_signal(&v->wake);
    pthread_mutex_unlock(&v->lock);
    ow_rt_leave();
    if (v->threaded) pthread_join(v->thread, NULL);
    ow_rt_enter();
    voice_drop(v);
    return 0;
}

/* ---- audio ---- */
static int enqueue(struct voice *v, const void *src, size_t n) {
    if (!n || n > PACKET_MAX || v->queued >= QUEUE_MAX) return -1;
    struct frame *f = ow_rt_must(malloc(sizeof(*f) + n));
    f->next = NULL; f->len = n;
    memcpy(f->data, src, n);
    *v->last = f; v->last = &f->next; v->queued++;
    pthread_cond_signal(&v->wake);
    return 0;
}
/* One Opus packet of 20 ms. */
int ow_rt_voice_send(const char *name, void *blob) {
    struct voice *v = find(name);
    struct ow_blob *b = blob;
    if (!v || !b) return -1;
    pthread_mutex_lock(&v->lock);
    int rc = enqueue(v, b->data, b->len);
    pthread_mutex_unlock(&v->lock);
    return rc;
}
static uint32_t ogg_sum(const unsigned char *p, size_t n) {
    uint32_t crc = 0;
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint32_t)(i >= 22 && i < 26 ? 0 : p[i]) << 24; /* the sum itself counts as zero */
        for (int k = 0; k < 8; k++) crc = crc & 0x80000000u ? crc << 1 ^ 0x04c11db7u : crc << 1;
    }
    return crc;
}
static void take_packet(struct voice *v) {
    struct ow_blob *p = &v->packet;
    int header = p->len >= 8 && (!memcmp(p->data, "OpusHead", 8) || !memcmp(p->data, "OpusTags", 8));
    if (!header) enqueue(v, p->data, p->len);
    p->len = 0;
}
/* Decodes one page. Bytes used, 0 when incomplete, -1 when damaged. */
static int take_page(struct voice *v, const unsigned char *p, size_t n) {
    if (n < 27) return 0;
    if (memcmp(p, "OggS", 4)) {
        const unsigned char *hit = memmem(p, n, "OggS", 4);
        return (int)(hit ? (size_t)(hit - p) : n - 3);
    }
    size_t segments = p[26], size = 27 + segments;
    if (!segments) return -1;
    if (n < size) return 0;
    for (size_t i = 0; i < segments; i++) size += p[27 + i];
    if (n < size) return 0;
    if (ogg_sum(p, size) != ((uint32_t)p[22] | (uint32_t)p[23] << 8 | (uint32_t)p[24] << 16 | (uint32_t)p[25] << 24)) return -1;
    const unsigned char *body = p + 27 + segments;
    for (size_t i = 0; i < segments; i++) {
        ow_rt_blob_add(&v->packet, body, p[27 + i]);
        body += p[27 + i];
        if (p[27 + i] < 255) take_packet(v);
    }
    return (int)size;
}
/* Bytes of an Ogg Opus stream, in pieces of any size. Returns the packets now waiting, -1 for a damaged stream. */
int ow_rt_voice_feed(const char *name, void *blob) {
    struct voice *v = find(name);
    struct ow_blob *b = blob;
    if (!v || !b) return -1;
    pthread_mutex_lock(&v->lock);
    ow_rt_blob_add(&v->pages, b->data, b->len);
    size_t at = 0;
    int used;
    while ((used = take_page(v, v->pages.data + at, v->pages.len - at)) > 0) at += (size_t)used;
    if (at) memmove(v->pages.data, v->pages.data + at, v->pages.len - at);
    v->pages.len -= at;
    int rc = used < 0 ? -1 : v->queued;
    pthread_mutex_unlock(&v->lock);
    return rc;
}
static int count(const char *name, int what) {
    struct voice *v = find(name);
    if (!v) return -1;
    pthread_mutex_lock(&v->lock);
    int n = what == 0 ? v->queued : what == 1 ? v->sent : what == 2 ? v->queued + v->silence : v->failures;
    pthread_mutex_unlock(&v->lock);
    return n;
}
int ow_rt_voice_queued(const char *name) { return count(name, 0); } /* packets waiting; -1 without a connection */
int ow_rt_voice_sent(const char *name) { return count(name, 1); }   /* packets sent, silence not counted */
int ow_rt_voice_idle(const char *name) { return count(name, 2) <= 0; } /* 1 once everything, with its closing silence, is out */
int ow_rt_voice_failures(const char *name) { return count(name, 3); } /* sends that failed in a row */
/* Drops what is waiting, for a skip or a stop. */
int ow_rt_voice_clear(const char *name) {
    struct voice *v = find(name);
    if (!v) return -1;
    pthread_mutex_lock(&v->lock);
    drop_frames(v);
    pthread_mutex_unlock(&v->lock);
    return 0;
}
int ow_rt_voice_pause(const char *name, int on) {
    struct voice *v = find(name);
    if (!v) return -1;
    pthread_mutex_lock(&v->lock);
    v->paused = on != 0;
    pthread_cond_signal(&v->wake);
    pthread_mutex_unlock(&v->lock);
    return 0;
}

/* ---- DAVE: joining a call's MLS group through a Welcome message ---- */
static int sign(EVP_PKEY *key, const char *label, const struct ow_blob *content, struct ow_blob *out) {
    char full[64];
    unsigned char sig[128];
    size_t n = sizeof(sig);
    struct ow_blob *b = ow_rt_blob(content->len + 80);
    ow_mls_vec(b, full, (size_t)snprintf(full, sizeof(full), "MLS 1.0 %s", label));
    ow_mls_vec(b, content->data, content->len);
    EVP_MD_CTX *c = ow_rt_must(EVP_MD_CTX_new());
    int ok = EVP_DigestSignInit(c, NULL, EVP_sha256(), NULL, key) > 0 && EVP_DigestSign(c, sig, &n, b->data, b->len) > 0;
    EVP_MD_CTX_free(c);
    if (ok) ow_mls_vec(out, sig, n);
    return ok;
}
static void put16(struct ow_blob *b, unsigned v) { unsigned char x[2] = { (unsigned char)(v >> 8), (unsigned char)v }; ow_rt_blob_add(b, x, 2); }

/* A fresh key package for a user id. The private key stays here until the next package. */
void *ow_rt_voice_dave_package(const char *name, const char *user) {
    struct voice *v = find(name);
    if (!v || !user) return NULL;
    unsigned char init[80], enc[80], verify[80], id[8], never[8], zero[8] = {0};
    static const unsigned char version[2] = { 0, 1 }, suite[2] = { 0, 2 }, credential[2] = { 0, 1 };
    size_t init_len = sizeof(init), enc_len = sizeof(enc), verify_len = 0;
    EVP_PKEY *init_key = NULL, *enc_key = NULL, *sig_key = EVP_EC_gen("P-256");
    struct ow_blob *leaf = ow_rt_blob(512), *package = ow_rt_blob(1024), *result = NULL;
    big64(id, strtoull(user, NULL, 10));
    memset(never, 255, 8);
    if (!sig_key || OSSL_HPKE_keygen(ow_mls_suite, init, &init_len, &init_key, NULL, 0, NULL, NULL) != 1 ||
        OSSL_HPKE_keygen(ow_mls_suite, enc, &enc_len, &enc_key, NULL, 0, NULL, NULL) != 1 ||
        !EVP_PKEY_get_octet_string_param(sig_key, OSSL_PKEY_PARAM_PUB_KEY, verify, sizeof(verify), &verify_len)) goto done;
    ow_mls_vec(leaf, enc, enc_len);
    ow_mls_vec(leaf, verify, verify_len);
    put16(leaf, 1); ow_mls_vec(leaf, id, 8); /* basic credential */
    ow_mls_vec(leaf, version, 2); ow_mls_vec(leaf, suite, 2);
    ow_mls_vec(leaf, NULL, 0); ow_mls_vec(leaf, NULL, 0); /* extensions, proposals */
    ow_mls_vec(leaf, credential, 2);
    ow_rt_blob_add(leaf, "\1", 1); /* source: key package, with its lifetime */
    ow_rt_blob_add(leaf, zero, 8); ow_rt_blob_add(leaf, never, 8);
    ow_mls_vec(leaf, NULL, 0);
    put16(package, 1); put16(package, 2);
    ow_mls_vec(package, init, init_len);
    struct ow_blob *signature = ow_rt_blob(100);
    if (!sign(sig_key, "LeafNodeTBS", leaf, signature)) goto done;
    ow_rt_blob_add(package, leaf->data, leaf->len);
    ow_rt_blob_add(package, signature->data, signature->len);
    ow_mls_vec(package, NULL, 0);
    signature->len = 0;
    if (!sign(sig_key, "KeyPackageTBS", package, signature)) goto done;
    ow_rt_blob_add(package, signature->data, signature->len);
    struct ow_blob *ref = ow_rt_blob(package->len + 64);
    ow_mls_vec(ref, "MLS 1.0 KeyPackage Reference", 28);
    ow_mls_vec(ref, package->data, package->len);
    SHA256(ref->data, ref->len, v->reference);
    EVP_PKEY_free(v->init_key);
    v->init_key = init_key; init_key = NULL;
    result = package;
done:
    EVP_PKEY_free(init_key); EVP_PKEY_free(enc_key); EVP_PKEY_free(sig_key);
    return result;
}
static size_t left(const struct ow_mls_reader *r) { return r->bad ? 0 : (size_t)(r->end - r->at); }

/* The joiner secret that was encrypted to our key package. NULL or what went wrong. */
static const char *joiner_secret(struct voice *v, struct ow_mls_reader secrets, struct ow_mls_reader info, unsigned char joiner[32]) {
    while (left(&secrets)) {
        struct ow_mls_reader member = ow_mls_vector(&secrets), kem = ow_mls_vector(&secrets), text = ow_mls_vector(&secrets);
        if (secrets.bad) break;
        if (left(&member) != 32 || memcmp(member.at, v->reference, 32)) continue;
        struct ow_blob *context = ow_rt_blob(left(&info) + 32), *plain = ow_rt_blob(left(&text) + 16);
        ow_mls_vec(context, "MLS 1.0 Welcome", 15);
        ow_mls_vec(context, info.at, left(&info));
        size_t n = left(&text) + 16;
        OSSL_HPKE_CTX *c = OSSL_HPKE_CTX_new(OSSL_HPKE_MODE_BASE, ow_mls_suite, OSSL_HPKE_ROLE_RECEIVER, NULL, NULL);
        int ok = c && OSSL_HPKE_decap(c, kem.at, left(&kem), v->init_key, context->data, context->len) == 1 &&
            OSSL_HPKE_open(c, plain->data, &n, NULL, 0, text.at, left(&text)) == 1;
        OSSL_HPKE_CTX_free(c);
        if (!ok) return "HPKE decrypting group secrets failed";
        struct ow_mls_reader r = { plain->data, plain->data + n, 0 }, secret = ow_mls_vector(&r);
        if (left(&secret) != 32) return "reading joiner secret failed";
        memcpy(joiner, secret.at, 32);
        OPENSSL_cleanse(plain->data, n);
        return NULL;
    }
    return "no matching EncryptedGroupSecrets for our KeyPackageRef";
}
static const char *join_group(struct voice *v, struct ow_blob *b, uint64_t user, unsigned char base[16]) {
    struct ow_mls_reader r = { b->data, b->data + b->len, 0 };
    if (ow_mls_number(&r, 2) != 2) return "unexpected cipher suite";
    struct ow_mls_reader secrets = ow_mls_vector(&r), info = ow_mls_vector(&r);
    if (r.bad || left(&info) < 16) return "welcome message is cut off";
    unsigned char joiner[32], member[32], welcome[32], key[16], nonce[12], epoch[32], exporter[32], zero[32] = {0};
    const char *problem = joiner_secret(v, secrets, info, joiner);
    if (problem) return problem;
    if (!ow_mls_extract(joiner, 32, zero, 32, member) || !ow_mls_expand(member, 32, "welcome", "", 0, welcome, 32) ||
        !ow_mls_expand(welcome, 32, "key", "", 0, key, 16) || !ow_mls_expand(welcome, 32, "nonce", "", 0, nonce, 12)) return "deriving welcome key failed";
    size_t n = left(&info) - 16;
    struct ow_blob *group = ow_rt_blob(n);
    if (!ow_gcm_open(key, 128, nonce, NULL, 0, info.at, n, group->data, info.at + n, 16)) return "decrypting GroupInfo failed";
    /* GroupContext: version, suite, group id, epoch, tree hash, transcript hash, extensions */
    struct ow_mls_reader g = { group->data, group->data + n, 0 };
    ow_mls_number(&g, 4); ow_mls_vector(&g); ow_mls_number(&g, 8);
    ow_mls_vector(&g); ow_mls_vector(&g); ow_mls_vector(&g);
    if (g.bad) return "parsing GroupContext failed";
    if (!ow_mls_expand(member, 32, "epoch", group->data, (size_t)(g.at - group->data), epoch, 32) ||
        !ow_mls_expand(epoch, 32, "exporter", "", 0, exporter, 32) || !ow_dave_base(exporter, user, base)) return "deriving sender key failed";
    OPENSSL_cleanse(joiner, 32); OPENSSL_cleanse(member, 32); OPENSSL_cleanse(epoch, 32); OPENSSL_cleanse(exporter, 32);
    return NULL;
}
/* Joins with a Welcome for the last key package; audio is encrypted from now on. "" or what went wrong. */
const char *ow_rt_voice_dave_welcome(const char *name, const char *user, void *blob) {
    struct voice *v = find(name);
    unsigned char base[16], key[16];
    if (!v || !user || !blob || !v->init_key) return ow_rt_textn("no key package generated", 24);
    const char *problem = join_group(v, blob, strtoull(user, NULL, 10), base);
    if (!problem && !ow_dave_key(base, 0, key)) problem = "deriving ratchet key failed";
    if (problem) return ow_rt_textn(problem, strlen(problem));
    pthread_mutex_lock(&v->lock);
    if (memcmp(base, v->dave_base, 16)) { /* the same group again keeps counting: nonces must not repeat */
        memcpy(v->dave_base, base, 16); memcpy(v->dave_key, key, 16);
        v->dave_generation = 0; v->dave_nonce = 0;
    }
    v->dave = 1;
    pthread_mutex_unlock(&v->lock);
    return ow_rt_textn("", 0);
}
/* Back to transport encryption only. */
int ow_rt_voice_dave_off(const char *name) {
    struct voice *v = find(name);
    if (!v) return -1;
    pthread_mutex_lock(&v->lock);
    v->dave = 0;
    pthread_mutex_unlock(&v->lock);
    return 0;
}
int ow_rt_voice_dave_active(const char *name) {
    struct voice *v = find(name);
    if (!v) return 0;
    pthread_mutex_lock(&v->lock);
    int on = v->dave;
    pthread_mutex_unlock(&v->lock);
    return on;
}
#else
typedef int ow_runtime_voice_disabled;
#endif

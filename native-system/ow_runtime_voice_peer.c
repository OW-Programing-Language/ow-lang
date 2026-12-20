/* OW native runtime, for tests only: the receiving side of a Discord voice server.
 * Empty unless compiled with -DOW_VOICE_PEER (together with -DOW_VOICE). It answers
 * IP discovery, records and decrypts every packet with its arrival time, and plays
 * the member of a DAVE group who invites the client. */
#ifdef OW_VOICE_PEER
#include "ow_runtime_voice.h"
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <openssl/core_names.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <sodium.h>
#include <sys/socket.h>
#include <unistd.h>

struct heard { double at; uint16_t sequence; uint32_t timestamp, nonce, dave_nonce; int key, header_ok, opened, encrypted, dave_ok; size_t len; unsigned char *opus; };
struct peer {
    int fd, port;
    pthread_mutex_t lock;
    struct heard *list;
    size_t count, cap;
    int mode, keys, keepalives, discoveries, dave;
    unsigned char ssrc[4], key[32], dave_base[16];
};

static void open_dave(struct peer *p, struct heard *h) {
    size_t n = h->len;
    if (n < 14 || h->opus[n - 1] != 0xFA || h->opus[n - 2] != 0xFA) return;
    size_t trailer = h->opus[n - 3];
    if (trailer < 12 || trailer > n) return;
    size_t body = n - trailer, at = body + 8;
    unsigned char nonce[12] = {0}, key[16], *plain = ow_rt_must(malloc(body + 1));
    uint32_t count = 0;
    for (int shift = 0; at < n - 3 && shift < 35; shift += 7) {
        count |= (uint32_t)(h->opus[at] & 127) << shift;
        if (!(h->opus[at++] & 128)) break;
    }
    for (int i = 0; i < 4; i++) nonce[8 + i] = (unsigned char)(count >> (8 * i));
    h->encrypted = 1; h->dave_nonce = count;
    h->dave_ok = p->dave && at == n - 3 && ow_dave_key(p->dave_base, count >> 24, key) &&
        ow_gcm_open(key, 128, nonce, NULL, 0, h->opus, body, plain, h->opus + body, 8);
    if (h->dave_ok) { free(h->opus); h->opus = plain; h->len = body; } else free(plain);
}
static void hear(struct peer *p, const unsigned char *d, size_t n, double now) {
    struct heard h = { .at = now, .key = p->keys };
    unsigned char nonce[24] = {0};
    if (n < 33) return;
    h.header_ok = d[0] == 0x80 && d[1] == 0x78 && !memcmp(d + 8, p->ssrc, 4);
    h.sequence = (uint16_t)(d[2] << 8 | d[3]);
    h.timestamp = (uint32_t)d[4] << 24 | (uint32_t)d[5] << 16 | (uint32_t)d[6] << 8 | d[7];
    memcpy(nonce, d + n - 4, 4);
    for (int i = 3; i >= 0; i--) h.nonce = h.nonce << 8 | nonce[i];
    h.len = n - 32;
    h.opus = ow_rt_must(malloc(h.len + 16));
    if (p->mode == VOICE_AES256_GCM) h.opened = ow_gcm_open(p->key, 256, nonce, d, 12, d + 12, h.len, h.opus, d + n - 20, 16);
    if (p->mode == VOICE_XCHACHA20) h.opened = !crypto_aead_xchacha20poly1305_ietf_decrypt(h.opus, NULL, NULL, d + 12, n - 16, d, 12, nonce, p->key);
    if (h.opened) open_dave(p, &h);
    if (p->count == p->cap) {
        p->cap = p->cap ? p->cap * 2 : 256;
        p->list = ow_rt_must(realloc(p->list, p->cap * sizeof(*p->list)));
    }
    p->list[p->count++] = h;
}
static void *listener(void *arg) {
    struct peer *p = arg;
    unsigned char d[8192];
    struct sockaddr_in from;
    for (;;) {
        socklen_t size = sizeof(from);
        ssize_t n = recvfrom(p->fd, d, sizeof(d), 0, (struct sockaddr *)&from, &size);
        if (n < 0) { if (errno == EINTR) continue; return NULL; }
        double now = ow_rt_now_ms();
        pthread_mutex_lock(&p->lock);
        if (n == 74 && d[1] == 1) {
            p->discoveries++;
            memcpy(p->ssrc, d + 4, 4);
            d[1] = 2;
            memset(d + 8, 0, 64);
            inet_ntop(AF_INET, &from.sin_addr, (char *)d + 8, 64);
            memcpy(d + 72, &from.sin_port, 2);
            if (sendto(p->fd, d, 74, 0, (struct sockaddr *)&from, size) < 0) p->discoveries--;
        } else if (n == 8) p->keepalives++;
        else hear(p, d, (size_t)n, now);
        pthread_mutex_unlock(&p->lock);
    }
}
/* Listens on 127.0.0.1 for the rest of the program. port 0 picks a free one. */
void *ow_rt_voice_peer_listen(int port) {
    struct peer *p = ow_rt_must(calloc(1, sizeof(*p)));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t n = sizeof(a);
    pthread_t id;
    p->fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    pthread_mutex_init(&p->lock, NULL);
    if (sodium_init() < 0 || p->fd < 0 || bind(p->fd, (struct sockaddr *)&a, n) || getsockname(p->fd, (struct sockaddr *)&a, &n) ||
        pthread_create(&id, NULL, listener, p)) { free(p); return NULL; }
    pthread_detach(id);
    p->port = ntohs(a.sin_port);
    return p;
}
int ow_rt_voice_peer_port(void *h) { return h ? ((struct peer *)h)->port : -1; }
int ow_rt_voice_peer_key(void *h, const char *mode, void *blob) {
    struct peer *p = h;
    struct ow_blob *b = blob;
    if (!p || !b || b->len != 32) return -1;
    pthread_mutex_lock(&p->lock);
    p->mode = ow_voice_mode(mode); p->keys++;
    memcpy(p->key, b->data, 32);
    pthread_mutex_unlock(&p->lock);
    return 0;
}
int ow_rt_voice_peer_clear(void *h) {
    struct peer *p = h;
    if (!p) return -1;
    pthread_mutex_lock(&p->lock);
    for (size_t i = 0; i < p->count; i++) free(p->list[i].opus);
    p->count = 0;
    pthread_mutex_unlock(&p->lock);
    return 0;
}

/* ---- reporting ---- */
static int same_silence(const struct heard *h) { return h->len == 3 && !memcmp(h->opus, "\xF8\xFF\xFE", 3); }
static void add(struct json_object *o, const char *key, double v) { json_object_object_add(o, key, json_object_new_int64((int64_t)v)); }

/* What arrived since the last clear:
 * frames, silence, digest (SHA-256 of all Opus frames, silence left out), encrypted, plain,
 * bad (wrong header, or not decryptable), gaps (sequence, timestamp or nonce not one step on),
 * reused (a transport or frame nonce seen twice under one key), keys, keepalives,
 * interval_us (mean between packets of one burst), jitter_us (99th percentile of the distance from
 * the 20 ms grid), early (packets less than 5 ms after the one before) */
static int by_value(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
void *ow_rt_voice_peer_report(void *h) {
    struct peer *p = h;
    struct json_object *o = ow_rt_json(json_object_new_object());
    if (!p) return o;
    pthread_mutex_lock(&p->lock);
    int frames = 0, quiet = 0, encrypted = 0, bad = 0, gaps = 0, reused = 0, early = 0, steps = 0;
    double total = 0, *off = ow_rt_must(calloc(p->count + 1, sizeof(*off)));
    unsigned char sum[32];
    char hex[65];
    EVP_MD_CTX *digest = ow_rt_must(EVP_MD_CTX_new());
    EVP_DigestInit_ex(digest, EVP_sha256(), NULL);
    for (size_t i = 0; i < p->count; i++) {
        struct heard *a = &p->list[i], *last = i ? a - 1 : NULL;
        if (!a->header_ok || !a->opened || (a->encrypted && !a->dave_ok)) bad++;
        if (same_silence(a)) quiet++;
        else { frames++; encrypted += a->encrypted; EVP_DigestUpdate(digest, a->opus, a->len); }
        for (size_t k = 0; k < i; k++)
            if ((p->list[k].key == a->key && p->list[k].nonce == a->nonce) || (a->encrypted && p->list[k].encrypted && p->list[k].dave_nonce == a->dave_nonce)) { reused++; break; }
        if (!last || last->key != a->key) continue;
        if (a->sequence != (uint16_t)(last->sequence + 1) || a->timestamp != last->timestamp + 960 || a->nonce != last->nonce + 1) gaps++;
        double step = a->at - last->at;
        if (step < 5) early++;
        if (step < 60) { total += step; off[steps++] = fabs(step - 20); }
    }
    EVP_DigestFinal_ex(digest, sum, NULL);
    EVP_MD_CTX_free(digest);
    sodium_bin2hex(hex, sizeof(hex), sum, 32);
    qsort(off, (size_t)steps, sizeof(*off), by_value);
    add(o, "frames", frames); add(o, "silence", quiet); add(o, "encrypted", encrypted); add(o, "plain", frames - encrypted);
    add(o, "bad", bad); add(o, "gaps", gaps); add(o, "reused", reused); add(o, "early", early);
    add(o, "keys", p->keys); add(o, "keepalives", p->keepalives); add(o, "discoveries", p->discoveries);
    add(o, "interval_us", steps ? 1000 * total / steps : 0);
    add(o, "jitter_us", steps ? 1000 * off[(size_t)steps * 99 / 100] : 0);
    json_object_object_add(o, "digest", json_object_new_string(hex));
    pthread_mutex_unlock(&p->lock);
    free(off);
    return o;
}

/* ---- the inviting member of a DAVE group ---- */
static int verify(struct ow_mls_reader key, const char *label, const unsigned char *content, size_t n, struct ow_mls_reader sig) {
    char full[64];
    struct ow_blob *b = ow_rt_blob(n + 80);
    ow_mls_vec(b, full, (size_t)snprintf(full, sizeof(full), "MLS 1.0 %s", label));
    ow_mls_vec(b, content, n);
    EVP_PKEY *pub = EVP_PKEY_new();
    OSSL_PARAM group[] = { OSSL_PARAM_utf8_string(OSSL_PKEY_PARAM_GROUP_NAME, "P-256", 0), OSSL_PARAM_END };
    EVP_PKEY_CTX *c = EVP_PKEY_CTX_new_from_name(NULL, "EC", NULL);
    OSSL_PARAM params[] = { group[0], OSSL_PARAM_octet_string(OSSL_PKEY_PARAM_PUB_KEY, (void *)key.at, (size_t)(key.end - key.at)), OSSL_PARAM_END };
    EVP_PKEY_free(pub); pub = NULL;
    int ok = c && EVP_PKEY_fromdata_init(c) > 0 && EVP_PKEY_fromdata(c, &pub, EVP_PKEY_PUBLIC_KEY, params) > 0;
    EVP_MD_CTX *m = ow_rt_must(EVP_MD_CTX_new());
    ok = ok && EVP_DigestVerifyInit(m, NULL, EVP_sha256(), NULL, pub) > 0 &&
        EVP_DigestVerify(m, sig.at, (size_t)(sig.end - sig.at), b->data, b->len) == 1;
    EVP_MD_CTX_free(m); EVP_PKEY_free(pub); EVP_PKEY_CTX_free(c);
    return ok;
}
/* Checks a key package of this user and answers with a Welcome into a new group, whose
 * keys decrypt what arrives from now on. NULL when the package is not valid. */
void *ow_rt_voice_peer_welcome(void *h, const char *user, void *package) {
    struct peer *p = h;
    struct ow_blob *b = package;
    if (!p || !user || !b) return NULL;
    struct ow_mls_reader r = { b->data, b->data + b->len, 0 };
    uint64_t id = strtoull(user, NULL, 10);
    if (ow_mls_number(&r, 2) != 1 || ow_mls_number(&r, 2) != 2) return NULL;
    struct ow_mls_reader init = ow_mls_vector(&r);
    const unsigned char *leaf = r.at;
    ow_mls_vector(&r);
    struct ow_mls_reader key = ow_mls_vector(&r);
    if (ow_mls_number(&r, 2) != 1) return NULL;
    struct ow_mls_reader who = ow_mls_vector(&r);
    if (who.bad || who.end - who.at != 8 || ow_mls_number(&who, 8) != id) return NULL;
    for (int i = 0; i < 5; i++) ow_mls_vector(&r); /* capabilities */
    if (ow_mls_number(&r, 1) != 1 || ow_mls_number(&r, 8) != 0 || ow_mls_number(&r, 8) != UINT64_MAX) return NULL;
    ow_mls_vector(&r);
    const unsigned char *leaf_end = r.at;
    struct ow_mls_reader leaf_sig = ow_mls_vector(&r);
    ow_mls_vector(&r);
    const unsigned char *end = r.at;
    struct ow_mls_reader sig = ow_mls_vector(&r);
    if (r.bad || r.at != r.end || !verify(key, "LeafNodeTBS", leaf, (size_t)(leaf_end - leaf), leaf_sig) ||
        !verify(key, "KeyPackageTBS", b->data, (size_t)(end - b->data), sig)) return NULL;

    unsigned char joiner[32], member[32], welcome[32], gkey[16], nonce[12], epoch[32], exporter[32], zero[32] = {0}, ref[32], base[16], tag[16];
    static const unsigned char context_head[] = { 0, 1, 0, 2, 8, 'O', 'W', '-', 'G', 'R', 'O', 'U', 'P', 0, 0, 0, 0, 0, 0, 0, 1 };
    RAND_bytes(joiner, 32);
    struct ow_blob *group = ow_rt_blob(512), *info = ow_rt_blob(700), *context = ow_rt_blob(800), *secrets = ow_rt_blob(300);
    unsigned char junk[200];
    RAND_bytes(junk, sizeof(junk));
    ow_rt_blob_add(group, context_head, sizeof(context_head));
    ow_mls_vec(group, junk, 32); ow_mls_vec(group, junk + 32, 32);
    ow_mls_vec(group, junk, 100); /* extensions; longer than one length byte can say */
    size_t context_len = group->len;
    ow_mls_vec(group, junk, 77); ow_mls_vec(group, junk, 32); /* the rest of GroupInfo, which a client may ignore */
    if (!ow_mls_extract(joiner, 32, zero, 32, member) || !ow_mls_expand(member, 32, "welcome", "", 0, welcome, 32) ||
        !ow_mls_expand(welcome, 32, "key", "", 0, gkey, 16) || !ow_mls_expand(welcome, 32, "nonce", "", 0, nonce, 12) ||
        !ow_mls_expand(member, 32, "epoch", group->data, context_len, epoch, 32) ||
        !ow_mls_expand(epoch, 32, "exporter", "", 0, exporter, 32) || !ow_dave_base(exporter, id, base) ||
        !ow_gcm_seal(gkey, 128, nonce, NULL, 0, group->data, group->len, info->data, tag, 16)) return NULL;
    info->len = group->len;
    ow_rt_blob_add(info, tag, 16);
    ow_mls_vec(context, "MLS 1.0 Welcome", 15);
    ow_mls_vec(context, info->data, info->len);
    ow_mls_vec(secrets, joiner, 32);
    ow_rt_blob_add(secrets, "\0\0", 2); /* no path secret, no PSKs */

    unsigned char enc[80], sealed[200];
    size_t enc_len = sizeof(enc), sealed_len = sizeof(sealed);
    OSSL_HPKE_CTX *c = OSSL_HPKE_CTX_new(OSSL_HPKE_MODE_BASE, ow_mls_suite, OSSL_HPKE_ROLE_SENDER, NULL, NULL);
    int ok = c && OSSL_HPKE_encap(c, enc, &enc_len, init.at, (size_t)(init.end - init.at), context->data, context->len) == 1 &&
        OSSL_HPKE_seal(c, sealed, &sealed_len, NULL, 0, secrets->data, secrets->len) == 1;
    OSSL_HPKE_CTX_free(c);
    if (!ok) return NULL;
    struct ow_blob *hashed = ow_rt_blob(b->len + 64), *members = ow_rt_blob(700), *out = ow_rt_blob(1500);
    ow_mls_vec(hashed, "MLS 1.0 KeyPackage Reference", 28);
    ow_mls_vec(hashed, b->data, b->len);
    SHA256(hashed->data, hashed->len, ref);
    ow_mls_vec(members, junk, 32); ow_mls_vec(members, junk, 65); ow_mls_vec(members, junk, 50); /* another new member */
    ow_mls_vec(members, ref, 32); ow_mls_vec(members, enc, enc_len); ow_mls_vec(members, sealed, sealed_len);
    ow_rt_blob_add(out, "\0\2", 2);
    ow_mls_vec(out, members->data, members->len);
    ow_mls_vec(out, info->data, info->len);
    pthread_mutex_lock(&p->lock);
    memcpy(p->dave_base, base, 16); p->dave = 1;
    pthread_mutex_unlock(&p->lock);
    return out;
}
#else
typedef int ow_runtime_voice_peer_disabled;
#endif

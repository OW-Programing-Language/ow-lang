/* OW native runtime: JSON, YAML, bytes, text, regular expressions, crypto. */
#include "ow_runtime.h"
#define PCRE2_CODE_UNIT_WIDTH 8
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <pcre2.h>
#include <sqlite3.h>
#include <stdio.h>
#include <wctype.h>
#include <yaml.h>

/* ---- JSON: every returned handle is pooled, so none can dangle or leak ---- */
static void json_drop(void *v) { json_object_put(v); }
struct json_object *ow_rt_json(struct json_object *v) { return ow_rt_auto(v, json_drop); }
struct json_object *ow_rt_borrow(struct json_object *v) { return v ? ow_rt_json(json_object_get(v)) : NULL; }
#define IS(o, t) ((o) && json_object_is_type((o), json_type_##t))

extern void *ow_sys_json_parse(const char *text);
void *ow_rt_json_parse(const char *text) { return ow_rt_json(ow_sys_json_parse(text)); }
void *ow_rt_json_object(void) { return ow_rt_json(json_object_new_object()); }
void *ow_rt_json_array(void) { return ow_rt_json(json_object_new_array()); }
/* Explicit ownership for values that outlive the task (globals). */
void *ow_rt_json_retain(void *o) { return o ? json_object_get(o) : NULL; }
int ow_rt_json_release(void *o) { if (o) json_object_put(o); return 0; }
void *ow_rt_json_copy(void *o) {
    struct json_object *out = NULL;
    return o && !json_object_deep_copy(o, &out, NULL) ? ow_rt_json(out) : NULL;
}
const char *ow_rt_json_kind(void *o) {
    switch (json_object_get_type(o)) {
        case json_type_object: return "object"; case json_type_array: return "array";
        case json_type_string: return "string"; case json_type_int: return "int";
        case json_type_double: return "float"; case json_type_boolean: return "bool";
        default: return "null";
    }
}
void *ow_rt_json_get(void *o, const char *key) {
    struct json_object *v = NULL;
    return IS(o, object) && key && json_object_object_get_ex(o, key, &v) ? ow_rt_borrow(v) : NULL;
}
void *ow_rt_json_item(void *o, int i) {
    return IS(o, array) && i >= 0 && (size_t)i < json_object_array_length(o)
        ? ow_rt_borrow(json_object_array_get_idx(o, (size_t)i)) : NULL;
}
int ow_rt_json_has(void *o, const char *key) { return IS(o, object) && key && json_object_object_get_ex(o, key, NULL); }
int ow_rt_json_size(void *o) {
    return IS(o, array) ? (int)json_object_array_length(o) : IS(o, object) ? json_object_object_length(o) : 0;
}
void *ow_rt_json_keys(void *o) {
    struct json_object *out = ow_rt_json(json_object_new_array());
    if (!IS(o, object)) return out;
    json_object_object_foreach(o, key, value) {
        (void)value;
        json_object_array_add(out, json_object_new_string(key));
    }
    return out;
}
/* Scalars as text: strings unchanged, numbers and booleans in JSON form. */
const char *ow_rt_json_as_text(void *o) {
    if (IS(o, string)) {
        const char *s = json_object_get_string(o); size_t n = (size_t)json_object_get_string_len(o);
        return strlen(s) == n ? s : ow_rt_text(ow_rt_utf8(s, n));
    }
    return IS(o, int) || IS(o, double) || IS(o, boolean) ? ow_rt_textn(json_object_to_json_string(o), strlen(json_object_to_json_string(o))) : NULL;
}
double ow_rt_json_as_float(void *o) { return IS(o, int) || IS(o, double) ? json_object_get_double(o) : 0; }
int ow_rt_json_as_int(void *o) {
    if (IS(o, double)) { double d = json_object_get_double(o); return d >= INT_MAX ? INT_MAX : d <= INT_MIN ? INT_MIN : (int)d; }
    if (!IS(o, int)) return 0;
    int64_t n = json_object_get_int64(o);
    return n > INT_MAX ? INT_MAX : n < INT_MIN ? INT_MIN : (int)n;
}
int ow_rt_json_as_bool(void *o) { return IS(o, boolean) && json_object_get_boolean(o); }

void *ow_rt_json_text(const char *s) { return ow_rt_json(json_object_new_string(s ? s : "")); }
void *ow_rt_json_int(int v) { return ow_rt_json(json_object_new_int(v)); }
void *ow_rt_json_bool(int v) { return ow_rt_json(json_object_new_boolean(v != 0)); }
static struct json_object *shortest(double v) { /* fewest digits that read back as v */
    if (!isfinite(v)) return json_object_new_int(0);
    if (v == floor(v) && fabs(v) < 9007199254740992.0) return json_object_new_int64((int64_t)v);
    char buf[40];
    for (int p = 1; p <= 17; p++) { snprintf(buf, sizeof(buf), "%.*g", p, v); if (strtod(buf, NULL) == v) break; }
    return json_object_new_double_s(v, buf);
}
void *ow_rt_json_float(double v) { return ow_rt_json(shortest(v)); }
/* Containers take their own reference; a NULL value stores JSON null. */
int ow_rt_json_set(void *o, const char *key, void *value) {
    if (!IS(o, object) || !key || o == value) return -1;
    return json_object_object_add(o, key, value ? json_object_get(value) : NULL);
}
int ow_rt_json_push(void *o, void *value) {
    return IS(o, array) && o != value ? json_object_array_add(o, value ? json_object_get(value) : NULL) : -1;
}
int ow_rt_json_put(void *o, int i, void *value) {
    if (!IS(o, array) || i < 0 || (size_t)i >= json_object_array_length(o) || o == value) return -1;
    return json_object_array_put_idx(o, (size_t)i, value ? json_object_get(value) : NULL);
}
int ow_rt_json_remove(void *o, const char *key) { if (IS(o, object) && key) json_object_object_del(o, key); return 0; }
int ow_rt_json_remove_at(void *o, int i) {
    return IS(o, array) && i >= 0 && (size_t)i < json_object_array_length(o) ? json_object_array_del_idx(o, (size_t)i, 1) : -1;
}
const char *ow_rt_json_write(void *o, int pretty) {
    const char *s = json_object_to_json_string_ext(o, JSON_C_TO_STRING_NOSLASHESCAPE |
        (pretty ? JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_SPACED : JSON_C_TO_STRING_PLAIN));
    return s ? ow_rt_textn(s, strlen(s)) : NULL;
}
int ow_rt_json_equal(void *a, void *b) { return json_object_equal(a, b); }

/* ---- YAML 1.2 core schema to JSON ---- */
static int yaml_number(const char *s, struct json_object **out) {
    char *end; const char *d = s + (*s == '-' || *s == '+');
    if (!isdigit((unsigned char)*d) && !(*d == '.' && isdigit((unsigned char)d[1]))) return 0;
    for (const char *p = d; *p; ++p) if (!strchr("0123456789.eE+-", *p)) return 0;
    errno = 0;
    long long i = strtoll(s, &end, 10);
    if (!*end && !errno) { *out = json_object_new_int64(i); return 1; }
    double v = strtod(s, &end);
    if (*end) return 0;
    *out = shortest(v);
    return 1;
}
static struct json_object *yaml_value(yaml_document_t *doc, int id, int depth, int *budget) {
    yaml_node_t *n = yaml_document_get_node(doc, id);
    if (!n || depth > 64 || --*budget < 0) { *budget = -1; return NULL; }
    struct json_object *v = NULL;
    if (n->type == YAML_SCALAR_NODE) {
        const char *s = (const char *)n->data.scalar.value;
        if (n->data.scalar.style == YAML_PLAIN_SCALAR_STYLE) {
            if (!*s || !strcmp(s, "~") || !strcasecmp(s, "null")) return NULL;
            if (!strcmp(s, "true") || !strcmp(s, "True") || !strcmp(s, "TRUE")) return json_object_new_boolean(1);
            if (!strcmp(s, "false") || !strcmp(s, "False") || !strcmp(s, "FALSE")) return json_object_new_boolean(0);
            if (yaml_number(s, &v)) return v;
        }
        return json_object_new_string_len(s, (int)n->data.scalar.length);
    }
    if (n->type == YAML_SEQUENCE_NODE) {
        v = json_object_new_array();
        for (yaml_node_item_t *i = n->data.sequence.items.start; i < n->data.sequence.items.top; ++i)
            json_object_array_add(v, yaml_value(doc, *i, depth + 1, budget));
        return v;
    }
    v = json_object_new_object();
    for (yaml_node_pair_t *p = n->data.mapping.pairs.start; p < n->data.mapping.pairs.top; ++p) {
        yaml_node_t *k = yaml_document_get_node(doc, p->key);
        if (!k || k->type != YAML_SCALAR_NODE) { *budget = -1; break; }
        json_object_object_add(v, (const char *)k->data.scalar.value, yaml_value(doc, p->value, depth + 1, budget));
    }
    return v;
}
void *ow_rt_yaml_parse(const char *text) {
    yaml_parser_t parser; yaml_document_t doc;
    if (!text || !yaml_parser_initialize(&parser)) return NULL;
    yaml_parser_set_input_string(&parser, (const unsigned char *)text, strlen(text));
    struct json_object *v = NULL;
    if (yaml_parser_load(&parser, &doc)) {
        yaml_node_t *root = yaml_document_get_root_node(&doc);
        int budget = 200000; /* bounds alias expansion */
        if (root) v = yaml_value(&doc, (int)(root - doc.nodes.start) + 1, 0, &budget);
        if (budget < 0) { json_object_put(v); v = NULL; }
        yaml_document_delete(&doc);
    }
    yaml_parser_delete(&parser);
    return ow_rt_json(v);
}

/* ---- bytes ---- */
static void blob_drop(void *p) { struct ow_blob *b = p; free(b->data); free(b); }
struct ow_blob *ow_rt_blob(size_t reserve) {
    struct ow_blob *b = ow_rt_must(calloc(1, sizeof(*b)));
    b->cap = reserve + 1;
    b->data = ow_rt_must(malloc(b->cap));
    return ow_rt_auto(b, blob_drop);
}
int ow_rt_blob_add(struct ow_blob *b, const void *src, size_t n) {
    if (n > SIZE_MAX / 2 - b->len) return -1;
    if (b->len + n + 1 > b->cap) {
        size_t cap = (b->len + n + 1) * 2;
        b->data = ow_rt_must(realloc(b->data, cap)); b->cap = cap;
    }
    if (n) memcpy(b->data + b->len, src, n);
    b->len += n;
    return 0;
}
void *ow_rt_blob_new(void) { return ow_rt_blob(64); }
void *ow_rt_blob_text(const char *s) { struct ow_blob *b = ow_rt_blob(0); if (s) ow_rt_blob_add(b, s, strlen(s)); return b; }
int ow_rt_blob_size(void *h) { return h ? (int)((struct ow_blob *)h)->len : 0; }
int ow_rt_blob_append(void *h, void *other) {
    struct ow_blob *b = h, *o = other;
    if (!b || !o || b == o) return -1;
    return ow_rt_blob_add(b, o->data, o->len);
}
int ow_rt_blob_append_text(void *h, const char *s) { return h && s ? ow_rt_blob_add(h, s, strlen(s)) : -1; }
/* width 1..4 bytes; big: network byte order */
int ow_rt_blob_append_int(void *h, int value, int width, int big) {
    if (!h || width < 1 || width > 4) return -1;
    unsigned char out[4]; uint32_t v = (uint32_t)value;
    for (int i = 0; i < width; i++) out[big ? width - 1 - i : i] = (unsigned char)(v >> (8 * i));
    return ow_rt_blob_add(h, out, (size_t)width);
}
int ow_rt_blob_int(void *h, int at, int width, int big) { /* unsigned below width 4; 0 outside */
    struct ow_blob *b = h;
    if (!b || at < 0 || width < 1 || width > 4 || (size_t)at + (size_t)width > b->len) return 0;
    uint32_t v = 0;
    for (int i = 0; i < width; i++) v |= (uint32_t)b->data[at + (big ? width - 1 - i : i)] << (8 * i);
    return (int)v;
}
void *ow_rt_blob_slice(void *h, int at, int len) {
    struct ow_blob *b = h, *out = ow_rt_blob(0);
    if (!b || at < 0 || (size_t)at > b->len) return out;
    size_t n = len < 0 || (size_t)len > b->len - (size_t)at ? b->len - (size_t)at : (size_t)len;
    ow_rt_blob_add(out, b->data + at, n);
    return out;
}
const char *ow_rt_blob_as_text(void *h) { struct ow_blob *b = h; return b ? ow_rt_text(ow_rt_utf8((char *)b->data, b->len)) : NULL; }
const char *ow_rt_blob_hex(void *h) {
    struct ow_blob *b = h; if (!b) return NULL;
    char *s = ow_rt_must(malloc(b->len * 2 + 1));
    for (size_t i = 0; i < b->len; i++) sprintf(s + i * 2, "%02x", b->data[i]);
    s[b->len * 2] = 0;
    return ow_rt_text(s);
}
const char *ow_rt_blob_base64(void *h, int url_safe) { /* url_safe also drops padding */
    struct ow_blob *b = h; if (!b || b->len > INT_MAX / 2) return NULL;
    char *s = ow_rt_must(malloc((b->len + 2) / 3 * 4 + 1));
    int n = EVP_EncodeBlock((unsigned char *)s, b->data, (int)b->len);
    if (url_safe) {
        for (char *p = s; *p; ++p) { if (*p == '+') *p = '-'; else if (*p == '/') *p = '_'; }
        while (n && s[n - 1] == '=') s[--n] = 0;
    }
    return ow_rt_text(s);
}
void *ow_rt_blob_from_base64(const char *s) { /* standard or URL alphabet; NULL when malformed */
    if (!s) return NULL;
    size_t n = strlen(s);
    while (n && s[n - 1] == '=') n--;
    if (n % 4 == 1) return NULL;
    struct ow_blob *b = ow_rt_blob(n);
    uint32_t acc = 0; int bits = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i]; int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A'; else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52; else if (c == '+' || c == '-') v = 62;
        else if (c == '/' || c == '_') v = 63; else return NULL;
        acc = acc << 6 | (uint32_t)v; bits += 6;
        if (bits >= 8) { bits -= 8; unsigned char byte = (unsigned char)(acc >> bits); ow_rt_blob_add(b, &byte, 1); }
    }
    return b;
}
void *ow_rt_blob_random(int n) {
    if (n <= 0 || n > 1 << 20) return NULL;
    struct ow_blob *b = ow_rt_blob((size_t)n);
    if (RAND_bytes(b->data, n) != 1) return NULL;
    b->len = (size_t)n;
    return b;
}

/* ---- crypto ---- */
void *ow_rt_digest(const char *algorithm, void *h) {
    struct ow_blob *in = h; const EVP_MD *md = algorithm ? EVP_get_digestbyname(algorithm) : NULL;
    unsigned char out[EVP_MAX_MD_SIZE]; unsigned n = 0;
    if (!in || !md || !EVP_Digest(in->data, in->len, out, &n, md, NULL)) return NULL;
    struct ow_blob *b = ow_rt_blob(n); ow_rt_blob_add(b, out, n); return b;
}
void *ow_rt_hmac(const char *algorithm, void *key, void *h) {
    struct ow_blob *k = key, *in = h; const EVP_MD *md = algorithm ? EVP_get_digestbyname(algorithm) : NULL;
    unsigned char out[EVP_MAX_MD_SIZE]; unsigned n = 0;
    if (!in || !k || !md || k->len > INT_MAX || !HMAC(md, k->data, (int)k->len, in->data, in->len, out, &n)) return NULL;
    struct ow_blob *b = ow_rt_blob(n); ow_rt_blob_add(b, out, n); return b;
}
/* Constant time for equal lengths. */
int ow_rt_secret_equal(const char *a, const char *b) {
    size_t n = a ? strlen(a) : 0;
    return a && b && n == strlen(b) && CRYPTO_memcmp(a, b, n) == 0;
}
/* 32-byte seed, or 64-byte seed + public key as exported by most tools. */
void *ow_rt_ed25519_sign(void *key, void *message) {
    struct ow_blob *k = key, *m = message;
    if (!k || !m || (k->len != 32 && k->len != 64)) return NULL;
    EVP_PKEY *pk = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, NULL, k->data, 32);
    EVP_MD_CTX *c = EVP_MD_CTX_new();
    unsigned char sig[64]; size_t n = sizeof(sig);
    int ok = pk && c && EVP_DigestSignInit(c, NULL, NULL, NULL, pk) == 1 && EVP_DigestSign(c, sig, &n, m->data, m->len) == 1;
    EVP_MD_CTX_free(c); EVP_PKEY_free(pk);
    if (!ok) return NULL;
    struct ow_blob *b = ow_rt_blob(n); ow_rt_blob_add(b, sig, n); return b;
}
int ow_rt_ed25519_verify(void *key, void *message, void *signature) {
    struct ow_blob *k = key, *m = message, *s = signature;
    if (!k || !m || !s || k->len != 32 || s->len != 64) return 0;
    EVP_PKEY *pk = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, k->data, 32);
    EVP_MD_CTX *c = EVP_MD_CTX_new();
    int ok = pk && c && EVP_DigestVerifyInit(c, NULL, NULL, NULL, pk) == 1 && EVP_DigestVerify(c, s->data, 64, m->data, m->len) == 1;
    EVP_MD_CTX_free(c); EVP_PKEY_free(pk);
    return ok;
}
/* JWS ES256: PEM EC P-256 key, 64-byte r||s signature. */
void *ow_rt_es256_sign(const char *pem, void *message) {
    struct ow_blob *m = message;
    BIO *bio = pem && m ? BIO_new_mem_buf(pem, -1) : NULL;
    EVP_PKEY *pk = bio ? PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL) : NULL;
    EVP_MD_CTX *c = EVP_MD_CTX_new();
    unsigned char der[160], raw[64]; size_t n = sizeof(der); int ok = 0;
    if (pk && c && EVP_PKEY_base_id(pk) == EVP_PKEY_EC && EVP_PKEY_bits(pk) == 256 &&
        EVP_DigestSignInit(c, NULL, EVP_sha256(), NULL, pk) == 1 && EVP_DigestSign(c, der, &n, m->data, m->len) == 1) {
        const unsigned char *p = der; ECDSA_SIG *s = d2i_ECDSA_SIG(NULL, &p, (long)n);
        ok = s && BN_bn2binpad(ECDSA_SIG_get0_r(s), raw, 32) == 32 && BN_bn2binpad(ECDSA_SIG_get0_s(s), raw + 32, 32) == 32;
        ECDSA_SIG_free(s);
    }
    EVP_MD_CTX_free(c); EVP_PKEY_free(pk); BIO_free(bio);
    if (!ok) return NULL;
    struct ow_blob *b = ow_rt_blob(64); ow_rt_blob_add(b, raw, 64); return b;
}

/* ---- text (UTF-8; offsets and lengths are bytes unless named "runes") ---- */
static int utf8_step(const unsigned char *p, size_t left, uint32_t *out) { /* 0 when malformed */
    unsigned c = p[0];
    if (c < 0x80) { *out = c; return 1; }
    int n = c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3 : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
    if (!n || (size_t)n > left) return 0;
    uint32_t v = c & (0x7fu >> n);
    for (int i = 1; i < n; i++) { if ((p[i] & 0xc0) != 0x80) return 0; v = v << 6 | (p[i] & 0x3f); }
    if ((n == 3 && v < 0x800) || (n == 4 && v < 0x10000) || v > 0x10ffff || (v >= 0xd800 && v < 0xe000)) return 0;
    *out = v; return n;
}
static int utf8_put(uint32_t v, char *o) {
    if (v < 0x80) { o[0] = (char)v; return 1; }
    if (v < 0x800) { o[0] = (char)(0xc0 | v >> 6); o[1] = (char)(0x80 | (v & 63)); return 2; }
    if (v < 0x10000) { o[0] = (char)(0xe0 | v >> 12); o[1] = (char)(0x80 | (v >> 6 & 63)); o[2] = (char)(0x80 | (v & 63)); return 3; }
    o[0] = (char)(0xf0 | v >> 18); o[1] = (char)(0x80 | (v >> 12 & 63)); o[2] = (char)(0x80 | (v >> 6 & 63)); o[3] = (char)(0x80 | (v & 63)); return 4;
}
char *ow_rt_utf8(const char *src, size_t n) {
    char *out = ow_rt_must(malloc(n * 3 + 1)), *q = out;
    for (size_t i = 0; i < n;) {
        uint32_t v; int step = utf8_step((const unsigned char *)src + i, n - i, &v);
        if (step && v) { memcpy(q, src + i, (size_t)step); q += step; }
        else if (!step) q += utf8_put(0xfffd, q);
        i += step ? (size_t)step : 1;
    }
    *q = 0;
    return out;
}
#define S(x) ((x) ? (x) : "")
int ow_rt_text_size(const char *s) { return (int)strlen(S(s)); }
int ow_rt_text_runes(const char *s) { int n = 0; for (s = S(s); *s; ++s) n += (*s & 0xc0) != 0x80; return n; }
int ow_rt_text_find(const char *s, const char *part, int from) {
    s = S(s); size_t n = strlen(s);
    if (from < 0) from = 0;
    if ((size_t)from > n) return -1;
    const char *p = strstr(s + from, S(part)); return p ? (int)(p - s) : -1;
}
int ow_rt_text_find_last(const char *s, const char *part) {
    int at = -1; s = S(s); part = S(part);
    if (!*part) return (int)strlen(s);
    for (const char *p = s; (p = strstr(p, part)); ++p) at = (int)(p - s);
    return at;
}
/* len < 0: to the end. Out-of-range requests clamp. */
const char *ow_rt_text_sub(const char *s, int at, int len) {
    s = S(s); size_t n = strlen(s);
    if (at < 0) at = 0;
    if ((size_t)at >= n) return "";
    size_t take = len < 0 || (size_t)len > n - (size_t)at ? n - (size_t)at : (size_t)len;
    return ow_rt_textn(s + at, take);
}
const char *ow_rt_text_sub_runes(const char *s, int at, int len) {
    s = S(s); const char *start = NULL, *p = s; int i = 0;
    if (at < 0) at = 0;
    for (;; ++p) {
        if ((*p & 0xc0) == 0x80) continue;
        if (i == at) start = p;
        if (!*p || (len >= 0 && start && i == at + len)) break;
        i++;
    }
    return start ? ow_rt_textn(start, (size_t)(p - start)) : "";
}
static const char *map_case(const char *s, int upper) {
    s = S(s); size_t n = strlen(s); char *out = ow_rt_must(malloc(n * 2 + 5)), *q = out;
    for (size_t i = 0; i < n;) {
        uint32_t v; int step = utf8_step((const unsigned char *)s + i, n - i, &v);
        if (!step) { *q++ = s[i++]; continue; }
        if (v < 0x80) *q++ = (char)(upper ? toupper((int)v) : tolower((int)v));
        else q += utf8_put((uint32_t)(upper ? towupper((wint_t)v) : towlower((wint_t)v)), q);
        i += (size_t)step;
    }
    *q = 0; return ow_rt_text(out);
}
const char *ow_rt_text_lower(const char *s) { return map_case(s, 0); }
const char *ow_rt_text_upper(const char *s) { return map_case(s, 1); }
static size_t blank_size(const unsigned char *s, size_t n) { /* bytes of a Unicode blank at s, or 0 */
    uint32_t v; int step = utf8_step(s, n, &v);
    return step && (v == ' ' || (v >= 9 && v <= 13) || v == 0x85 || v == 0xa0 || v == 0x1680 || (v >= 0x2000 && v <= 0x200a) ||
        v == 0x2028 || v == 0x2029 || v == 0x202f || v == 0x205f || v == 0x3000) ? (size_t)step : 0;
}
const char *ow_rt_text_trim(const char *s, const char *set) { /* set "" = blanks, as Go's TrimSpace */
    s = S(s); size_t a = 0, n = strlen(s);
    if (set && *set) {
        a = strspn(s, set);
        while (n > a && strchr(set, s[n - 1])) n--;
        return ow_rt_textn(s + a, n - a);
    }
    for (size_t step; (step = blank_size((const unsigned char *)s + a, n - a)); a += step) {}
    while (n > a) {
        size_t last = n - 1;
        while (last > a && (s[last] & 0xc0) == 0x80) last--;
        if (blank_size((const unsigned char *)s + last, n - last) != n - last) break;
        n = last;
    }
    return ow_rt_textn(s + a, n - a);
}
const char *ow_rt_text_replace(const char *s, const char *from, const char *to) {
    s = S(s); from = S(from); to = S(to);
    if (!*from) return s;
    struct ow_blob *b = ow_rt_blob(strlen(s));
    size_t step = strlen(from), add = strlen(to);
    for (const char *p; (p = strstr(s, from)); s = p + step) { ow_rt_blob_add(b, s, (size_t)(p - s)); ow_rt_blob_add(b, to, add); }
    ow_rt_blob_add(b, s, strlen(s) + 1);
    return (char *)b->data;
}
void *ow_rt_text_split(const char *s, const char *sep) {
    struct json_object *out = ow_rt_json(json_object_new_array());
    s = S(s); sep = S(sep); size_t n = strlen(sep);
    if (!n) { json_object_array_add(out, json_object_new_string(s)); return out; }
    for (const char *p; (p = strstr(s, sep)); s = p + n) json_object_array_add(out, json_object_new_string_len(s, (int)(p - s)));
    json_object_array_add(out, json_object_new_string(s));
    return out;
}
void *ow_rt_text_fields(const char *s) { /* split on runs of whitespace */
    struct json_object *out = ow_rt_json(json_object_new_array());
    for (s = S(s); *(s += strspn(s, " \t\r\n\v\f"));) {
        size_t n = strcspn(s, " \t\r\n\v\f");
        json_object_array_add(out, json_object_new_string_len(s, (int)n)); s += n;
    }
    return out;
}
const char *ow_rt_text_join(void *a, const char *sep) {
    struct ow_blob *b = ow_rt_blob(64); size_t n = IS(a, array) ? json_object_array_length(a) : 0;
    for (size_t i = 0; i < n; i++) {
        const char *s = ow_rt_json_as_text(json_object_array_get_idx(a, i));
        if (i) ow_rt_blob_add(b, S(sep), strlen(S(sep)));
        ow_rt_blob_add(b, S(s), strlen(S(s)));
    }
    ow_rt_blob_add(b, "", 1);
    return (char *)b->data;
}
int ow_rt_text_compare(const char *a, const char *b) { int c = strcmp(S(a), S(b)); return (c > 0) - (c < 0); }
int ow_rt_text_is_int(const char *s) { /* fits a 32-bit int, optional sign, digits only */
    s = S(s); char *end; const char *d = s + (*s == '-' || *s == '+');
    if (!isdigit((unsigned char)*d)) return 0;
    errno = 0; long long v = strtoll(s, &end, 10);
    return !*end && !errno && v >= INT_MIN && v <= INT_MAX;
}
int ow_rt_text_to_int(const char *s) { return ow_rt_text_is_int(s) ? (int)strtol(s, NULL, 10) : 0; }
int ow_rt_text_is_float(const char *s) {
    s = S(s); char *end; const char *d = s + (*s == '-' || *s == '+');
    if (!isdigit((unsigned char)*d) && *d != '.') return 0;
    if (strpbrk(s, "xXpP")) return 0;
    double v = strtod(s, &end); return end != s && !*end && isfinite(v);
}
double ow_rt_text_to_float(const char *s) { return ow_rt_text_is_float(s) ? strtod(s, NULL) : 0; }
const char *ow_rt_text_fixed(double v, int decimals) {
    char buf[400]; int n = snprintf(buf, sizeof(buf), "%.*f", decimals < 0 ? 0 : decimals > 20 ? 20 : decimals, v);
    return ow_rt_textn(buf, (size_t)n);
}
const char *ow_rt_text_pad(int v, int width) { char b[64]; int n = snprintf(b, sizeof(b), "%0*d", width > 40 ? 40 : width, v); return ow_rt_textn(b, (size_t)n); }
const char *ow_rt_text_rune(int code) { char b[5]; int n = code > 0 && code <= 0x10ffff ? utf8_put((uint32_t)code, b) : 0; return ow_rt_textn(b, (size_t)n); }
int ow_rt_text_rune_at(const char *s, int at) { /* code point starting at byte `at`, -1 at the end */
    s = S(s); size_t n = strlen(s); uint32_t v;
    if (at < 0 || (size_t)at >= n) return -1;
    return utf8_step((const unsigned char *)s + at, n - (size_t)at, &v) ? (int)v : 0xfffd;
}
const char *ow_rt_url_encode(const char *s) { /* like Go's url.QueryEscape */
    s = S(s); char *out = ow_rt_must(malloc(strlen(s) * 3 + 1)), *q = out;
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || strchr("-_.~", c)) *q++ = (char)c; else if (c == ' ') *q++ = '+'; else q += sprintf(q, "%%%02X", c);
    }
    *q = 0; return ow_rt_text(out);
}
const char *ow_rt_url_decode(const char *s) {
    s = S(s); size_t n = strlen(s), j = 0; char *t = ow_rt_must(malloc(n + 1));
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        if (s[i] == '+') t[j++] = ' ';
        else if (s[i] == '%' && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2]) && sscanf(s + i + 1, "%2x", &v) == 1) { t[j++] = (char)v; i += 2; }
        else t[j++] = s[i];
    }
    char *clean = ow_rt_utf8(t, j); free(t); return ow_rt_text(clean);
}

/* ---- unsigned 64-bit decimals: snowflakes and permission bits ---- */
static uint64_t u64(const char *s) { return s && isdigit((unsigned char)*s) ? strtoull(s, NULL, 10) : 0; }
static const char *u64_text(uint64_t v) { char b[24]; int n = snprintf(b, sizeof(b), "%llu", (unsigned long long)v); return ow_rt_textn(b, (size_t)n); }
int ow_rt_bits_has(const char *v, const char *mask) { return (u64(v) & u64(mask)) == u64(mask); }
const char *ow_rt_bits_or(const char *a, const char *b) { return u64_text(u64(a) | u64(b)); }
const char *ow_rt_bits_clear(const char *a, const char *b) { return u64_text(u64(a) & ~u64(b)); }
int ow_rt_id_compare(const char *a, const char *b) { uint64_t x = u64(a), y = u64(b); return (x > y) - (x < y); }
/* (id >> shift) mod n: shard numbers, default avatars. */
int ow_rt_id_part(const char *id, int shift, int n) { return n > 0 && shift >= 0 && shift < 64 ? (int)((u64(id) >> shift) % (unsigned)n) : 0; }
double ow_rt_snowflake_time(const char *id) { return (double)((u64(id) >> 22) + 1420070400000ull) / 1000.0; }

/* ---- regular expressions (PCRE2, UTF-8, bounded backtracking) ---- */
#define RE_CACHE 64
static struct { char *pattern; pcre2_code *code; unsigned long used; } cache[RE_CACHE];
static unsigned long cache_clock;
static pcre2_code *re_get(const char *pattern) {
    int slot = 0;
    for (int i = 0; i < RE_CACHE; i++) {
        if (cache[i].pattern && !strcmp(cache[i].pattern, pattern)) { cache[i].used = ++cache_clock; return cache[i].code; }
        if (cache[i].used < cache[slot].used) slot = i;
    }
    int err; PCRE2_SIZE at;
    pcre2_code *c = pcre2_compile((PCRE2_SPTR)pattern, PCRE2_ZERO_TERMINATED, PCRE2_UTF | PCRE2_MATCH_INVALID_UTF, &err, &at, NULL);
    if (!c) return NULL;
    pcre2_jit_compile(c, PCRE2_JIT_COMPLETE);
    free(cache[slot].pattern); pcre2_code_free(cache[slot].code);
    cache[slot].pattern = ow_rt_must(strdup(pattern)); cache[slot].code = c; cache[slot].used = ++cache_clock;
    return c;
}
int ow_rt_re_valid(const char *pattern) { return pattern && re_get(pattern) != NULL; }
/* Compiled patterns have a small stack: a long repetition overflows it. Match
 * such texts again without it, or a padded text would count as "no match". */
static int re_match(pcre2_code *c, const char *text, size_t n, size_t at, pcre2_match_data *m) {
    int rc = pcre2_match(c, (PCRE2_SPTR)text, n, at, 0, m, NULL);
    return rc == PCRE2_ERROR_JIT_STACKLIMIT ? pcre2_match(c, (PCRE2_SPTR)text, n, at, PCRE2_NO_JIT, m, NULL) : rc;
}
/* Array of matches; each match is [whole, group1, ...] with "" for unset groups. */
void *ow_rt_re_find(const char *pattern, const char *text, int limit) {
    struct json_object *out = ow_rt_json(json_object_new_array());
    pcre2_code *c = pattern && text ? re_get(pattern) : NULL;
    if (!c) return out;
    pcre2_match_data *m = ow_rt_must(pcre2_match_data_create_from_pattern(c, NULL));
    uint32_t groups; pcre2_pattern_info(c, PCRE2_INFO_CAPTURECOUNT, &groups);
    size_t n = strlen(text), at = 0; int found = 0;
    while (at <= n && (limit <= 0 || found < limit)) {
        int rc = re_match(c, text, n, at, m);
        if (rc < 0) break;
        PCRE2_SIZE *o = pcre2_get_ovector_pointer(m);
        struct json_object *hit = json_object_new_array();
        for (uint32_t g = 0; g <= groups; g++) {
            int set = g < (uint32_t)rc && o[2 * g] != PCRE2_UNSET && o[2 * g + 1] >= o[2 * g];
            json_object_array_add(hit, json_object_new_string_len(set ? text + o[2 * g] : "", set ? (int)(o[2 * g + 1] - o[2 * g]) : 0));
        }
        json_object_array_add(out, hit); found++;
        size_t next = o[1] > at ? o[1] : at;
        if (o[1] == o[0]) { next = o[1] + 1; while (next < n && (text[next] & 0xc0) == 0x80) next++; }
        at = next;
    }
    pcre2_match_data_free(m);
    return out;
}
int ow_rt_re_test(const char *pattern, const char *text) { return (int)json_object_array_length(ow_rt_re_find(pattern, text, 1)); }
/* Replacement uses $1 / ${1}; returns the input when the pattern is invalid. */
const char *ow_rt_re_replace(const char *pattern, const char *text, const char *with) {
    pcre2_code *c = pattern && text && with ? re_get(pattern) : NULL;
    if (!c) return text;
    PCRE2_SIZE n = strlen(text) * 2 + strlen(with) + 256;
    uint32_t interpret = 0;
    for (;;) {
        char *buf = ow_rt_must(malloc(n + 1)); PCRE2_SIZE got = n;
        int rc = pcre2_substitute(c, (PCRE2_SPTR)text, PCRE2_ZERO_TERMINATED, 0,
            PCRE2_SUBSTITUTE_GLOBAL | PCRE2_SUBSTITUTE_OVERFLOW_LENGTH | PCRE2_SUBSTITUTE_UNSET_EMPTY | interpret, NULL, NULL,
            (PCRE2_SPTR)with, PCRE2_ZERO_TERMINATED, (PCRE2_UCHAR *)buf, &got);
        if (rc == PCRE2_ERROR_NOMEMORY && got > n) { free(buf); n = got; continue; }
        if (rc == PCRE2_ERROR_JIT_STACKLIMIT && !interpret) { free(buf); interpret = PCRE2_NO_JIT; continue; }
        if (rc < 0) { free(buf); return text; }
        return ow_rt_text(buf);
    }
}

/* ---- SQLite: one call per statement, values always bound ---- */
void *ow_rt_db_open(const char *path) {
    sqlite3 *db = NULL;
    if (!path || sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, NULL) != SQLITE_OK) {
        sqlite3_close_v2(db);
        return NULL;
    }
    sqlite3_busy_timeout(db, 5000);
    return db;
}
static int db_bind(sqlite3_stmt *q, int i, struct json_object *v) {
    switch (json_object_get_type(v)) {
        case json_type_null: return sqlite3_bind_null(q, i);
        case json_type_int: return sqlite3_bind_int64(q, i, json_object_get_int64(v));
        case json_type_double: return sqlite3_bind_double(q, i, json_object_get_double(v));
        case json_type_boolean: return sqlite3_bind_int(q, i, json_object_get_boolean(v) != 0);
        case json_type_string: return sqlite3_bind_text(q, i, json_object_get_string(v), json_object_get_string_len(v), SQLITE_TRANSIENT);
        default: { const char *s = json_object_to_json_string_ext(v, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE);
            return sqlite3_bind_text(q, i, s, -1, SQLITE_TRANSIENT); }
    }
}
/* Runs one statement with a JSON array of parameters and returns its rows as
 * objects keyed by column name (empty for writes). NULL on error: see db_error. */
void *ow_rt_db_query(void *db, const char *sql, void *params) {
    sqlite3_stmt *q = NULL;
    const char *tail = NULL;
    if (!db || !sql || sqlite3_prepare_v2(db, sql, -1, &q, &tail) != SQLITE_OK || !q) return NULL;
    if (tail[strspn(tail, " \t\r\n;")]) { sqlite3_finalize(q); return NULL; } /* one statement only */
    struct json_object *rows = json_object_new_array();
    int n = sqlite3_bind_parameter_count(q), rc = SQLITE_OK, columns = sqlite3_column_count(q);
    if (n != (IS(params, array) ? (int)json_object_array_length(params) : 0)) rc = SQLITE_RANGE;
    for (int i = 0; rc == SQLITE_OK && i < n; i++) rc = db_bind(q, i + 1, json_object_array_get_idx(params, (size_t)i));
    if (rc == SQLITE_OK) while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
        struct json_object *row = json_object_new_object();
        for (int c = 0; c < columns; c++) {
            struct json_object *v = NULL;
            switch (sqlite3_column_type(q, c)) {
                case SQLITE_INTEGER: v = json_object_new_int64(sqlite3_column_int64(q, c)); break;
                case SQLITE_FLOAT: v = shortest(sqlite3_column_double(q, c)); break;
                case SQLITE_NULL: break;
                default: { const char *t = (const char *)sqlite3_column_blob(q, c);
                    v = json_object_new_string_len(t ? t : "", sqlite3_column_bytes(q, c)); }
            }
            json_object_object_add(row, sqlite3_column_name(q, c), v);
        }
        json_object_array_add(rows, row);
    }
    sqlite3_finalize(q);
    if (rc != SQLITE_DONE) { json_object_put(rows); return NULL; }
    return ow_rt_json(rows);
}
const char *ow_rt_db_error(void *db) { return db ? sqlite3_errmsg(db) : "database is not open"; }
int ow_rt_db_changes(void *db) { return db ? sqlite3_changes(db) : 0; }
const char *ow_rt_db_last_id(void *db) {
    char b[24];
    int n = snprintf(b, sizeof(b), "%lld", db ? (long long)sqlite3_last_insert_rowid(db) : 0LL);
    return ow_rt_textn(b, (size_t)n);
}
int ow_rt_db_close(void *db) { return db ? sqlite3_close_v2(db) : 0; }

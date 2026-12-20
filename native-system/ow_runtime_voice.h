/* Shared by the voice client and the test peer. */
#ifndef OW_RUNTIME_VOICE_H
#define OW_RUNTIME_VOICE_H
#include "ow_runtime.h"
#include <openssl/evp.h>
#include <openssl/hpke.h>

enum { VOICE_AES256_GCM = 1, VOICE_XCHACHA20 = 2 };
int ow_voice_mode(const char *name); /* 0 when unknown */

/* Length prefix of an MLS vector (RFC 9420 section 2.1.2); returns its size. */
size_t ow_mls_length(unsigned char *out, size_t n);
struct ow_mls_reader { const unsigned char *at, *end; int bad; };
uint64_t ow_mls_number(struct ow_mls_reader *r, int width);
struct ow_mls_reader ow_mls_vector(struct ow_mls_reader *r);
void ow_mls_vec(struct ow_blob *b, const void *src, size_t n); /* appends a vector */

/* MLS ExpandWithLabel for at most 32 bytes. 1 on success. */
int ow_mls_expand(const unsigned char *secret, size_t secret_len, const char *label,
                  const void *context, size_t context_len, unsigned char *out, size_t n);
int ow_mls_extract(const unsigned char *salt, size_t salt_len, const unsigned char *ikm, size_t ikm_len, unsigned char out[32]);
extern const OSSL_HPKE_SUITE ow_mls_suite;

/* Key of a user's frames from the group's exporter secret, and for one generation of it. */
int ow_dave_base(const unsigned char exporter[32], uint64_t user, unsigned char base[16]);
int ow_dave_key(const unsigned char base[16], uint32_t generation, unsigned char key[16]);

/* AES-GCM with a 12 byte nonce. Returns 1 on success. */
int ow_gcm_seal(const unsigned char *key, int bits, const unsigned char nonce[12], const void *aad, size_t aad_len,
                const void *src, size_t n, unsigned char *out, unsigned char *tag, int tag_len);
int ow_gcm_open(const unsigned char *key, int bits, const unsigned char nonce[12], const void *aad, size_t aad_len,
                const void *src, size_t n, unsigned char *out, const unsigned char *tag, int tag_len);
#endif

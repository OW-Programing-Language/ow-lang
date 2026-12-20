/* Shared internals of the OW native runtime (tasks, pools, blobs). */
#ifndef OW_RUNTIME_H
#define OW_RUNTIME_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <json-c/json.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* OW values use non-atomic reference counts, so exactly one task runs OW code
 * at a time. Blocking system calls happen between ow_rt_leave and ow_rt_enter. */
void ow_rt_leave(void);
void ow_rt_enter(void);

/* Autorelease: the value is freed when the current task's pool is released. */
void *ow_rt_auto(void *value, void (*release)(void *));
char *ow_rt_text(char *owned);              /* malloc'd text -> pooled */
char *ow_rt_textn(const char *src, size_t n);
struct json_object *ow_rt_json(struct json_object *owned); /* pooled reference */
struct json_object *ow_rt_borrow(struct json_object *child); /* retain + pool */

struct ow_blob { unsigned char *data; size_t len, cap; };
struct ow_blob *ow_rt_blob(size_t reserve); /* pooled, empty; NULL when out of memory */
int ow_rt_blob_add(struct ow_blob *b, const void *src, size_t n); /* 0 ok */

void *ow_rt_must(void *p);                  /* aborts with a message on NULL */
double ow_rt_now_ms(void);                  /* monotonic */
int ow_rt_stopping(void);
char *ow_rt_utf8(const char *src, size_t n); /* malloc'd, invalid bytes replaced, NUL removed */
#endif

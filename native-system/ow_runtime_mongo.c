/* OW native runtime, optional part: MongoDB client through libmongoc.
 * Link only with programs that import Mongo.ow. Documents are JSON values in MongoDB's
 * extended form: a date is {"$date": "2024-05-01T12:00:00Z"}, an id {"$oid": "..."}. */
#include "ow_runtime.h"
#include <mongoc/mongoc.h>
#include <stdio.h>

struct mongo { mongoc_client_pool_t *pool; char *database; int users, closed; };

static pthread_once_t mongo_once = PTHREAD_ONCE_INIT;
static void mongo_setup(void) {
    mongoc_log_set_handler(NULL, NULL); /* failures are reported through ow_rt_mongo_error */
    mongoc_init();
}
static __thread char mongo_reason[512];
const char *ow_rt_mongo_error(void) { return ow_rt_textn(mongo_reason, strlen(mongo_reason)); }

/* One call: what it needs, copied before the gate opens for other tasks. */
struct call {
    struct mongo *m;
    mongoc_client_t *client;
    mongoc_collection_t *collection;
    char *name;
    bson_t *first, *second;
    bson_error_t error;
    int ok;
};
static void mongo_free(void *h) {
    struct mongo *m = h;
    if (--m->users) return;
    mongoc_client_pool_destroy(m->pool);
    free(m->database); free(m);
}
static bson_t *to_bson(void *doc, bson_error_t *error) {
    if (!doc) return bson_new();
    if (!json_object_is_type(doc, json_type_object)) { snprintf(error->message, sizeof(error->message), "a document must be a JSON object"); return NULL; }
    const char *text = json_object_to_json_string_ext(doc, JSON_C_TO_STRING_PLAIN);
    return bson_new_from_json((const uint8_t *)text, -1, error);
}
static struct json_object *to_json(const bson_t *doc) {
    char *text = bson_as_relaxed_extended_json(doc, NULL);
    if (!text) return NULL;
    struct json_tokener *t = json_tokener_new_ex(128);
    struct json_object *o = json_tokener_parse_ex(t, text, (int)strlen(text) + 1);
    json_tokener_free(t);
    bson_free(text);
    return o;
}
/* Returns 1 with the gate open and a connection taken, 0 when the arguments are wrong. */
static int begin(struct call *c, struct mongo *m, const char *collection, void *first, void *second) {
    memset(c, 0, sizeof(*c));
    if (!m || m->closed) { snprintf(c->error.message, sizeof(c->error.message), "not connected"); goto wrong; }
    c->first = to_bson(first, &c->error);
    c->second = c->first ? to_bson(second, &c->error) : NULL;
    if (!c->second) goto wrong;
    c->m = m; m->users++;
    c->name = ow_rt_must(strdup(collection ? collection : ""));
    ow_rt_leave();
    c->client = mongoc_client_pool_pop(m->pool);
    if (*c->name) c->collection = mongoc_client_get_collection(c->client, m->database, c->name);
    return 1;
wrong:
    snprintf(mongo_reason, sizeof(mongo_reason), "%s", c->error.message);
    if (c->first) bson_destroy(c->first);
    return 0;
}
static int end(struct call *c) {
    if (c->collection) mongoc_collection_destroy(c->collection);
    mongoc_client_pool_push(c->m->pool, c->client);
    bson_destroy(c->first); bson_destroy(c->second);
    free(c->name);
    ow_rt_enter();
    mongo_free(c->m);
    snprintf(mongo_reason, sizeof(mongo_reason), "%s", c->ok ? "" : c->error.message);
    return c->ok ? 0 : -1;
}

static void limit_wait(mongoc_uri_t *uri, const char *option, int ms) {
    if (!mongoc_uri_has_option(uri, option)) mongoc_uri_set_option_as_int32(uri, option, ms);
}
static int ping(mongoc_client_pool_t *pool, double until, bson_error_t *error) {
    mongoc_client_t *client = mongoc_client_pool_pop(pool);
    bson_t *command = BCON_NEW("ping", BCON_INT32(1));
    int ok;
    do ok = mongoc_client_command_simple(client, "admin", command, NULL, NULL, error);
    while (!ok && error->domain == MONGOC_ERROR_SERVER_SELECTION && ow_rt_now_ms() < until);
    bson_destroy(command);
    mongoc_client_pool_push(pool, client);
    return ok;
}
/* Connects and pings the server, trying for connect_ms. Later calls give up after call_ms
 * unless the URI sets its own limits. NULL on failure: see ow_rt_mongo_error. */
void *ow_rt_mongo_open(const char *url, const char *database, int connect_ms, int call_ms) {
    bson_error_t error = { 0 };
    pthread_once(&mongo_once, mongo_setup);
    mongoc_uri_t *uri = mongoc_uri_new_with_error(url ? url : "", &error);
    if (!uri || !database || !*database) {
        snprintf(mongo_reason, sizeof(mongo_reason), "%s", uri ? "a database name is needed" : error.message);
        if (uri) mongoc_uri_destroy(uri);
        return NULL;
    }
    if (call_ms > 0) {
        limit_wait(uri, MONGOC_URI_SERVERSELECTIONTIMEOUTMS, call_ms);
        limit_wait(uri, MONGOC_URI_CONNECTTIMEOUTMS, call_ms);
        limit_wait(uri, MONGOC_URI_SOCKETTIMEOUTMS, call_ms);
    }
    struct mongo *m = ow_rt_must(calloc(1, sizeof(*m)));
    m->database = ow_rt_must(strdup(database));
    m->users = 1;
    ow_rt_leave();
    m->pool = mongoc_client_pool_new_with_error(uri, &error);
    mongoc_uri_destroy(uri);
    int ok = 0;
    if (m->pool) {
        mongoc_client_pool_set_error_api(m->pool, MONGOC_ERROR_API_VERSION_2);
        ok = ping(m->pool, ow_rt_now_ms() + connect_ms, &error);
        if (!ok) mongoc_client_pool_destroy(m->pool);
    }
    ow_rt_enter();
    snprintf(mongo_reason, sizeof(mongo_reason), "%s", ok ? "" : error.message);
    if (ok) return m;
    free(m->database); free(m);
    return NULL;
}
/* Calls that other tasks have in progress finish first. */
int ow_rt_mongo_close(void *h) {
    struct mongo *m = h;
    if (m && !m->closed) { m->closed = 1; mongo_free(m); }
    return 0;
}

/* Array of all matching documents; NULL on failure. options: {"sort": ..., "limit": ...} */
void *ow_rt_mongo_find(void *h, const char *collection, void *filter, void *options) {
    struct call c;
    if (!begin(&c, h, collection, filter, options)) return NULL;
    struct json_object *out = json_object_new_array();
    const bson_t *doc;
    mongoc_cursor_t *cursor = mongoc_collection_find_with_opts(c.collection, c.first, c.second, NULL);
    while (mongoc_cursor_next(cursor, &doc)) json_object_array_add(out, to_json(doc));
    c.ok = !mongoc_cursor_error(cursor, &c.error);
    mongoc_cursor_destroy(cursor);
    if (end(&c)) { json_object_put(out); return NULL; }
    return ow_rt_json(out);
}
int ow_rt_mongo_insert(void *h, const char *collection, void *doc) {
    struct call c;
    if (!begin(&c, h, collection, doc, NULL)) return -1;
    c.ok = mongoc_collection_insert_one(c.collection, c.first, NULL, NULL, &c.error);
    return end(&c);
}
/* Replaces the first match; upsert 1 inserts the document when nothing matches. */
int ow_rt_mongo_replace(void *h, const char *collection, void *filter, void *doc, int upsert) {
    struct call c;
    if (!begin(&c, h, collection, filter, doc)) return -1;
    bson_t *options = BCON_NEW("upsert", BCON_BOOL(upsert != 0));
    c.ok = mongoc_collection_replace_one(c.collection, c.first, c.second, options, NULL, &c.error);
    bson_destroy(options);
    return end(&c);
}
/* Deletes every match, or only the first. Returns how many were deleted, -1 on failure. */
int ow_rt_mongo_delete(void *h, const char *collection, void *filter, int only_first) {
    struct call c;
    bson_t reply;
    bson_iter_t found;
    if (!begin(&c, h, collection, filter, NULL)) return -1;
    c.ok = (only_first ? mongoc_collection_delete_one : mongoc_collection_delete_many)(c.collection, c.first, NULL, &reply, &c.error);
    int count = bson_iter_init_find(&found, &reply, "deletedCount") ? (int)bson_iter_as_int64(&found) : 0;
    bson_destroy(&reply);
    return end(&c) ? -1 : count;
}
/* keys: {"field": 1}; options: {"unique": true}, {"expireAfterSeconds": 0}, ... */
int ow_rt_mongo_index(void *h, const char *collection, void *keys, void *options) {
    struct call c;
    if (!begin(&c, h, collection, keys, options)) return -1;
    mongoc_index_model_t *model = mongoc_index_model_new(c.first, c.second);
    c.ok = mongoc_collection_create_indexes_with_opts(c.collection, &model, 1, NULL, NULL, &c.error);
    mongoc_index_model_destroy(model);
    return end(&c);
}
/* Any other database command, such as {"dropDatabase": 1}; returns the server's answer. */
void *ow_rt_mongo_command(void *h, void *command) {
    struct call c;
    bson_t reply;
    if (!begin(&c, h, NULL, command, NULL)) return NULL;
    c.ok = mongoc_client_command_simple(c.client, c.m->database, c.first, NULL, &reply, &c.error);
    struct json_object *out = to_json(&reply);
    bson_destroy(&reply);
    if (end(&c)) { json_object_put(out); return NULL; }
    return ow_rt_json(out);
}

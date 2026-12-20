/* OW native runtime: tasks, queues, value pools, time, files and processes.
 * Generic system services only; no application logic. */
#include "ow_runtime.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <openssl/rand.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

void *ow_rt_must(void *p) {
    if (!p) { fputs("OW runtime: out of memory\n", stderr); abort(); }
    return p;
}

/* ---- one OW task at a time, first come first served ---- */
/* Leaving wakes the next waiter only: thousands of waiting tasks cost nothing. */
struct waiter { struct waiter *next; pthread_cond_t turn; int go; };
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static struct waiter *waiting_first, **waiting_last = &waiting_first;
static int taken;
static int started;
static __thread int inside;

/* Tasks wait in line for a worker thread. A new worker starts only while fewer than
 * BUSY_MAX of them want to run OW code; the others are blocked in a system call.
 * All of this is guarded by the gate's mutex. */
#define BUSY_MAX 8
#define WORKERS_MAX 400 /* not counting sleeping ones; bounds open connections */
#define THREADS_MAX 8000
#define IDLE_MS 10000
struct task { struct task *next; int (*body)(int); char *payload; };
static struct task *line_first, **line_last = &line_first;
static struct waiter *idle_workers;
static int workers, resting, busy, coming; /* coming: woken or started, has not taken a task yet */
static __thread int worker, counted;
static void *worker_main(void *unused);

static void staff(void) { /* the mutex is held */
    if (!line_first || busy + coming >= BUSY_MAX) return;
    struct waiter *w = idle_workers;
    if (w) {
        idle_workers = w->next;
        w->go = 1;
        pthread_cond_signal(&w->turn);
        coming++;
        return;
    }
    if (workers - resting >= WORKERS_MAX || workers >= THREADS_MAX) return;
    pthread_attr_t attr; pthread_t id;
    sigset_t all, old;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 2u << 20);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    sigfillset(&all); pthread_sigmask(SIG_SETMASK, &all, &old); /* signals go to main */
    /* When the system refuses, the task stays in line for the next worker that is free. */
    if (!pthread_create(&id, &attr, worker_main, NULL)) { workers++; coming++; }
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    pthread_attr_destroy(&attr);
}

void ow_rt_enter(void) {
    if (!started || inside) return;
    pthread_mutex_lock(&gate);
    if (worker && !counted) { counted = 1; busy++; }
    if (taken) {
        struct waiter me = { NULL, PTHREAD_COND_INITIALIZER, 0 };
        *waiting_last = &me;
        waiting_last = &me.next;
        while (!me.go) pthread_cond_wait(&me.turn, &gate);
        pthread_cond_destroy(&me.turn);
    }
    taken = 1;
    pthread_mutex_unlock(&gate);
    inside = 1;
}
void ow_rt_leave(void) {
    if (!started || !inside) return;
    inside = 0;
    pthread_mutex_lock(&gate);
    struct waiter *next = waiting_first;
    if (next) { /* handed over without opening the gate, so nobody can overtake */
        waiting_first = next->next;
        if (!waiting_first) waiting_last = &waiting_first;
        next->go = 1;
        pthread_cond_signal(&next->turn);
    } else taken = 0;
    if (counted) { counted = 0; busy--; }
    staff();
    pthread_mutex_unlock(&gate);
}

/* ---- value pools ---- */
struct pooled { void *value; void (*release)(void *); };
static __thread struct pooled *pool;
static __thread size_t pool_len, pool_cap;

void *ow_rt_auto(void *value, void (*release)(void *)) {
    if (!value) return NULL;
    if (pool_len == pool_cap) {
        pool_cap = pool_cap ? pool_cap * 2 : 64;
        pool = ow_rt_must(realloc(pool, pool_cap * sizeof(*pool)));
    }
    pool[pool_len].value = value;
    pool[pool_len++].release = release;
    return value;
}
int ow_rt_pool_mark(void) { return (int)pool_len; }
int ow_rt_pool_release(int mark) {
    while (mark >= 0 && pool_len > (size_t)mark) {
        struct pooled p = pool[--pool_len];
        p.release(p.value);
    }
    return 0;
}
char *ow_rt_text(char *owned) { return ow_rt_auto(owned, free); }
char *ow_rt_textn(const char *src, size_t n) {
    char *s = ow_rt_must(malloc(n + 1));
    memcpy(s, src, n); s[n] = 0;
    return ow_rt_text(s);
}

/* ---- tasks ---- */
static __thread char *task_payload;
static int live_tasks;
static atomic_int stop_flag; /* set in the signal handler, read by every thread */

/* Waits for a task, NULL after some time without one. The mutex is held. */
static struct task *next_task(void) {
    if (!line_first) {
        struct waiter me = { .next = idle_workers };
        struct timespec until;
        pthread_condattr_t a; pthread_condattr_init(&a);
        pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
        pthread_cond_init(&me.turn, &a); pthread_condattr_destroy(&a);
        idle_workers = &me;
        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_sec += IDLE_MS / 1000;
        while (!me.go && pthread_cond_timedwait(&me.turn, &gate, &until) != ETIMEDOUT) {}
        if (me.go) coming--;
        else {
            struct waiter **at = &idle_workers;
            while (*at != &me) at = &(*at)->next;
            *at = me.next;
        }
        pthread_cond_destroy(&me.turn);
    }
    struct task *t = line_first;
    if (t) {
        line_first = t->next;
        if (!line_first) line_last = &line_first;
        counted = 1; busy++;
    }
    return t;
}
static void *worker_main(void *unused) {
    struct task *t;
    worker = 1;
    pthread_mutex_lock(&gate);
    coming--;
    while ((t = next_task())) {
        pthread_mutex_unlock(&gate);
        ow_rt_enter();
        task_payload = t->payload;
        t->body(0);
        ow_rt_pool_release(0);
        task_payload = NULL;
        free(t->payload); free(t);
        live_tasks--;
        ow_rt_leave();
        pthread_mutex_lock(&gate);
    }
    workers--;
    pthread_mutex_unlock(&gate);
    free(pool); pool = NULL; pool_cap = 0;
    return unused;
}
static void on_signal(int sig) { (void)sig; stop_flag = 1; }

/* Call once, from main, before any other runtime function. */
int ow_rt_start(void) {
    if (started) return 0;
    started = 1;
    setlocale(LC_CTYPE, "C.UTF-8"); /* Unicode case mapping; numbers stay in C format */
    ow_rt_enter();
    struct sigaction ignore = { .sa_handler = SIG_IGN }, stop = { .sa_handler = on_signal };
    sigemptyset(&ignore.sa_mask); sigemptyset(&stop.sa_mask);
    sigaction(SIGPIPE, &ignore, NULL);
    sigaction(SIGINT, &stop, NULL);
    sigaction(SIGTERM, &stop, NULL);
    setvbuf(stdout, NULL, _IOLBF, 0);
    return 0;
}
int ow_rt_spawn(int (*body)(int), const char *payload) {
    if (!started || !body) return -1;
    struct task *t = ow_rt_must(calloc(1, sizeof(*t)));
    t->body = body;
    t->payload = ow_rt_must(strdup(payload ? payload : ""));
    pthread_mutex_lock(&gate);
    *line_last = t; line_last = &t->next;
    staff();
    pthread_mutex_unlock(&gate);
    live_tasks++;
    return 0;
}
/* Named handlers let a library start a task whose function its user chose. */
struct handler { struct handler *next; char *name; int (*body)(int); };
static struct handler *handlers;
int ow_rt_on(const char *name, int (*body)(int)) {
    if (!name || !body) return -1;
    struct handler *h = handlers;
    while (h && strcmp(h->name, name)) h = h->next;
    if (!h) {
        h = ow_rt_must(calloc(1, sizeof(*h)));
        h->name = ow_rt_must(strdup(name)); h->next = handlers; handlers = h;
    }
    h->body = body;
    return 0;
}
int ow_rt_emit(const char *name, const char *payload) { /* -1 when nothing handles the name */
    struct handler *h = handlers;
    while (h && name && strcmp(h->name, name)) h = h->next;
    return h && name ? ow_rt_spawn(h->body, payload) : -1;
}
const char *ow_rt_payload(void) { return task_payload; }
int ow_rt_tasks(void) { return live_tasks; }
int ow_rt_stopping(void) { return stop_flag; }
int ow_rt_request_stop(void) { stop_flag = 1; return 0; }

double ow_rt_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}
static void rest(int change) {
    if (!worker) return;
    pthread_mutex_lock(&gate);
    resting += change;
    pthread_mutex_unlock(&gate);
}
int ow_rt_sleep(double ms) {
    if (!(ms > 0)) ms = 0;
    rest(1);
    ow_rt_leave();
    struct timespec ts = { (time_t)(ms / 1000), (long)(fmod(ms, 1000) * 1e6) };
    /* A stop request interrupts main's sleep through EINTR. */
    while (nanosleep(&ts, &ts) && errno == EINTR && !stop_flag) {}
    rest(-1);
    ow_rt_enter();
    return 0;
}
int ow_rt_exit(int code) {
    fflush(NULL);
    /* The gate stays closed: no other task can touch OW values from here on. */
    exit(code);
}

/* ---- named queues: wake a waiting task and hand it text ---- */
struct item { struct item *next; char *text; };
struct queue { struct queue *next; char *name; struct item *head, *tail; int size, waiting; pthread_cond_t filled; };
static struct queue *queues;
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
static struct queue **queue_find(const char *name) {
    struct queue **q = &queues;
    while (*q && strcmp((*q)->name, name)) q = &(*q)->next;
    return q;
}
static struct queue *queue_get(const char *name) {
    struct queue **q = queue_find(name);
    if (!*q) {
        *q = ow_rt_must(calloc(1, sizeof(**q)));
        (*q)->name = ow_rt_must(strdup(name));
        pthread_condattr_t a; pthread_condattr_init(&a);
        pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
        pthread_cond_init(&(*q)->filled, &a); pthread_condattr_destroy(&a);
    }
    return *q;
}
static void queue_trim(const char *name) { /* idle queues cost nothing */
    struct queue **at = queue_find(name), *q = *at;
    if (q && !q->head && !q->waiting) {
        *at = q->next;
        pthread_cond_destroy(&q->filled); free(q->name); free(q);
    }
}
int ow_rt_queue_push(const char *name, const char *text) {
    if (!name || !text) return -1;
    struct item *i = ow_rt_must(calloc(1, sizeof(*i)));
    i->text = ow_rt_must(strdup(text));
    pthread_mutex_lock(&queue_lock);
    struct queue *q = queue_get(name);
    if (q->tail) q->tail->next = i; else q->head = i;
    q->tail = i; q->size++;
    pthread_cond_signal(&q->filled);
    pthread_mutex_unlock(&queue_lock);
    return 0;
}
/* NULL on timeout. timeout_ms < 0 waits forever. */
const char *ow_rt_queue_pop(const char *name, double timeout_ms) {
    if (!name) return NULL;
    char *text = NULL;
    struct timespec until;
    clock_gettime(CLOCK_MONOTONIC, &until);
    if (timeout_ms >= 0) {
        double ns = until.tv_nsec + fmod(timeout_ms, 1000) * 1e6;
        until.tv_sec += (time_t)(timeout_ms / 1000) + (time_t)(ns / 1e9);
        until.tv_nsec = (long)fmod(ns, 1e9);
    }
    ow_rt_leave();
    pthread_mutex_lock(&queue_lock);
    struct queue *q = queue_get(name);
    q->waiting++;
    while (!q->head && timeout_ms != 0) {
        if (timeout_ms < 0) pthread_cond_wait(&q->filled, &queue_lock);
        else if (pthread_cond_timedwait(&q->filled, &queue_lock, &until) == ETIMEDOUT) break;
    }
    if (q->head) {
        struct item *i = q->head;
        q->head = i->next;
        if (!q->head) q->tail = NULL;
        q->size--; text = i->text; free(i);
    }
    q->waiting--;
    queue_trim(name);
    pthread_mutex_unlock(&queue_lock);
    ow_rt_enter();
    return ow_rt_text(text);
}
int ow_rt_queue_size(const char *name) {
    pthread_mutex_lock(&queue_lock);
    struct queue *q = name ? *queue_find(name) : NULL;
    int n = q ? q->size : 0;
    pthread_mutex_unlock(&queue_lock);
    return n;
}
int ow_rt_queue_clear(const char *name) {
    pthread_mutex_lock(&queue_lock);
    struct queue *q = name ? *queue_find(name) : NULL;
    if (q) {
        for (struct item *i = q->head, *n; i; i = n) { n = i->next; free(i->text); free(i); }
        q->head = q->tail = NULL; q->size = 0;
        queue_trim(name);
    }
    pthread_mutex_unlock(&queue_lock);
    return 0;
}

/* ---- time ---- */
double ow_rt_time(void) { /* Unix seconds with fraction */
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
/* zone "UTC" or "" for local time; layout is strftime's. */
const char *ow_rt_time_format(double unix_time, const char *layout, const char *zone) {
    if (!layout || !isfinite(unix_time)) return NULL;
    time_t t = (time_t)floor(unix_time); struct tm tm; char buf[256];
    if (!(zone && !strcmp(zone, "UTC") ? gmtime_r(&t, &tm) : localtime_r(&t, &tm))) return NULL;
    size_t n = strftime(buf, sizeof(buf), layout, &tm);
    return ow_rt_textn(buf, n);
}
/* Go's time.RFC3339: "Z" for UTC, otherwise "+02:00". */
const char *ow_rt_time_rfc3339(double unix_time, const char *zone) {
    char *s = (char *)ow_rt_time_format(unix_time, "%Y-%m-%dT%H:%M:%S%z", zone);
    if (!s) return NULL;
    size_t n = strlen(s);
    if (n < 24) return s;
    if (!strcmp(s + n - 5, "+0000")) { s[n - 5] = 'Z'; s[n - 4] = 0; return s; }
    char out[40];
    snprintf(out, sizeof(out), "%.*s:%s", (int)(n - 2), s, s + n - 2);
    return ow_rt_textn(out, strlen(out));
}
/* RFC3339 with optional fraction; NaN-free: -1 when the text is not a time. */
double ow_rt_time_parse(const char *s) {
    int y, mo, d, h, mi, n = 0; double sec;
    if (!s || sscanf(s, "%4d-%2d-%2d%*1[Tt ]%2d:%2d:%n", &y, &mo, &d, &h, &mi, &n) != 5 || !n) return -1;
    const char *p = s + n; char *end;
    if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9') return -1;
    sec = (p[0] - '0') * 10 + (p[1] - '0'); p += 2;
    if (*p == '.') { double f = strtod(p, &end); if (end == p) return -1; sec += f; p = end; }
    int offset = 0;
    if (*p == 'Z' || *p == 'z') p++;
    else if (*p == '+' || *p == '-') {
        int oh, om, used = 0;
        if (sscanf(p + 1, "%2d:%2d%n", &oh, &om, &used) != 2 || used != 5 || oh > 23 || om > 59) return -1;
        offset = (oh * 60 + om) * (*p == '-' ? -60 : 60); p += 6;
    } else return -1;
    if (*p || mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || sec >= 61) return -1;
    struct tm tm = { .tm_year = y - 1900, .tm_mon = mo - 1, .tm_mday = d, .tm_hour = h, .tm_min = mi };
    time_t t = timegm(&tm);
    if (tm.tm_mday != d) return -1; /* 31 February */
    return (double)t - offset + sec;
}

/* ---- process environment, logging, randomness ---- */
void *ow_rt_args(void) {
    struct json_object *out = ow_rt_json(json_object_new_array());
    FILE *f = fopen("/proc/self/cmdline", "rb");
    if (!f) return out;
    char *line = NULL; size_t cap = 0;
    while (getdelim(&line, &cap, 0, f) > 0) json_object_array_add(out, json_object_new_string(line));
    free(line); fclose(f);
    return out;
}
int ow_rt_log(const char *level, const char *message) {
    char when[32]; time_t t = time(NULL); struct tm tm;
    localtime_r(&t, &tm);
    strftime(when, sizeof(when), "%Y/%m/%d %H:%M:%S", &tm);
    flockfile(stderr);
    fprintf(stderr, "%s %s ", when, level ? level : "INFO");
    /* One event per line: untrusted text cannot forge log entries. */
    for (const char *p = message ? message : ""; *p; ++p) {
        if (*p == '\n') fputs("\\n", stderr);
        else if ((unsigned char)*p < 32 || *p == 127) fprintf(stderr, "\\x%02x", (unsigned char)*p);
        else fputc(*p, stderr);
    }
    fputc('\n', stderr);
    funlockfile(stderr);
    return 0;
}
int ow_rt_random(int bound) { /* uniform in [0, bound), -1 on invalid input */
    if (bound <= 0) return -1;
    uint32_t n = (uint32_t)bound, v, min = (uint32_t)(0u - n) % n;
    do { if (RAND_bytes((unsigned char *)&v, sizeof(v)) != 1) return -1; } while (v < min);
    return (int)(v % n);
}

/* ---- files ---- */
static int make_parents(const char *path) {
    char *copy = ow_rt_must(strdup(path));
    int ok = 1;
    for (char *p = copy + 1; *p; ++p) if (*p == '/') {
        *p = 0;
        if (mkdir(copy, 0755) && errno != EEXIST) { ok = 0; break; }
        *p = '/';
    }
    free(copy);
    return ok;
}
int ow_rt_mkdirs(const char *path) {
    if (!path || !*path) return -1;
    struct stat s;
    if (!make_parents(path) || (mkdir(path, 0755) && errno != EEXIST)) return -1;
    return !stat(path, &s) && S_ISDIR(s.st_mode) ? 0 : -1;
}
int ow_rt_exists(const char *path) { struct stat s; return path && !stat(path, &s); }
double ow_rt_file_size(const char *path) { struct stat s; return path && !stat(path, &s) ? (double)s.st_size : -1; }
int ow_rt_remove(const char *path) { return path && !unlink(path) ? 0 : -1; }
int ow_rt_rename(const char *a, const char *b) { return a && b && !rename(a, b) ? 0 : -1; }
void *ow_rt_file_blob(const char *path, int max_bytes) {
    int fd = path ? open(path, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0) return NULL;
    struct ow_blob *b = ow_rt_blob(0);
    char buf[65536]; ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        if (max_bytes > 0 && b->len + (size_t)n > (size_t)max_bytes) { n = -1; break; }
        ow_rt_blob_add(b, buf, (size_t)n);
    }
    close(fd);
    return n < 0 ? NULL : b;
}
/* Readers see the old or the new file, never a truncated one. */
int ow_rt_write_blob(const char *path, void *blob, int mode) {
    struct ow_blob *b = blob;
    if (!path || !b || !make_parents(path)) return -1;
    char *tmp = NULL;
    if (asprintf(&tmp, "%s.tmp.XXXXXX", path) < 0) return -1;
    int fd = mkostemp(tmp, O_CLOEXEC), ok = fd >= 0;
    for (size_t at = 0; ok && at < b->len;) {
        ssize_t n = write(fd, b->data + at, b->len - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) ok = 0; else at += (size_t)n;
    }
    struct stat old;
    if (ok) ok = !fchmod(fd, !stat(path, &old) ? old.st_mode & 0777 : (mode_t)mode) && !fsync(fd);
    if (fd >= 0 && close(fd)) ok = 0;
    if (ok) ok = !rename(tmp, path);
    if (!ok && fd >= 0) unlink(tmp);
    free(tmp);
    return ok ? 0 : -1;
}
static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
/* Sorted names; directories end with "/". Empty when the directory is missing. */
void *ow_rt_list(const char *path) {
    struct json_object *out = ow_rt_json(json_object_new_array());
    DIR *d = path ? opendir(path) : NULL;
    if (!d) return out;
    char **names = NULL; size_t n = 0;
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        struct stat s; char *name = NULL;
        int dir = !fstatat(dirfd(d), e->d_name, &s, 0) && S_ISDIR(s.st_mode);
        if (asprintf(&name, "%s%s", e->d_name, dir ? "/" : "") < 0) ow_rt_must(NULL);
        names = ow_rt_must(realloc(names, (n + 1) * sizeof(*names)));
        names[n++] = name;
    }
    closedir(d);
    if (n) qsort(names, n, sizeof(*names), by_name);
    for (size_t i = 0; i < n; i++) {
        json_object_array_add(out, json_object_new_string(names[i]));
        free(names[i]);
    }
    free(names);
    return out;
}

/* ---- child processes: argv only, never a shell ---- */
/* Where a program is found, as a shell would: in PATH unless the name has a slash. NULL when missing. */
const char *ow_rt_program_find(const char *name) {
    const char *path = getenv("PATH");
    struct stat s;
    if (!name || !*name) return NULL;
    if (strchr(name, '/')) path = "";
    for (const char *at = path ? path : "/usr/bin:/bin"; at;) {
        const char *end = strchr(at, ':');
        char *full = NULL;
        if (asprintf(&full, "%.*s%s%s", (int)(end ? end - at : (long)strlen(at)), at, *at && *at != ':' ? "/" : "", name) < 0) ow_rt_must(NULL);
        if (!stat(full, &s) && S_ISREG(s.st_mode) && !access(full, X_OK)) return ow_rt_text(full);
        free(full);
        at = end ? end + 1 : NULL;
    }
    return NULL;
}
struct proc { pid_t pid; int in, out, errors, status, reaped; };
static void proc_free(struct proc *p) { if (p->in >= 0) close(p->in); if (p->out >= 0) close(p->out); if (p->errors >= 0) close(p->errors); free(p); }
/* stdin: 1 keeps a pipe for ow_rt_proc_write, 0 uses /dev/null. stderr: 0 drops it,
 * 1 merges it into stdout, 2 keeps it for ow_rt_proc_errors. */
void *ow_rt_proc_spawn(void *argv_json, int with_stdin, int merge_stderr) {
    struct json_object *a = argv_json;
    if (!a || !json_object_is_type(a, json_type_array) || !json_object_array_length(a)) return NULL;
    size_t n = json_object_array_length(a);
    char **argv = ow_rt_must(calloc(n + 1, sizeof(*argv)));
    for (size_t i = 0; i < n; i++) argv[i] = (char *)json_object_get_string(json_object_array_get_idx(a, i));
    int out[2] = {-1, -1}, in[2] = {-1, -1}, errors = -1;
    struct proc *p = NULL;
    if ((merge_stderr == 2 && (errors = memfd_create("stderr", MFD_CLOEXEC)) < 0) || pipe2(out, O_CLOEXEC) || (with_stdin && pipe2(in, O_CLOEXEC))) goto done;
    posix_spawn_file_actions_t fa; posix_spawnattr_t at; sigset_t none, defaults; pid_t pid;
    posix_spawn_file_actions_init(&fa);
    if (with_stdin) posix_spawn_file_actions_adddup2(&fa, in[0], 0);
    else posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, out[1], 1);
    if (merge_stderr) posix_spawn_file_actions_adddup2(&fa, merge_stderr == 2 ? errors : 1, 2);
    else posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    sigemptyset(&none); sigemptyset(&defaults); sigaddset(&defaults, SIGPIPE);
    posix_spawnattr_init(&at);
    posix_spawnattr_setsigmask(&at, &none);
    posix_spawnattr_setsigdefault(&at, &defaults);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    int rc = posix_spawnp(&pid, argv[0], &fa, &at, argv, environ);
    posix_spawn_file_actions_destroy(&fa); posix_spawnattr_destroy(&at);
    if (!rc) {
        p = ow_rt_must(calloc(1, sizeof(*p)));
        p->pid = pid; p->out = out[0]; p->in = in[1]; p->errors = errors; out[0] = in[1] = errors = -1;
    }
done:
    if (out[0] >= 0) close(out[0]);
    if (out[1] >= 0) close(out[1]);
    if (in[0] >= 0) close(in[0]);
    if (in[1] >= 0) close(in[1]);
    if (errors >= 0) close(errors);
    free(argv);
    return p;
}
/* Up to max bytes; empty blob at end of output, NULL on timeout. */
void *ow_rt_proc_read(void *h, int max, double timeout_ms) {
    struct proc *p = h;
    if (!p || max <= 0) return NULL;
    struct ow_blob *b = ow_rt_blob((size_t)max);
    struct pollfd f = { p->out, POLLIN, 0 };
    ow_rt_leave();
    int r; do r = poll(&f, 1, timeout_ms < 0 ? -1 : (int)timeout_ms); while (r < 0 && errno == EINTR);
    ssize_t n = 0;
    if (r > 0) do n = read(p->out, b->data, (size_t)max); while (n < 0 && errno == EINTR);
    ow_rt_enter();
    if (r == 0) return NULL;
    b->len = n > 0 ? (size_t)n : 0;
    return b;
}
int ow_rt_proc_write(void *h, void *blob) {
    struct proc *p = h; struct ow_blob *b = blob;
    if (!p || !b || p->in < 0) return -1;
    size_t at = 0;
    ow_rt_leave();
    while (at < b->len) {
        ssize_t n = write(p->in, b->data + at, b->len - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        at += (size_t)n;
    }
    ow_rt_enter();
    return at == b->len ? 0 : -1;
}
int ow_rt_proc_close_stdin(void *h) { struct proc *p = h; if (p && p->in >= 0) { close(p->in); p->in = -1; } return 0; }
int ow_rt_proc_kill(void *h) { struct proc *p = h; return p && !p->reaped ? kill(p->pid, SIGKILL) : -1; }
static int proc_wait(struct proc *p) { /* caller has left the gate */
    int st = 0;
    while (waitpid(p->pid, &st, 0) < 0 && errno == EINTR) {}
    return st;
}
/* What the program wrote to stderr (up to 64 KiB). Waits for it to end, so read its output first. */
const char *ow_rt_proc_errors(void *h) {
    struct proc *p = h;
    if (!p || p->errors < 0) return NULL;
    if (!p->reaped) {
        ow_rt_leave();
        int st = proc_wait(p);
        ow_rt_enter();
        p->status = st; p->reaped = 1;
    }
    char *text = ow_rt_must(malloc(65536));
    ssize_t n = pread(p->errors, text, 65536, 0);
    char *clean = ow_rt_utf8(text, n > 0 ? (size_t)n : 0);
    free(text);
    return ow_rt_text(clean);
}
/* Waits and frees the handle. Exit status, or 128 + signal. */
int ow_rt_proc_close(void *h) {
    struct proc *p = h;
    if (!p) return -1;
    int st = p->status;
    ow_rt_leave();
    if (p->in >= 0) { close(p->in); p->in = -1; }
    if (p->out >= 0) { close(p->out); p->out = -1; }
    if (!p->reaped) st = proc_wait(p);
    ow_rt_enter();
    proc_free(p);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

#define _POSIX_C_SOURCE 200809L
#include <curl/curl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define BF_WORKERS 4
#define BF_QUEUE_CAP 256
#define BF_DONE_CAP 256

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    size_t max_bytes;
    bool overflow;
} Buf;

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    Buf *b = (Buf *)userdata;
    size_t n = size * nmemb;
    if (n == 0) return 0;
    if (b->len + n > b->max_bytes) {
        b->overflow = true;
        return 0;
    }
    if (b->len + n + 1 > b->cap) {
        size_t next = b->cap ? b->cap * 2 : 4096;
        while (next < b->len + n + 1) next *= 2;
        if (next > b->max_bytes + 1) next = b->max_bytes + 1;
        uint8_t *p = (uint8_t *)realloc(b->data, next);
        if (!p) return 0;
        b->data = p;
        b->cap = next;
    }
    memcpy(b->data + b->len, ptr, n);
    b->len += n;
    b->data[b->len] = 0;
    return n;
}

typedef struct {
    uint64_t id;
    uint32_t tag;
    uint32_t method; // 0=GET, 1=POST, 2=DELETE
    char *url;
    char *auth;
    uint8_t *body;
    size_t body_len;
    size_t max_bytes;
    int timeout_sec;
} Job;

typedef struct {
    uint64_t id;
    uint32_t tag;
    int32_t status; // HTTP status, or negative curl/internal error
    uint8_t *data;
    size_t len;
    char err[160];
} Done;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t threads[BF_WORKERS];
    bool running;
    uint64_t next_id;
    uint32_t cancel_gen[16];

    Job queue[BF_QUEUE_CAP];
    size_t q_head;
    size_t q_count;

    Done done[BF_DONE_CAP];
    size_t d_head;
    size_t d_count;
} Pool;

static pthread_once_t g_curl_once = PTHREAD_ONCE_INIT;
static void init_curl_global(void) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

static char *dup_slice(const uint8_t *p, size_t n) {
    char *out = (char *)malloc(n + 1);
    if (!out) return NULL;
    if (n > 0 && p) memcpy(out, p, n);
    out[n] = 0;
    return out;
}

static void free_job(Job *j) {
    free(j->url);
    free(j->auth);
    free(j->body);
    memset(j, 0, sizeof(*j));
}

static void free_done(Done *d) {
    free(d->data);
    memset(d, 0, sizeof(*d));
}

static void run_curl_job(CURL *curl, const Job *j, Done *out) {
    memset(out, 0, sizeof(*out));
    out->id = j->id;
    out->tag = j->tag;

    Buf buf = {0};
    buf.max_bytes = j->max_bytes ? j->max_bytes : (8u * 1024u * 1024u);

    curl_easy_reset(curl);
    curl_easy_setopt(curl, CURLOPT_URL, j->url);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)(j->timeout_sec > 0 ? j->timeout_sec : 20));
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Bloodfin/0.1.0 (Linux aarch64; SteamFrame)");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);

    struct curl_slist *hdrs = NULL;
    if (j->auth && j->auth[0]) {
        hdrs = curl_slist_append(hdrs, j->auth);
    }
    if (j->method == 1) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
        if (j->body && j->body_len > 0) {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, (const char *)j->body);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)j->body_len);
        } else {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, "");
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, 0L);
        }
    } else if (j->method == 2) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
    }
    hdrs = curl_slist_append(hdrs, "Accept: application/json, image/*;q=0.9, */*;q=0.5");
    if (hdrs) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    }

    CURLcode rc = curl_easy_perform(curl);
    if (hdrs) curl_slist_free_all(hdrs);

    if (rc != CURLE_OK) {
        free(buf.data);
        out->status = -(int32_t)rc;
        const char *msg = buf.overflow ? "response exceeded size limit" : curl_easy_strerror(rc);
        strncpy(out->err, msg ? msg : "curl error", sizeof(out->err) - 1);
        return;
    }

    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    out->status = (int32_t)code;
    out->data = buf.data;
    out->len = buf.len;
}

static void *worker_main(void *arg) {
    Pool *pool = (Pool *)arg;
    CURL *curl = curl_easy_init();

    for (;;) {
        Job job;
        pthread_mutex_lock(&pool->mu);
        while (pool->running && pool->q_count == 0) {
            pthread_cond_wait(&pool->cv, &pool->mu);
        }
        if (!pool->running && pool->q_count == 0) {
            pthread_mutex_unlock(&pool->mu);
            break;
        }
        job = pool->queue[pool->q_head];
        pool->q_head = (pool->q_head + 1) % BF_QUEUE_CAP;
        pool->q_count--;
        pthread_mutex_unlock(&pool->mu);

        Done res;
        if (curl) {
            run_curl_job(curl, &job, &res);
        } else {
            memset(&res, 0, sizeof(res));
            res.id = job.id;
            res.tag = job.tag;
            res.status = -1;
            strncpy(res.err, "curl_easy_init failed", sizeof(res.err) - 1);
        }
        free_job(&job);

        pthread_mutex_lock(&pool->mu);
        if (pool->d_count == BF_DONE_CAP) {
            // Drop oldest unread completion if full.
            free_done(&pool->done[pool->d_head]);
            pool->d_head = (pool->d_head + 1) % BF_DONE_CAP;
            pool->d_count--;
        }
        size_t tail = (pool->d_head + pool->d_count) % BF_DONE_CAP;
        pool->done[tail] = res;
        pool->d_count++;
        pthread_mutex_unlock(&pool->mu);
    }

    if (curl) curl_easy_cleanup(curl);
    return NULL;
}

uint64_t bf_http_pool_open(void) {
    pthread_once(&g_curl_once, init_curl_global);
    Pool *pool = (Pool *)calloc(1, sizeof(Pool));
    if (!pool) return 0;
    pthread_mutex_init(&pool->mu, NULL);
    pthread_cond_init(&pool->cv, NULL);
    pool->running = true;
    pool->next_id = 1;
    for (int i = 0; i < BF_WORKERS; i++) {
        pthread_create(&pool->threads[i], NULL, worker_main, pool);
    }
    return (uint64_t)(uintptr_t)pool;
}

void bf_http_pool_close(uint64_t handle) {
    Pool *pool = (Pool *)(uintptr_t)handle;
    if (!pool) return;
    pthread_mutex_lock(&pool->mu);
    pool->running = false;
    for (size_t i = 0; i < pool->q_count; i++) {
        size_t idx = (pool->q_head + i) % BF_QUEUE_CAP;
        free_job(&pool->queue[idx]);
    }
    pool->q_count = 0;
    pthread_cond_broadcast(&pool->cv);
    pthread_mutex_unlock(&pool->mu);

    for (int i = 0; i < BF_WORKERS; i++) {
        pthread_join(pool->threads[i], NULL);
    }
    for (size_t i = 0; i < pool->d_count; i++) {
        size_t idx = (pool->d_head + i) % BF_DONE_CAP;
        free_done(&pool->done[idx]);
    }
    pthread_cond_destroy(&pool->cv);
    pthread_mutex_destroy(&pool->mu);
    free(pool);
}

uint64_t bf_http_submit(
    uint64_t handle,
    uint32_t tag,
    uint32_t method,
    const uint8_t *url, size_t url_len,
    const uint8_t *auth, size_t auth_len,
    const uint8_t *body, size_t body_len,
    uint64_t max_bytes
) {
    Pool *pool = (Pool *)(uintptr_t)handle;
    if (!pool || !url || url_len == 0) return 0;

    Job job;
    memset(&job, 0, sizeof(job));
    job.tag = tag;
    job.method = method;
    job.url = dup_slice(url, url_len);
    job.auth = auth_len > 0 ? dup_slice(auth, auth_len) : NULL;
    if (body && body_len > 0) {
        job.body = (uint8_t *)malloc(body_len);
        if (!job.body) {
            free_job(&job);
            return 0;
        }
        memcpy(job.body, body, body_len);
        job.body_len = body_len;
    }
    job.max_bytes = (size_t)max_bytes;
    job.timeout_sec = 20;

    pthread_mutex_lock(&pool->mu);
    if (!pool->running || pool->q_count >= BF_QUEUE_CAP) {
        pthread_mutex_unlock(&pool->mu);
        free_job(&job);
        return 0;
    }
    uint64_t id = pool->next_id++;
    job.id = id;
    size_t tail = (pool->q_head + pool->q_count) % BF_QUEUE_CAP;
    pool->queue[tail] = job;
    pool->q_count++;
    pthread_cond_signal(&pool->cv);
    pthread_mutex_unlock(&pool->mu);
    return id;
}

typedef struct {
    uint64_t id;
    uint32_t tag;
    int32_t status;
    uint64_t body_len;
    uint64_t err_len;
} BfHttpPeek;

int32_t bf_http_peek_done(uint64_t handle, BfHttpPeek *out) {
    Pool *pool = (Pool *)(uintptr_t)handle;
    if (!pool || !out) return 0;
    pthread_mutex_lock(&pool->mu);
    if (pool->d_count == 0) {
        pthread_mutex_unlock(&pool->mu);
        return 0;
    }
    Done *d = &pool->done[pool->d_head];
    out->id = d->id;
    out->tag = d->tag;
    out->status = d->status;
    out->body_len = (uint64_t)d->len;
    out->err_len = (uint64_t)strlen(d->err);
    pthread_mutex_unlock(&pool->mu);
    return 1;
}

uint64_t bf_http_pop_done(
    uint64_t handle,
    uint8_t *body_out, size_t body_cap,
    uint8_t *err_out, size_t err_cap
) {
    Pool *pool = (Pool *)(uintptr_t)handle;
    if (!pool) return 0;
    pthread_mutex_lock(&pool->mu);
    if (pool->d_count == 0) {
        pthread_mutex_unlock(&pool->mu);
        return 0;
    }
    Done d = pool->done[pool->d_head];
    pool->d_head = (pool->d_head + 1) % BF_DONE_CAP;
    pool->d_count--;
    pthread_mutex_unlock(&pool->mu);

    uint64_t copied = 0;
    if (d.data && d.len > 0 && body_out && body_cap > 0) {
        size_t n = d.len < body_cap ? d.len : body_cap;
        memcpy(body_out, d.data, n);
        copied = (uint64_t)n;
    }
    if (err_out && err_cap > 0) {
        size_t elen = strlen(d.err);
        size_t n = elen < err_cap ? elen : err_cap;
        if (n > 0) memcpy(err_out, d.err, n);
    }
    free_done(&d);
    return copied;
}

uint64_t bf_http_pending_count(uint64_t handle) {
    Pool *pool = (Pool *)(uintptr_t)handle;
    if (!pool) return 0;
    pthread_mutex_lock(&pool->mu);
    uint64_t total = (uint64_t)(pool->q_count + pool->d_count);
    pthread_mutex_unlock(&pool->mu);
    return total;
}

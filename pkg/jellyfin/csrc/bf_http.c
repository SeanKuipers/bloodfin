#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <process.h>
typedef CRITICAL_SECTION bf_mutex_t;
typedef CONDITION_VARIABLE bf_cond_t;
typedef HANDLE bf_thread_t;
#define bf_mutex_init(m)      InitializeCriticalSection(m)
#define bf_mutex_destroy(m)   DeleteCriticalSection(m)
#define bf_mutex_lock(m)      EnterCriticalSection(m)
#define bf_mutex_unlock(m)    LeaveCriticalSection(m)
#define bf_cond_init(c)       InitializeConditionVariable(c)
#define bf_cond_destroy(c)    ((void)(c))
#define bf_cond_wait(c, m)    SleepConditionVariableCS((c), (m), INFINITE)
#define bf_cond_signal(c)     WakeConditionVariable(c)
#define bf_cond_broadcast(c)  WakeAllConditionVariable(c)
#else
#define _POSIX_C_SOURCE 200809L
#include <curl/curl.h>
#include <pthread.h>
typedef pthread_mutex_t bf_mutex_t;
typedef pthread_cond_t bf_cond_t;
typedef pthread_t bf_thread_t;
#define bf_mutex_init(m)      pthread_mutex_init((m), NULL)
#define bf_mutex_destroy(m)   pthread_mutex_destroy(m)
#define bf_mutex_lock(m)      pthread_mutex_lock(m)
#define bf_mutex_unlock(m)    pthread_mutex_unlock(m)
#define bf_cond_init(c)       pthread_cond_init((c), NULL)
#define bf_cond_destroy(c)    pthread_cond_destroy(c)
#define bf_cond_wait(c, m)    pthread_cond_wait((c), (m))
#define bf_cond_signal(c)     pthread_cond_signal(c)
#define bf_cond_broadcast(c)  pthread_cond_broadcast(c)
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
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

static bool buf_append(Buf *b, const void *ptr, size_t n) {
    if (n == 0) return true;
    if (b->len + n > b->max_bytes) {
        b->overflow = true;
        return false;
    }
    if (b->len + n + 1 > b->cap) {
        size_t next = b->cap ? b->cap * 2 : 4096;
        while (next < b->len + n + 1) next *= 2;
        if (next > b->max_bytes + 1) next = b->max_bytes + 1;
        uint8_t *p = (uint8_t *)realloc(b->data, next);
        if (!p) return false;
        b->data = p;
        b->cap = next;
    }
    memcpy(b->data + b->len, ptr, n);
    b->len += n;
    b->data[b->len] = 0;
    return true;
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
    int32_t status; // HTTP status, or negative transport error
    uint8_t *data;
    size_t len;
    char err[160];
} Done;

typedef struct {
    bf_mutex_t mu;
    bf_cond_t cv;
    bf_thread_t threads[BF_WORKERS];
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

#ifdef _WIN32

static WCHAR *utf8_to_wide(const char *s) {
    if (!s) return NULL;
    int need = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (need <= 0) return NULL;
    WCHAR *w = (WCHAR *)malloc((size_t)need * sizeof(WCHAR));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, need) <= 0) {
        free(w);
        return NULL;
    }
    return w;
}

static void run_winhttp_job(HINTERNET hSession, const Job *j, Done *out) {
    memset(out, 0, sizeof(*out));
    out->id = j->id;
    out->tag = j->tag;

    if (!hSession) {
        out->status = -1;
        snprintf(out->err, sizeof(out->err), "WinHttpOpen failed");
        return;
    }

    WCHAR *wurl = utf8_to_wide(j->url);
    if (!wurl) {
        out->status = -2;
        snprintf(out->err, sizeof(out->err), "invalid UTF-8 URL");
        return;
    }

    URL_COMPONENTSW uc;
    memset(&uc, 0, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc) || !uc.lpszHostName || uc.dwHostNameLength == 0) {
        free(wurl);
        out->status = -3;
        snprintf(out->err, sizeof(out->err), "malformed URL");
        return;
    }

    WCHAR *whost = (WCHAR *)malloc(((size_t)uc.dwHostNameLength + 1u) * sizeof(WCHAR));
    size_t path_len = (size_t)uc.dwUrlPathLength + (size_t)uc.dwExtraInfoLength;
    WCHAR *wpath = (WCHAR *)malloc((path_len > 0 ? path_len + 1u : 2u) * sizeof(WCHAR));
    if (!whost || !wpath) {
        free(whost);
        free(wpath);
        free(wurl);
        out->status = -4;
        snprintf(out->err, sizeof(out->err), "out of memory");
        return;
    }
    memcpy(whost, uc.lpszHostName, (size_t)uc.dwHostNameLength * sizeof(WCHAR));
    whost[uc.dwHostNameLength] = 0;

    if (path_len > 0) {
        size_t pos = 0;
        if (uc.lpszUrlPath && uc.dwUrlPathLength > 0) {
            memcpy(wpath + pos, uc.lpszUrlPath, (size_t)uc.dwUrlPathLength * sizeof(WCHAR));
            pos += (size_t)uc.dwUrlPathLength;
        }
        if (uc.lpszExtraInfo && uc.dwExtraInfoLength > 0) {
            memcpy(wpath + pos, uc.lpszExtraInfo, (size_t)uc.dwExtraInfoLength * sizeof(WCHAR));
            pos += (size_t)uc.dwExtraInfoLength;
        }
        wpath[pos] = 0;
    } else {
        wpath[0] = L'/';
        wpath[1] = 0;
    }

    HINTERNET hConnect = WinHttpConnect(hSession, whost, uc.nPort, 0);
    free(whost);
    if (!hConnect) {
        DWORD err = GetLastError();
        free(wpath);
        free(wurl);
        out->status = -(int32_t)(err ? err : 5u);
        snprintf(out->err, sizeof(out->err), "WinHttpConnect failed (%lu)", (unsigned long)err);
        return;
    }

    const WCHAR *wmethod = (j->method == 1u) ? L"POST" : ((j->method == 2u) ? L"DELETE" : L"GET");
    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0u;
    HINTERNET hReq = WinHttpOpenRequest(
        hConnect, wmethod, wpath, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags
    );
    free(wpath);
    free(wurl);
    if (!hReq) {
        DWORD err = GetLastError();
        WinHttpCloseHandle(hConnect);
        out->status = -(int32_t)(err ? err : 6u);
        snprintf(out->err, sizeof(out->err), "WinHttpOpenRequest failed (%lu)", (unsigned long)err);
        return;
    }

    int timeout_ms = (j->timeout_sec > 0 ? j->timeout_sec : 20) * 1000;
    WinHttpSetTimeouts(hReq, 8000, 8000, timeout_ms, timeout_ms);
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));

    if (j->auth && j->auth[0]) {
        WCHAR *wauth = utf8_to_wide(j->auth);
        if (wauth) {
            WinHttpAddRequestHeaders(hReq, wauth, (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
            free(wauth);
        }
    }
    if (j->method == 1u) {
        WinHttpAddRequestHeaders(
            hReq, L"Content-Type: application/json\r\n", (DWORD)-1L,
            WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE
        );
    }
    WinHttpAddRequestHeaders(
        hReq, L"Accept: application/json, image/*;q=0.9, */*;q=0.5\r\n", (DWORD)-1L,
        WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE
    );

    void *send_ptr = (j->method == 1u && j->body && j->body_len > 0) ? (void *)j->body : WINHTTP_NO_REQUEST_DATA;
    DWORD send_len = (j->method == 1u && j->body && j->body_len > 0) ? (DWORD)j->body_len : 0u;
    if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, send_ptr, send_len, send_len, 0)
        || !WinHttpReceiveResponse(hReq, NULL)) {
        DWORD err = GetLastError();
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConnect);
        out->status = -(int32_t)(err ? err : 7u);
        snprintf(out->err, sizeof(out->err), "WinHttp request failed (%lu)", (unsigned long)err);
        return;
    }

    DWORD status = 0;
    DWORD status_sz = sizeof(status);
    WinHttpQueryHeaders(
        hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz, WINHTTP_NO_HEADER_INDEX
    );

    Buf buf = {0};
    buf.max_bytes = j->max_bytes ? j->max_bytes : (8u * 1024u * 1024u);
    bool read_ok = true;
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hReq, &avail)) {
            read_ok = false;
            break;
        }
        if (avail == 0) break;
        uint8_t chunk[16384];
        while (avail > 0) {
            DWORD to_read = avail < sizeof(chunk) ? avail : (DWORD)sizeof(chunk);
            DWORD got = 0;
            if (!WinHttpReadData(hReq, chunk, to_read, &got)) {
                read_ok = false;
                break;
            }
            if (got == 0) {
                avail = 0;
                break;
            }
            if (!buf_append(&buf, chunk, (size_t)got)) {
                read_ok = false;
                break;
            }
            avail -= got;
        }
        if (!read_ok) break;
    }

    DWORD last_err = read_ok ? 0u : GetLastError();
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);

    if (!read_ok) {
        free(buf.data);
        out->status = -(int32_t)(last_err ? last_err : 8u);
        snprintf(
            out->err, sizeof(out->err), "%s",
            buf.overflow ? "response exceeded size limit" : "WinHttp read error"
        );
        return;
    }

    out->status = (int32_t)status;
    out->data = buf.data;
    out->len = buf.len;
}

static unsigned __stdcall worker_main_win(void *arg) {
    Pool *pool = (Pool *)arg;
    HINTERNET hSession = WinHttpOpen(
        L"Bloodfin/0.1.14 (Windows x86_64)",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    );
    if (!hSession) {
        hSession = WinHttpOpen(
            L"Bloodfin/0.1.14 (Windows x86_64)",
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0
        );
    }
    if (hSession) {
        DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_ALL;
        WinHttpSetOption(hSession, WINHTTP_OPTION_DECOMPRESSION, &decomp, sizeof(decomp));
    }

    for (;;) {
        Job job;
        bf_mutex_lock(&pool->mu);
        while (pool->running && pool->q_count == 0) {
            bf_cond_wait(&pool->cv, &pool->mu);
        }
        if (!pool->running && pool->q_count == 0) {
            bf_mutex_unlock(&pool->mu);
            break;
        }
        job = pool->queue[pool->q_head];
        pool->q_head = (pool->q_head + 1) % BF_QUEUE_CAP;
        pool->q_count--;
        bf_mutex_unlock(&pool->mu);

        Done res;
        run_winhttp_job(hSession, &job, &res);
        free_job(&job);

        bf_mutex_lock(&pool->mu);
        if (pool->d_count == BF_DONE_CAP) {
            free_done(&pool->done[pool->d_head]);
            pool->d_head = (pool->d_head + 1) % BF_DONE_CAP;
            pool->d_count--;
        }
        size_t tail = (pool->d_head + pool->d_count) % BF_DONE_CAP;
        pool->done[tail] = res;
        pool->d_count++;
        bf_mutex_unlock(&pool->mu);
    }

    if (hSession) WinHttpCloseHandle(hSession);
    return 0u;
}

#else

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    Buf *b = (Buf *)userdata;
    size_t n = size * nmemb;
    if (n == 0) return 0;
    return buf_append(b, ptr, n) ? n : 0;
}

static pthread_once_t g_curl_once = PTHREAD_ONCE_INIT;
static void init_curl_global(void) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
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
        bf_mutex_lock(&pool->mu);
        while (pool->running && pool->q_count == 0) {
            bf_cond_wait(&pool->cv, &pool->mu);
        }
        if (!pool->running && pool->q_count == 0) {
            bf_mutex_unlock(&pool->mu);
            break;
        }
        job = pool->queue[pool->q_head];
        pool->q_head = (pool->q_head + 1) % BF_QUEUE_CAP;
        pool->q_count--;
        bf_mutex_unlock(&pool->mu);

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

        bf_mutex_lock(&pool->mu);
        if (pool->d_count == BF_DONE_CAP) {
            // Drop oldest unread completion if full.
            free_done(&pool->done[pool->d_head]);
            pool->d_head = (pool->d_head + 1) % BF_DONE_CAP;
            pool->d_count--;
        }
        size_t tail = (pool->d_head + pool->d_count) % BF_DONE_CAP;
        pool->done[tail] = res;
        pool->d_count++;
        bf_mutex_unlock(&pool->mu);
    }

    if (curl) curl_easy_cleanup(curl);
    return NULL;
}

#endif

uint64_t bf_http_pool_open(void) {
#ifndef _WIN32
    pthread_once(&g_curl_once, init_curl_global);
#endif
    Pool *pool = (Pool *)calloc(1, sizeof(Pool));
    if (!pool) return 0;
    bf_mutex_init(&pool->mu);
    bf_cond_init(&pool->cv);
    pool->running = true;
    pool->next_id = 1;
    for (int i = 0; i < BF_WORKERS; i++) {
#ifdef _WIN32
        pool->threads[i] = (HANDLE)_beginthreadex(NULL, 0, worker_main_win, pool, 0, NULL);
#else
        pthread_create(&pool->threads[i], NULL, worker_main, pool);
#endif
    }
    return (uint64_t)(uintptr_t)pool;
}

void bf_http_pool_close(uint64_t handle) {
    Pool *pool = (Pool *)(uintptr_t)handle;
    if (!pool) return;
    bf_mutex_lock(&pool->mu);
    pool->running = false;
    for (size_t i = 0; i < pool->q_count; i++) {
        size_t idx = (pool->q_head + i) % BF_QUEUE_CAP;
        free_job(&pool->queue[idx]);
    }
    pool->q_count = 0;
    bf_cond_broadcast(&pool->cv);
    bf_mutex_unlock(&pool->mu);

    for (int i = 0; i < BF_WORKERS; i++) {
#ifdef _WIN32
        if (pool->threads[i]) {
            WaitForSingleObject(pool->threads[i], INFINITE);
            CloseHandle(pool->threads[i]);
        }
#else
        pthread_join(pool->threads[i], NULL);
#endif
    }
    for (size_t i = 0; i < pool->d_count; i++) {
        size_t idx = (pool->d_head + i) % BF_DONE_CAP;
        free_done(&pool->done[idx]);
    }
    bf_cond_destroy(&pool->cv);
    bf_mutex_destroy(&pool->mu);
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

    bf_mutex_lock(&pool->mu);
    if (!pool->running || pool->q_count >= BF_QUEUE_CAP) {
        bf_mutex_unlock(&pool->mu);
        free_job(&job);
        return 0;
    }
    uint64_t id = pool->next_id++;
    job.id = id;
    size_t tail = (pool->q_head + pool->q_count) % BF_QUEUE_CAP;
    pool->queue[tail] = job;
    pool->q_count++;
    bf_cond_signal(&pool->cv);
    bf_mutex_unlock(&pool->mu);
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
    bf_mutex_lock(&pool->mu);
    if (pool->d_count == 0) {
        bf_mutex_unlock(&pool->mu);
        return 0;
    }
    Done *d = &pool->done[pool->d_head];
    out->id = d->id;
    out->tag = d->tag;
    out->status = d->status;
    out->body_len = (uint64_t)d->len;
    out->err_len = (uint64_t)strlen(d->err);
    bf_mutex_unlock(&pool->mu);
    return 1;
}

uint64_t bf_http_pop_done(
    uint64_t handle,
    uint8_t *body_out, size_t body_cap,
    uint8_t *err_out, size_t err_cap
) {
    Pool *pool = (Pool *)(uintptr_t)handle;
    if (!pool) return 0;
    bf_mutex_lock(&pool->mu);
    if (pool->d_count == 0) {
        bf_mutex_unlock(&pool->mu);
        return 0;
    }
    Done d = pool->done[pool->d_head];
    pool->d_head = (pool->d_head + 1) % BF_DONE_CAP;
    pool->d_count--;
    bf_mutex_unlock(&pool->mu);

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
    bf_mutex_lock(&pool->mu);
    uint64_t total = (uint64_t)(pool->q_count + pool->d_count);
    bf_mutex_unlock(&pool->mu);
    return total;
}

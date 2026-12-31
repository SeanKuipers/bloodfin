#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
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
#define bf_malloc_trim()      ((void)0)
#else
#define _POSIX_C_SOURCE 200809L
#include <malloc.h>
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
#define bf_malloc_trim()      malloc_trim(0)
#endif

#include <locale.h>
#include <mpv/client.h>
#include <mpv/render.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// In-app libmpv playback engine using MPV_RENDER_API_TYPE_SW into a reusable double-buffered
// RGBA8 frame buffer (up to 1280x720 or 1920x1080, aspect-matched to the video stream) on a
// background render thread, uploaded zero-copy straight into Blood's Vulkan external texture.
// Hardware decode (v4l2m2m-copy on Qualcomm iris_decoder), PipeWire audio, and libass subtitles
// run inside libmpv; DRM/KMS is compiled out and vo is locked to libmpv so /dev/dri/card0 is
// never used for modesetting.

#define BF_VIDEO_720_W 1280u
#define BF_VIDEO_720_H 720u
#define BF_VIDEO_1080_W 1920u
#define BF_VIDEO_1080_H 1080u

// Weakly linked into Bloodfin's main binary from vendor/ui so pkg/player unit tests can link
// standalone without vendor/ui.
#ifdef _WIN32
uint64_t bf_player_upload_external_stub(
    uint64_t host, uint64_t slot, const uint8_t *pixels, uint64_t pixels_len,
    uint64_t w, uint64_t h, uint64_t row_bytes, uint64_t order
) {
    (void)host; (void)slot; (void)pixels; (void)pixels_len;
    (void)w; (void)h; (void)row_bytes; (void)order;
    return 0uLL;
}
extern uint64_t blood_ui_upload_external_pixels(
    uint64_t host, uint64_t slot, const uint8_t *pixels, uint64_t pixels_len,
    uint64_t w, uint64_t h, uint64_t row_bytes, uint64_t order
);
#pragma comment(linker, "/alternatename:blood_ui_upload_external_pixels=bf_player_upload_external_stub")
#else
__attribute__((weak)) extern uint64_t blood_ui_upload_external_pixels(
    uint64_t host, uint64_t slot, const uint8_t *pixels, uint64_t pixels_len,
    uint64_t w, uint64_t h, uint64_t row_bytes, uint64_t order
);
#endif

typedef struct {
    mpv_handle *mpv;
    mpv_render_context *render_ctx;

    bf_thread_t render_thread;
    bool thread_running;
    bf_mutex_t render_mu;
    bf_mutex_t mu;
    bf_cond_t cv;
    bool stop_requested;
    bool frame_pending;

    uint8_t *buf[2];
    uint32_t render_w;
    uint32_t render_h;
    size_t render_bytes;
    uint32_t frame_w;
    uint32_t frame_h;
    int front_idx;
    int uploading_idx;
    uint64_t frame_seq;

    bool active;
    bool paused;
    bool muted;
    bool buffering;
    bool eof_reached;
    bool hwdec_active;
    double position_sec;
    double duration_sec;
    double volume;
    double speed;
    double sub_delay;
    double video_aspect;
    double cache_sec;
    double fps;
    int64_t video_w;
    int64_t video_h;
    double video_bitrate;
    double audio_bitrate;
    int64_t aid;
    int64_t sid;
    bool file_loaded;
    char *pending_ext_sub;
    int64_t pending_sid;
} BfPlayer;

typedef struct {
    uint8_t active;
    uint8_t paused;
    uint8_t eof_reached;
    uint8_t hwdec_active;
    uint8_t muted;
    uint8_t buffering;
    uint8_t _pad[2];
    double position_sec;
    double duration_sec;
    float volume;
    float speed;
    float sub_delay;
    int32_t aid;
    int32_t sid;
    float video_aspect;
    uint64_t frame_seq;
    float cache_sec;
    float fps;
    uint32_t video_w;
    uint32_t video_h;
    uint32_t video_bitrate;
    uint32_t audio_bitrate;
} BfPlayerSnapshot;

static void sanitize_dims(uint32_t req_w, uint32_t req_h, uint32_t *out_w, uint32_t *out_h) {
    if (req_w >= 1600u || req_h >= 900u) {
        *out_w = BF_VIDEO_1080_W;
        *out_h = BF_VIDEO_1080_H;
    } else {
        *out_w = BF_VIDEO_720_W;
        *out_h = BF_VIDEO_720_H;
    }
}

static void compute_aspect_dims(uint32_t max_w, uint32_t max_h, double aspect, uint32_t *out_w, uint32_t *out_h) {
    if (!(aspect > 0.5 && aspect < 4.0) || max_w < 16u || max_h < 16u) {
        *out_w = max_w;
        *out_h = max_h;
        return;
    }
    double box_aspect = (double)max_w / (double)max_h;
    uint32_t fw = max_w;
    uint32_t fh = max_h;
    if (aspect >= box_aspect) {
        fh = (uint32_t)((double)max_w / aspect + 0.5);
    } else {
        fw = (uint32_t)((double)max_h * aspect + 0.5);
    }
    fw &= ~1u;
    fh &= ~1u;
    if (fw < 16u) fw = 16u;
    if (fh < 16u) fh = 16u;
    if (fw > max_w) fw = max_w;
    if (fh > max_h) fh = max_h;
    *out_w = fw;
    *out_h = fh;
}

static char *dup_str(const uint8_t *p, size_t n) {
    char *s = (char *)malloc(n + 1);
    if (!s) return NULL;
    if (n > 0 && p) memcpy(s, p, n);
    s[n] = 0;
    return s;
}

static void on_mpv_render_update(void *ctx) {
    BfPlayer *p = (BfPlayer *)ctx;
    if (!p) return;
    bf_mutex_lock(&p->mu);
    p->frame_pending = true;
    bf_cond_signal(&p->cv);
    bf_mutex_unlock(&p->mu);
}

static void *render_thread_main(void *arg) {
    BfPlayer *p = (BfPlayer *)arg;
    for (;;) {
        bf_mutex_lock(&p->mu);
        while (!p->stop_requested && (!p->frame_pending || (1 - p->front_idx) == p->uploading_idx)) {
            bf_cond_wait(&p->cv, &p->mu);
        }
        if (p->stop_requested) {
            bf_mutex_unlock(&p->mu);
            break;
        }
        p->frame_pending = false;
        bf_mutex_unlock(&p->mu);

        bf_mutex_lock(&p->render_mu);
        bf_mutex_lock(&p->mu);
        bool stopping = p->stop_requested;
        int back_idx = 1 - p->front_idx;
        if (back_idx == p->uploading_idx) {
            bf_mutex_unlock(&p->mu);
            bf_mutex_unlock(&p->render_mu);
            continue;
        }
        uint8_t *dst = p->buf[back_idx];
        uint32_t max_w = p->render_w;
        uint32_t max_h = p->render_h;
        double aspect = p->video_aspect;
        mpv_render_context *rctx = p->render_ctx;
        bf_mutex_unlock(&p->mu);

        uint32_t fw = max_w;
        uint32_t fh = max_h;
        compute_aspect_dims(max_w, max_h, aspect, &fw, &fh);

        if (!stopping && rctx && dst && fw > 0 && fh > 0) {
            uint64_t flags = mpv_render_context_update(rctx);
            if (flags & MPV_RENDER_UPDATE_FRAME) {
                int size[2] = { (int)fw, (int)fh };
                size_t stride = (size_t)fw * 4u;
                mpv_render_param rparams[] = {
                    { MPV_RENDER_PARAM_SW_SIZE, size },
                    // Use "rgb0" instead of "rgba" so libmpv composites subtitles directly
                    // without requiring zimg premul/unpremul passes (which fail when mpv is
                    // built without zimg), then restore opaque alpha for Vulkan/D3D12 sampling.
                    { MPV_RENDER_PARAM_SW_FORMAT, (void *)"rgb0" },
                    { MPV_RENDER_PARAM_SW_STRIDE, &stride },
                    { MPV_RENDER_PARAM_SW_POINTER, dst },
                    { MPV_RENDER_PARAM_INVALID, NULL }
                };
                if (mpv_render_context_render(rctx, rparams) == 0) {
                    size_t pixel_count = (size_t)fw * (size_t)fh;
                    for (size_t i = 0; i < pixel_count; i++) {
                        dst[i * 4u + 3u] = 0xFFu;
                    }
                    bf_mutex_lock(&p->mu);
                    if (!p->stop_requested && p->buf[back_idx] == dst) {
                        p->front_idx = back_idx;
                        p->frame_w = fw;
                        p->frame_h = fh;
                        p->frame_seq++;
                    }
                    bf_mutex_unlock(&p->mu);
                }
            }
        }
        bf_mutex_unlock(&p->render_mu);
    }
    return NULL;
}

#ifdef _WIN32
static unsigned __stdcall render_thread_win(void *arg) {
    render_thread_main(arg);
    return 0u;
}
#endif

static void stop_mpv(BfPlayer *p) {
    if (!p) return;
    if (p->render_ctx) {
        mpv_render_context_set_update_callback(p->render_ctx, NULL, NULL);
    }
    if (p->thread_running) {
        bf_mutex_lock(&p->mu);
        p->stop_requested = true;
        bf_cond_broadcast(&p->cv);
        bf_mutex_unlock(&p->mu);
#ifdef _WIN32
        WaitForSingleObject(p->render_thread, INFINITE);
        CloseHandle(p->render_thread);
        p->render_thread = NULL;
#else
        pthread_join(p->render_thread, NULL);
#endif
        p->thread_running = false;
    }
    if (p->render_ctx) {
        mpv_render_context_free(p->render_ctx);
        p->render_ctx = NULL;
    }
    if (p->mpv) {
        mpv_terminate_destroy(p->mpv);
        p->mpv = NULL;
    }
    free(p->buf[0]);
    free(p->buf[1]);
    p->buf[0] = NULL;
    p->buf[1] = NULL;
    p->render_bytes = 0;
    p->frame_w = 0;
    p->frame_h = 0;
    p->uploading_idx = -1;
    p->active = false;
    p->paused = false;
    p->muted = false;
    p->buffering = false;
    p->hwdec_active = false;
    p->frame_pending = false;
    p->stop_requested = false;
    p->speed = 1.0;
    p->sub_delay = 0.0;
    p->video_aspect = 0.0;
    p->cache_sec = 0.0;
    p->fps = 0.0;
    p->video_w = 0;
    p->video_h = 0;
    p->video_bitrate = 0.0;
    p->audio_bitrate = 0.0;
    p->file_loaded = false;
    p->pending_sid = -1;
    free(p->pending_ext_sub);
    p->pending_ext_sub = NULL;
    // Return freed libmpv/FFmpeg heap arenas immediately to the OS kernel.
    bf_malloc_trim();
}

uint64_t bf_player_create(void) {
    setlocale(LC_NUMERIC, "C");
    BfPlayer *p = (BfPlayer *)calloc(1, sizeof(BfPlayer));
    if (!p) return 0;
    bf_mutex_init(&p->render_mu);
    bf_mutex_init(&p->mu);
    bf_cond_init(&p->cv);
    p->render_w = BF_VIDEO_720_W;
    p->render_h = BF_VIDEO_720_H;
    p->uploading_idx = -1;
    p->volume = 100.0;
    p->speed = 1.0;
    p->sub_delay = 0.0;
    p->video_aspect = 0.0;
    p->aid = -1;
    p->sid = -1;
    return (uint64_t)(uintptr_t)p;
}

void bf_player_destroy(uint64_t handle) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p) return;
    stop_mpv(p);
    bf_cond_destroy(&p->cv);
    bf_mutex_destroy(&p->mu);
    bf_mutex_destroy(&p->render_mu);
    free(p);
}

static void apply_cache_options(mpv_handle *m, uint32_t cache_secs, bool is_init) {
    if (cache_secs < 10u) cache_secs = 45u;
    if (cache_secs > 600u) cache_secs = 600u;
    uint32_t max_mib = cache_secs * 2u;
    if (max_mib < 24u) max_mib = 24u;
    if (max_mib > 512u) max_mib = 512u;
    uint32_t back_mib = max_mib / 4u;
    if (back_mib < 8u) back_mib = 8u;
    if (back_mib > 64u) back_mib = 64u;
    char secs_buf[32], max_buf[32], back_buf[32];
    snprintf(secs_buf, sizeof(secs_buf), "%u", cache_secs);
    snprintf(max_buf, sizeof(max_buf), "%uMiB", max_mib);
    snprintf(back_buf, sizeof(back_buf), "%uMiB", back_mib);
    if (is_init) {
        mpv_set_option_string(m, "cache", "yes");
        mpv_set_option_string(m, "cache-secs", secs_buf);
        mpv_set_option_string(m, "demuxer-max-bytes", max_buf);
        mpv_set_option_string(m, "demuxer-max-back-bytes", back_buf);
    } else {
        mpv_set_property_string(m, "cache-secs", secs_buf);
        mpv_set_property_string(m, "demuxer-max-bytes", max_buf);
        mpv_set_property_string(m, "demuxer-max-back-bytes", back_buf);
    }
}

int32_t bf_player_play(
    uint64_t handle,
    const uint8_t *url, size_t url_len,
    const uint8_t *title, size_t title_len,
    const uint8_t *auth_header, size_t auth_len,
    const uint8_t *ext_sub, size_t ext_sub_len,
    double start_sec,
    int64_t aid,
    int64_t sid,
    uint32_t render_w,
    uint32_t render_h,
    uint32_t cache_secs
) {
    (void)title; (void)title_len;
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p || !url || url_len == 0) return -1;

    stop_mpv(p);
    setlocale(LC_NUMERIC, "C");

    uint32_t rw = 0, rh = 0;
    sanitize_dims(render_w, render_h, &rw, &rh);
    size_t bytes = (size_t)rw * (size_t)rh * 4u;

    p->buf[0] = (uint8_t *)calloc(1, bytes);
    p->buf[1] = (uint8_t *)calloc(1, bytes);
    if (!p->buf[0] || !p->buf[1]) {
        stop_mpv(p);
        return -2;
    }
    p->render_w = rw;
    p->render_h = rh;
    p->render_bytes = bytes;
    p->frame_w = rw;
    p->frame_h = rh;
    p->front_idx = 0;
    p->uploading_idx = -1;
    p->position_sec = start_sec > 0.0 ? start_sec : 0.0;
    p->duration_sec = 0.0;
    p->eof_reached = false;
    p->paused = false;
    p->muted = false;
    p->buffering = false;
    p->speed = 1.0;
    p->sub_delay = 0.0;
    p->video_aspect = 0.0;
    p->cache_sec = 0.0;
    p->fps = 0.0;
    p->video_w = 0;
    p->video_h = 0;
    p->video_bitrate = 0.0;
    p->audio_bitrate = 0.0;
    p->aid = aid;
    p->sid = sid;
    p->file_loaded = false;
    p->pending_sid = -1;
    free(p->pending_ext_sub);
    p->pending_ext_sub = (ext_sub && ext_sub_len > 0) ? dup_str(ext_sub, ext_sub_len) : NULL;

    mpv_handle *m = mpv_create();
    if (!m) {
        stop_mpv(p);
        return -3;
    }

    mpv_set_option_string(m, "config", "no");
    mpv_set_option_string(m, "vo", "libmpv");
#ifdef _WIN32
    mpv_set_option_string(m, "hwdec", "auto-copy");
    mpv_set_option_string(m, "hwdec-extra-frames", "2");
    mpv_set_option_string(m, "vd-lavc-dr", "yes");
    mpv_set_option_string(m, "ao", "wasapi");
#else
    mpv_set_option_string(m, "hwdec", "v4l2m2m-copy");
    mpv_set_option_string(m, "hwdec-extra-frames", "2");
    mpv_set_option_string(m, "vd-lavc-dr", "yes");
    mpv_set_option_string(m, "ao", "pipewire,pulse");
#endif
    mpv_set_option_string(m, "keep-open", "no");
    mpv_set_option_string(m, "ytdl", "no");
    mpv_set_option_string(m, "sub-auto", "no");
    mpv_set_option_string(m, "sub-visibility", "yes");
    mpv_set_option_string(m, "sub-ass", "yes");
    mpv_set_option_string(m, "embeddedfonts", "yes");
#ifdef _WIN32
    mpv_set_option_string(m, "sub-font-provider", "auto");
    mpv_set_option_string(m, "sub-font", "Segoe UI");
#else
    mpv_set_option_string(m, "sub-font-provider", "fontconfig");
    mpv_set_option_string(m, "sub-font", "sans-serif");
#endif
    mpv_set_option_string(m, "sub-use-margins", "no");
    mpv_set_option_string(m, "sws-scaler", "fast-bilinear");
    mpv_set_option_string(m, "sws-fast", "yes");
    mpv_set_option_string(m, "vd-lavc-threads", "4");
    apply_cache_options(m, cache_secs, true);

    if (auth_header && auth_len > 0) {
        char *auth_s = dup_str(auth_header, auth_len);
        if (auth_s) {
            mpv_node elem;
            elem.format = MPV_FORMAT_STRING;
            elem.u.string = auth_s;
            mpv_node_list list;
            list.num = 1;
            list.values = &elem;
            list.keys = NULL;
            mpv_node arr;
            arr.format = MPV_FORMAT_NODE_ARRAY;
            arr.u.list = &list;
            mpv_set_option(m, "http-header-fields", MPV_FORMAT_NODE, &arr);
            free(auth_s);
        }
    }

    if (start_sec > 1.0) {
        char start_buf[64];
        snprintf(start_buf, sizeof(start_buf), "%.2f", start_sec);
        mpv_set_option_string(m, "start", start_buf);
    }
    if (aid > 0) {
        char aid_buf[32];
        snprintf(aid_buf, sizeof(aid_buf), "%lld", (long long)aid);
        mpv_set_option_string(m, "aid", aid_buf);
    }
    if (p->pending_ext_sub != NULL) {
        // Defer external sub attachment until MPV_EVENT_FILE_LOADED so mpv never drops sub-add.
        mpv_set_option_string(m, "sid", "no");
    } else if (sid == 0) {
        mpv_set_option_string(m, "sid", "no");
    } else if (sid > 0) {
        char sid_buf[32];
        snprintf(sid_buf, sizeof(sid_buf), "%lld", (long long)sid);
        mpv_set_option_string(m, "sid", sid_buf);
        p->pending_sid = sid;
    }

    int rc = mpv_initialize(m);
    if (rc < 0) {
        mpv_terminate_destroy(m);
        stop_mpv(p);
        return rc;
    }

    mpv_render_param rparams[] = {
        { MPV_RENDER_PARAM_API_TYPE, (void *)MPV_RENDER_API_TYPE_SW },
        { MPV_RENDER_PARAM_INVALID, NULL }
    };
    mpv_render_context *rctx = NULL;
    rc = mpv_render_context_create(&rctx, m, rparams);
    if (rc < 0) {
        mpv_terminate_destroy(m);
        stop_mpv(p);
        return rc;
    }

    p->mpv = m;
    p->render_ctx = rctx;
    p->stop_requested = false;
    p->frame_pending = false;
#ifdef _WIN32
    p->render_thread = (HANDLE)_beginthreadex(NULL, 0, render_thread_win, p, 0, NULL);
    if (!p->render_thread) {
        stop_mpv(p);
        return -4;
    }
#else
    if (pthread_create(&p->render_thread, NULL, render_thread_main, p) != 0) {
        stop_mpv(p);
        return -4;
    }
#endif
    p->thread_running = true;
    mpv_render_context_set_update_callback(rctx, on_mpv_render_update, p);

    mpv_observe_property(m, 1, "time-pos", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m, 2, "duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m, 3, "pause", MPV_FORMAT_FLAG);
    mpv_observe_property(m, 4, "volume", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m, 5, "aid", MPV_FORMAT_INT64);
    mpv_observe_property(m, 6, "sid", MPV_FORMAT_INT64);
    mpv_observe_property(m, 7, "hwdec-current", MPV_FORMAT_STRING);
    mpv_observe_property(m, 8, "mute", MPV_FORMAT_FLAG);
    mpv_observe_property(m, 9, "speed", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m, 10, "sub-delay", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m, 11, "video-params/aspect", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m, 12, "paused-for-cache", MPV_FORMAT_FLAG);
    mpv_observe_property(m, 13, "demuxer-cache-duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m, 14, "estimated-vf-fps", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m, 15, "video-params/w", MPV_FORMAT_INT64);
    mpv_observe_property(m, 16, "video-params/h", MPV_FORMAT_INT64);
    mpv_observe_property(m, 17, "video-bitrate", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m, 18, "audio-bitrate", MPV_FORMAT_DOUBLE);

    char *url_s = dup_str(url, url_len);
    const char *cmd[] = { "loadfile", url_s, "replace", NULL };
    rc = mpv_command_async(m, 0, cmd);
    free(url_s);
    if (rc < 0) {
        stop_mpv(p);
        return rc;
    }

    p->active = true;
    return 0;
}

void bf_player_set_resolution(uint64_t handle, uint32_t req_w, uint32_t req_h) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p) return;
    uint32_t rw = 0, rh = 0;
    sanitize_dims(req_w, req_h, &rw, &rh);
    size_t new_bytes = (size_t)rw * (size_t)rh * 4u;

    bf_mutex_lock(&p->render_mu);
    if (p->render_w == rw && p->render_h == rh) {
        bf_mutex_unlock(&p->render_mu);
        return;
    }
    uint8_t *old0 = NULL;
    uint8_t *old1 = NULL;
    if (p->active) {
        uint8_t *nb0 = (uint8_t *)calloc(1, new_bytes);
        uint8_t *nb1 = (uint8_t *)calloc(1, new_bytes);
        if (!nb0 || !nb1) {
            free(nb0);
            free(nb1);
            bf_mutex_unlock(&p->render_mu);
            return;
        }
        bf_mutex_lock(&p->mu);
        old0 = p->buf[0];
        old1 = p->buf[1];
        p->buf[0] = nb0;
        p->buf[1] = nb1;
        p->render_w = rw;
        p->render_h = rh;
        p->render_bytes = new_bytes;
        p->frame_w = rw;
        p->frame_h = rh;
        p->front_idx = 0;
        p->frame_pending = true;
        bf_cond_signal(&p->cv);
        bf_mutex_unlock(&p->mu);
    } else {
        bf_mutex_lock(&p->mu);
        p->render_w = rw;
        p->render_h = rh;
        bf_mutex_unlock(&p->mu);
    }
    bf_mutex_unlock(&p->render_mu);

    if (old0 || old1) {
        free(old0);
        free(old1);
        bf_malloc_trim();
    }
}

void bf_player_poll(uint64_t handle, BfPlayerSnapshot *out) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    memset(out, 0, sizeof(*out));
    if (!p) return;

    if (p->mpv) {
        for (;;) {
            mpv_event *ev = mpv_wait_event(p->mpv, 0.0);
            if (!ev || ev->event_id == MPV_EVENT_NONE) break;
            if (ev->event_id == MPV_EVENT_SHUTDOWN) {
                stop_mpv(p);
                break;
            } else if (ev->event_id == MPV_EVENT_END_FILE) {
                mpv_event_end_file *ef = (mpv_event_end_file *)ev->data;
                if (ef && ef->reason == MPV_END_FILE_REASON_EOF) {
                    p->eof_reached = true;
                }
                stop_mpv(p);
                break;
            } else if (ev->event_id == MPV_EVENT_FILE_LOADED) {
                p->file_loaded = true;
                if (p->pending_ext_sub) {
                    const char *sub_cmd[] = { "sub-add", p->pending_ext_sub, "select", NULL };
                    mpv_command_async(p->mpv, 0, sub_cmd);
                    mpv_set_property_string(p->mpv, "sub-visibility", "yes");
                    free(p->pending_ext_sub);
                    p->pending_ext_sub = NULL;
                } else if (p->pending_sid > 0) {
                    char buf[32];
                    snprintf(buf, sizeof(buf), "%lld", (long long)p->pending_sid);
                    mpv_set_property_string(p->mpv, "sid", buf);
                    mpv_set_property_string(p->mpv, "sub-visibility", "yes");
                    p->pending_sid = -1;
                }
            } else if (ev->event_id == MPV_EVENT_PROPERTY_CHANGE) {
                mpv_event_property *prop = (mpv_event_property *)ev->data;
                if (!prop) continue;
                if (!prop->data) {
                    if (ev->reply_userdata == 6) p->sid = 0;
                    continue;
                }
                switch (ev->reply_userdata) {
                    case 1:
                        if (prop->format == MPV_FORMAT_DOUBLE) p->position_sec = *(double *)prop->data;
                        break;
                    case 2:
                        if (prop->format == MPV_FORMAT_DOUBLE) p->duration_sec = *(double *)prop->data;
                        break;
                    case 3:
                        if (prop->format == MPV_FORMAT_FLAG) p->paused = (*(int *)prop->data) != 0;
                        break;
                    case 4:
                        if (prop->format == MPV_FORMAT_DOUBLE) p->volume = *(double *)prop->data;
                        break;
                    case 5:
                        if (prop->format == MPV_FORMAT_INT64) p->aid = *(int64_t *)prop->data;
                        break;
                    case 6:
                        if (prop->format == MPV_FORMAT_INT64) p->sid = *(int64_t *)prop->data;
                        break;
                    case 7:
                        if (prop->format == MPV_FORMAT_STRING) {
                            const char *s = *(const char **)prop->data;
                            p->hwdec_active = (s != NULL && s[0] != 0 && strcmp(s, "no") != 0);
                        }
                        break;
                    case 8:
                        if (prop->format == MPV_FORMAT_FLAG) p->muted = (*(int *)prop->data) != 0;
                        break;
                    case 9:
                        if (prop->format == MPV_FORMAT_DOUBLE) p->speed = *(double *)prop->data;
                        break;
                    case 10:
                        if (prop->format == MPV_FORMAT_DOUBLE) p->sub_delay = *(double *)prop->data;
                        break;
                    case 11:
                        if (prop->format == MPV_FORMAT_DOUBLE) {
                            double a = *(double *)prop->data;
                            if (a > 0.5 && a < 4.0) {
                                bf_mutex_lock(&p->mu);
                                p->video_aspect = a;
                                p->frame_pending = true;
                                bf_cond_signal(&p->cv);
                                bf_mutex_unlock(&p->mu);
                            }
                        }
                        break;
                    case 12:
                        if (prop->format == MPV_FORMAT_FLAG) p->buffering = (*(int *)prop->data) != 0;
                        break;
                    case 13:
                        if (prop->format == MPV_FORMAT_DOUBLE) p->cache_sec = *(double *)prop->data;
                        break;
                    case 14:
                        if (prop->format == MPV_FORMAT_DOUBLE) p->fps = *(double *)prop->data;
                        break;
                    case 15:
                        if (prop->format == MPV_FORMAT_INT64) p->video_w = *(int64_t *)prop->data;
                        break;
                    case 16:
                        if (prop->format == MPV_FORMAT_INT64) p->video_h = *(int64_t *)prop->data;
                        break;
                    case 17:
                        if (prop->format == MPV_FORMAT_DOUBLE) p->video_bitrate = *(double *)prop->data;
                        break;
                    case 18:
                        if (prop->format == MPV_FORMAT_DOUBLE) p->audio_bitrate = *(double *)prop->data;
                        break;
                    default:
                        break;
                }
            }
        }
    }

    bf_mutex_lock(&p->mu);
    uint64_t seq = p->frame_seq;
    double aspect = p->video_aspect;
    bf_mutex_unlock(&p->mu);

    out->active = p->active ? 1 : 0;
    out->paused = p->paused ? 1 : 0;
    out->eof_reached = p->eof_reached ? 1 : 0;
    out->hwdec_active = p->hwdec_active ? 1 : 0;
    out->muted = p->muted ? 1 : 0;
    out->buffering = p->buffering ? 1 : 0;
    out->position_sec = p->position_sec;
    out->duration_sec = p->duration_sec;
    out->volume = (float)p->volume;
    out->speed = (float)(p->speed > 0.0 ? p->speed : 1.0);
    out->sub_delay = (float)p->sub_delay;
    out->aid = (int32_t)p->aid;
    out->sid = (int32_t)p->sid;
    out->video_aspect = (float)aspect;
    out->frame_seq = seq;
    out->cache_sec = (float)(p->cache_sec > 0.0 ? p->cache_sec : 0.0);
    out->fps = (float)(p->fps > 0.0 ? p->fps : 0.0);
    out->video_w = p->video_w > 0 ? (uint32_t)p->video_w : 0u;
    out->video_h = p->video_h > 0 ? (uint32_t)p->video_h : 0u;
    out->video_bitrate = p->video_bitrate > 0.0 ? (uint32_t)p->video_bitrate : 0u;
    out->audio_bitrate = p->audio_bitrate > 0.0 ? (uint32_t)p->audio_bitrate : 0u;
}

int32_t bf_player_upload_frame(
    uint64_t handle,
    uint64_t ui_host,
    uint64_t slot,
    uint64_t *last_seq
) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
#ifdef _WIN32
    if (!p || !ui_host || !last_seq) return 0;
#else
    if (!p || !ui_host || !last_seq || !blood_ui_upload_external_pixels) return 0;
#endif

    bf_mutex_lock(&p->mu);
    if (!p->active || !p->buf[p->front_idx] || p->frame_seq == *last_seq || p->frame_w == 0 || p->frame_h == 0) {
        bf_mutex_unlock(&p->mu);
        return 0;
    }
    int idx = p->front_idx;
    const uint8_t *ptr = p->buf[idx];
    uint32_t fw = p->frame_w;
    uint32_t fh = p->frame_h;
    uint64_t seq = p->frame_seq;
    p->uploading_idx = idx;
    bf_mutex_unlock(&p->mu);

    uint64_t bytes = (uint64_t)fw * (uint64_t)fh * 4uLL;
    uint64_t ok = blood_ui_upload_external_pixels(ui_host, slot, ptr, bytes, (uint64_t)fw, (uint64_t)fh, (uint64_t)fw * 4uLL, 0uLL);

    bf_mutex_lock(&p->mu);
    p->uploading_idx = -1;
    bf_cond_broadcast(&p->cv);
    bf_mutex_unlock(&p->mu);

    if (ok == 1uLL) {
        *last_seq = seq;
        return 1;
    }
    return 0;
}

int32_t bf_player_copy_frame(
    uint64_t handle,
    uint64_t *last_seq,
    uint8_t *out, size_t out_cap,
    uint32_t *out_w,
    uint32_t *out_h
) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p || !last_seq || !out) return 0;

    bf_mutex_lock(&p->mu);
    size_t bytes = (size_t)p->frame_w * (size_t)p->frame_h * 4u;
    if (!p->active || !p->buf[p->front_idx] || p->frame_seq == *last_seq || bytes == 0 || out_cap < bytes) {
        bf_mutex_unlock(&p->mu);
        return 0;
    }
    memcpy(out, p->buf[p->front_idx], bytes);
    uint32_t fw = p->frame_w;
    uint32_t fh = p->frame_h;
    *last_seq = p->frame_seq;
    bf_mutex_unlock(&p->mu);

    if (out_w) *out_w = fw;
    if (out_h) *out_h = fh;
    return 1;
}

void bf_player_toggle_pause(uint64_t handle) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p || !p->mpv) return;
    const char *cmd[] = { "cycle", "pause", NULL };
    mpv_command_async(p->mpv, 0, cmd);
}

void bf_player_seek_abs(uint64_t handle, double sec) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p || !p->mpv) return;
    char buf[64];
    snprintf(buf, sizeof(buf), "%.2f", sec < 0.0 ? 0.0 : sec);
    const char *cmd[] = { "seek", buf, "absolute", NULL };
    mpv_command_async(p->mpv, 0, cmd);
}

void bf_player_seek_rel(uint64_t handle, double delta_sec) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p || !p->mpv) return;
    char buf[64];
    snprintf(buf, sizeof(buf), "%.2f", delta_sec);
    const char *cmd[] = { "seek", buf, "relative", NULL };
    mpv_command_async(p->mpv, 0, cmd);
}

void bf_player_cycle_audio(uint64_t handle) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p || !p->mpv) return;
    const char *cmd[] = { "cycle", "audio", NULL };
    mpv_command_async(p->mpv, 0, cmd);
}

void bf_player_cycle_sub(uint64_t handle) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p || !p->mpv) return;
    const char *cmd[] = { "cycle", "sub", NULL };
    mpv_command_async(p->mpv, 0, cmd);
}

void bf_player_set_aid(uint64_t handle, int64_t aid) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p || !p->mpv) return;
    if (aid <= 0) {
        mpv_set_property_string(p->mpv, "aid", "no");
    } else {
        char buf[32];
        snprintf(buf, sizeof(buf), "%lld", (long long)aid);
        mpv_set_property_string(p->mpv, "aid", buf);
    }
}

void bf_player_set_sid(uint64_t handle, int64_t sid) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p || !p->mpv) return;
    free(p->pending_ext_sub);
    p->pending_ext_sub = NULL;
    if (sid <= 0) {
        p->pending_sid = -1;
        mpv_set_property_string(p->mpv, "sid", "no");
        p->sid = 0;
    } else {
        char buf[32];
        snprintf(buf, sizeof(buf), "%lld", (long long)sid);
        if (!p->file_loaded) {
            p->pending_sid = sid;
        }
        mpv_set_property_string(p->mpv, "sid", buf);
        mpv_set_property_string(p->mpv, "sub-visibility", "yes");
    }
    bf_mutex_lock(&p->mu);
    p->frame_pending = true;
    bf_cond_signal(&p->cv);
    bf_mutex_unlock(&p->mu);
}

void bf_player_add_sub(uint64_t handle, const uint8_t *url, size_t url_len) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p || !p->mpv || !url || url_len == 0) return;
    char *sub_s = dup_str(url, url_len);
    if (!sub_s) return;
    p->pending_sid = -1;
    if (!p->file_loaded) {
        free(p->pending_ext_sub);
        p->pending_ext_sub = sub_s;
        return;
    }
    const char *cmd[] = { "sub-add", sub_s, "select", NULL };
    mpv_command_async(p->mpv, 0, cmd);
    mpv_set_property_string(p->mpv, "sub-visibility", "yes");
    free(sub_s);
    bf_mutex_lock(&p->mu);
    p->frame_pending = true;
    bf_cond_signal(&p->cv);
    bf_mutex_unlock(&p->mu);
}

void bf_player_set_speed(uint64_t handle, double speed) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p || !p->mpv) return;
    if (speed < 0.25) speed = 0.25;
    if (speed > 4.0) speed = 4.0;
    mpv_set_property_async(p->mpv, 0, "speed", MPV_FORMAT_DOUBLE, &speed);
}

void bf_player_set_sub_delay(uint64_t handle, double delay_sec) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p || !p->mpv) return;
    if (delay_sec < -60.0) delay_sec = -60.0;
    if (delay_sec > 60.0) delay_sec = 60.0;
    mpv_set_property_async(p->mpv, 0, "sub-delay", MPV_FORMAT_DOUBLE, &delay_sec);
}

void bf_player_toggle_mute(uint64_t handle) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p || !p->mpv) return;
    const char *cmd[] = { "cycle", "mute", NULL };
    mpv_command_async(p->mpv, 0, cmd);
}

void bf_player_adjust_volume(uint64_t handle, double delta) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p || !p->mpv) return;
    double next = p->volume + delta;
    if (next < 0.0) next = 0.0;
    if (next > 130.0) next = 130.0;
    mpv_set_property_async(p->mpv, 0, "volume", MPV_FORMAT_DOUBLE, &next);
}

void bf_player_show_osd(uint64_t handle, const uint8_t *msg, size_t msg_len) {
    (void)handle; (void)msg; (void)msg_len;
}

void bf_player_set_cache_secs(uint64_t handle, uint32_t cache_secs) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p || !p->mpv) return;
    apply_cache_options(p->mpv, cache_secs, false);
}

void bf_player_stop(uint64_t handle) {
    BfPlayer *p = (BfPlayer *)(uintptr_t)handle;
    if (!p) return;
    stop_mpv(p);
}

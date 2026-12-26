#include "bc_engine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <math.h>
#include <dirent.h>
#include <pthread.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/random.h>
#include <linux/uinput.h>

#include <wayland-client.h>
#include <gbm.h>
#include <libdrm/drm_fourcc.h>
#include <va/va.h>
#include <va/va_vpp.h>
#include <va/va_drmcommon.h>
#include "linux-dmabuf-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"

#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libavutil/imgutils.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libswscale/swscale.h>

#include <pulse/simple.h>
#include <pulse/error.h>
#include <opus/opus.h>

#include <rtc/rtc.h>

// ============================================================================
// Internal State & Utilities
// ============================================================================

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000);
}

static void sleep_ms(int ms) {
    if (ms <= 0) return;
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

typedef struct {
    char monitor_name[128];
    int32_t width;
    int32_t height;
    int32_t fps;
    int32_t bitrate_kbps;
    int32_t codec_mode;   // 0=h264, 1=hevc
    int32_t encoder_mode; // 0=auto, 1=vaapi, 2=nvenc, 3=x264
    int32_t damage_only;
    int32_t audio_enabled;
    int32_t audio_bitrate_kbps;
    int32_t input_mode;   // 0=touch, 1=trackpad, 2=view_only
    int32_t zero_copy;    // 1=DMABUF zero-copy, 0=SHM
} BcConfig;

typedef struct {
    pthread_mutex_t lock;
    bool initialized;

    BcConfig cfg;
    char active_encoder[64];
    char vaapi_device[128];

    // WebRTC
    atomic_int pc;
    atomic_int video_track;
    atomic_int audio_track;
    int dc;
    atomic_bool peer_connected;
    atomic_bool video_open;
    atomic_bool audio_open;
    atomic_bool force_keyframe;
    atomic_bool running;
    atomic_uint_fast64_t last_vpp_us, last_send_us, last_queue_us;

    // Offer/Answer gathering sync
    pthread_mutex_t sdp_lock;
    pthread_cond_t sdp_cond;
    bool sdp_ready;
    char local_sdp[65536];

    // Threads
    pthread_t video_thread;
    bool video_thread_started;
    pthread_t audio_thread;
    bool audio_thread_started;
    double stream_start_t;

    // Input (uinput)
    int uinput_fd;
    int wheel_remainder;
    bool hires_wheel;
    char receiver[512];
    double receiver_at;
    uint64_t superseded, repeated;
    int stream_width, stream_height, refresh_mhz;
    atomic_uint_fast64_t pending_input_us;
    double input_frame_ms;
    unsigned input_samples;
    double queue_mean_ms, vpp_mean_ms, work_p95_ms;
    double x, y, w, h;
    double started_at, disconnected_at;

    // Telemetry
    atomic_bool zero_copy_active;
    atomic_uint_fast64_t frames_encoded;
    atomic_uint_fast64_t frames_skipped;
    atomic_uint_fast64_t bytes_sent;
    atomic_uint_fast64_t last_encode_us;
    atomic_uint_fast64_t last_capture_us, last_wait_us, frames_captured;
    double stats_window_start;
    uint64_t stats_window_frames;
    uint64_t stats_window_bytes;
    double measured_fps;
    double measured_mbps;
} BcState;

static BcState g_bc;

// ============================================================================
// DRM Render Node Auto-Detection (Prefer Intel iGPU VA-API for low power!)
// ============================================================================

static void detect_intel_vaapi_device(char *out, size_t cap) {
    out[0] = '\0';
    DIR *dir = opendir("/sys/class/drm");
    if (!dir) {
        snprintf(out, cap, "/dev/dri/renderD128");
        return;
    }
    struct dirent *ent;
    char fallback[128] = "";
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "renderD", 7) != 0) continue;
        char path[256];
        snprintf(path, sizeof(path), "/sys/class/drm/%s/device/vendor", ent->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char vendor[32] = "";
        if (fgets(vendor, sizeof(vendor), f)) {
            if (strncmp(vendor, "0x8086", 6) == 0) {
                // Intel iGPU — ideal for low-power VA-API without waking dGPU!
                snprintf(out, cap, "/dev/dri/%s", ent->d_name);
                fclose(f);
                closedir(dir);
                return;
            } else if (strncmp(vendor, "0x1002", 6) == 0 && fallback[0] == '\0') {
                // AMD GPU
                snprintf(fallback, sizeof(fallback), "/dev/dri/%s", ent->d_name);
            }
        }
        fclose(f);
    }
    closedir(dir);
    if (fallback[0] != '\0') {
        snprintf(out, cap, "%s", fallback);
    } else {
        snprintf(out, cap, "/dev/dri/renderD128");
    }
}

static bool encoder_exists(const char *name) {
    return avcodec_find_encoder_by_name(name) != NULL;
}

int32_t bc_detect_encoders(uint8_t *out_buf, size_t out_cap) {
    if (!out_buf || out_cap < 64) return -1;
    char dev[128];
    detect_intel_vaapi_device(dev, sizeof(dev));

    bool has_vaapi_h264 = encoder_exists("h264_vaapi") && access(dev, R_OK | W_OK) == 0;
    bool has_vaapi_hevc = encoder_exists("hevc_vaapi") && access(dev, R_OK | W_OK) == 0;
    bool has_nvenc_h264 = encoder_exists("h264_nvenc");
    bool has_nvenc_hevc = encoder_exists("hevc_nvenc");
    bool has_x264 = encoder_exists("libx264");

    int n = snprintf((char *)out_buf, out_cap,
        "{\"vaapi_device\":\"%s\",\"vaapi_h264\":%s,\"vaapi_hevc\":%s,"
        "\"nvenc_h264\":%s,\"nvenc_hevc\":%s,\"x264\":%s}",
        dev,
        has_vaapi_h264 ? "true" : "false",
        has_vaapi_hevc ? "true" : "false",
        has_nvenc_h264 ? "true" : "false",
        has_nvenc_hevc ? "true" : "false",
        has_x264 ? "true" : "false"
    );
    if (n < 0 || (size_t)n >= out_cap) return -1;
    return (int32_t)n;
}

// ============================================================================
// Input Injection (/dev/uinput mouse/touch/keyboard)
// ============================================================================

static void uinput_emit(int fd, uint16_t type, uint16_t code, int32_t val) {
    if (fd < 0) return;
    struct input_event ie;
    memset(&ie, 0, sizeof(ie));
    ie.type = type;
    ie.code = code;
    ie.value = val;
    if (write(fd, &ie, sizeof(ie)) == sizeof(ie) && type == EV_SYN) {
        uint_fast64_t empty = 0;
        atomic_compare_exchange_strong(&g_bc.pending_input_us, &empty, now_us());
    }
}

static void uinput_init(void) {
    if (g_bc.uinput_fd >= 0) return;
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;

    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_KEYBIT, BTN_LEFT);
    ioctl(fd, UI_SET_KEYBIT, BTN_RIGHT);
    ioctl(fd, UI_SET_KEYBIT, BTN_MIDDLE);
    for (int k = 1; k < 248; k++) {
        ioctl(fd, UI_SET_KEYBIT, k);
    }
    ioctl(fd, UI_SET_EVBIT, EV_REL);
    if (g_bc.cfg.input_mode == 1) {
        ioctl(fd, UI_SET_RELBIT, REL_X);
        ioctl(fd, UI_SET_RELBIT, REL_Y);
    }
    ioctl(fd, UI_SET_RELBIT, REL_WHEEL);
    g_bc.hires_wheel = ioctl(fd, UI_SET_RELBIT, REL_WHEEL_HI_RES) == 0;
    g_bc.wheel_remainder = 0;
    ioctl(fd, UI_SET_RELBIT, REL_HWHEEL);

    if (g_bc.cfg.input_mode == 0) {
        ioctl(fd, UI_SET_EVBIT, EV_ABS);
        ioctl(fd, UI_SET_ABSBIT, ABS_X);
        ioctl(fd, UI_SET_ABSBIT, ABS_Y);

        struct uinput_abs_setup abs_x = {0};
        abs_x.code = ABS_X;
        abs_x.absinfo.minimum = 0;
        abs_x.absinfo.maximum = 65535;
        if (ioctl(fd, UI_ABS_SETUP, &abs_x) < 0) { close(fd); return; }

        struct uinput_abs_setup abs_y = {0};
        abs_y.code = ABS_Y;
        abs_y.absinfo.minimum = 0;
        abs_y.absinfo.maximum = 65535;
        if (ioctl(fd, UI_ABS_SETUP, &abs_y) < 0) { close(fd); return; }
    }
    struct uinput_setup usetup;
    memset(&usetup, 0, sizeof(usetup));
    usetup.id.bustype = BUS_VIRTUAL;
    usetup.id.vendor = 0x1d6b;
    usetup.id.product = 0xbc01;
    snprintf(usetup.name, UINPUT_MAX_NAME_SIZE, "BloodCast Virtual Input");

    if (ioctl(fd, UI_DEV_SETUP, &usetup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        close(fd);
        return;
    }
    g_bc.uinput_fd = fd;
}

static void uinput_close(void) {
    if (g_bc.uinput_fd >= 0) {
        ioctl(g_bc.uinput_fd, UI_DEV_DESTROY);
        close(g_bc.uinput_fd);
        g_bc.uinput_fd = -1;
    }
}

// Minimal JSON field extractors for ultra-fast DataChannel input parsing
static bool json_get_str(const char *json, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < cap) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return true;
}

static bool json_get_double(const char *json, const char *key, double *out) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    char *end;
    double v = strtod(p, &end);
    if (p == end || !isfinite(v) || fabs(v) > 1000000) return false;
    *out = v;
    return true;
}

static int map_js_key_to_linux(const char *code) {
    if (!code || !code[0]) return 0;
    if (strcmp(code, "Escape") == 0) return KEY_ESC;
    if (strcmp(code, "Enter") == 0) return KEY_ENTER;
    if (strcmp(code, "Backspace") == 0) return KEY_BACKSPACE;
    if (strcmp(code, "Tab") == 0) return KEY_TAB;
    if (strcmp(code, "Space") == 0 || strcmp(code, " ") == 0) return KEY_SPACE;
    if (strcmp(code, "ArrowUp") == 0) return KEY_UP;
    if (strcmp(code, "ArrowDown") == 0) return KEY_DOWN;
    if (strcmp(code, "ArrowLeft") == 0) return KEY_LEFT;
    if (strcmp(code, "ArrowRight") == 0) return KEY_RIGHT;
    if (strcmp(code, "Meta") == 0 || strcmp(code, "Super") == 0) return KEY_LEFTMETA;
    if (strcmp(code, "Control") == 0 || strcmp(code, "Ctrl") == 0) return KEY_LEFTCTRL;
    if (strcmp(code, "Alt") == 0) return KEY_LEFTALT;
    if (strcmp(code, "Shift") == 0) return KEY_LEFTSHIFT;
    if (strlen(code) == 1) {
        char c = code[0];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        static const char map[] = "qwertyuiop[]\0\0asdfghjkl;'`\0\\zxcvbnm,./";
        static const int base = KEY_Q;
        const char *f = memchr(map, c, sizeof(map) - 1);
        if (f) return base + (int)(f - map);
        if (c >= '1' && c <= '9') return KEY_1 + (c - '1');
        if (c == '0') return KEY_0;
        if (c == '-') return KEY_MINUS;
        if (c == '=') return KEY_EQUAL;
    }
    return 0;
}

void bc_input_area(double x, double y, double w, double h) {
    pthread_mutex_lock(&g_bc.lock);
    g_bc.x = x; g_bc.y = y; g_bc.w = w; g_bc.h = h;
    pthread_mutex_unlock(&g_bc.lock);
}

static int32_t inject_locked(const char *event_json) {
    if (!event_json) return -1;
    if (g_bc.cfg.input_mode == 2) return 0; // view_only
    if (g_bc.uinput_fd < 0) uinput_init();
    if (g_bc.uinput_fd < 0) return -1;

    char type[32] = "";
    if (!json_get_str(event_json, "t", type, sizeof(type))) return -1;

    if (!g_bc.cfg.input_mode && g_bc.w <= 0) return -1;
    if (strcmp(type, "rel") == 0) {
        double dx = 0, dy = 0;
        json_get_double(event_json, "dx", &dx);
        json_get_double(event_json, "dy", &dy);
        if ((int)dx != 0) uinput_emit(g_bc.uinput_fd, EV_REL, REL_X, (int32_t)dx);
        if ((int)dy != 0) uinput_emit(g_bc.uinput_fd, EV_REL, REL_Y, (int32_t)dy);
        uinput_emit(g_bc.uinput_fd, EV_SYN, SYN_REPORT, 0);
    } else if (strcmp(type, "abs") == 0) {
        double x = 0, y = 0;
        if (g_bc.cfg.input_mode != 0 || !json_get_double(event_json, "x", &x) ||
            !json_get_double(event_json, "y", &y)) return -1;
        if (x < 0.0) x = 0.0;
        if (x > 1.0) x = 1.0;
        if (y < 0.0) y = 0.0;
        if (y > 1.0) y = 1.0;
        uinput_emit(g_bc.uinput_fd, EV_ABS, ABS_X, (int32_t)((g_bc.x + x * g_bc.w) * 65535.0 + 0.5));
        uinput_emit(g_bc.uinput_fd, EV_ABS, ABS_Y, (int32_t)((g_bc.y + y * g_bc.h) * 65535.0 + 0.5));
        uinput_emit(g_bc.uinput_fd, EV_SYN, SYN_REPORT, 0);
    } else if (strcmp(type, "btn") == 0) {
        double b = 0, d = 0;
        json_get_double(event_json, "b", &b);
        json_get_double(event_json, "d", &d);
        uint16_t code = BTN_LEFT;
        if ((int)b == 2) code = BTN_RIGHT;
        else if ((int)b == 1) code = BTN_MIDDLE;
        uinput_emit(g_bc.uinput_fd, EV_KEY, code, d > 0.5 ? 1 : 0);
        uinput_emit(g_bc.uinput_fd, EV_SYN, SYN_REPORT, 0);
    } else if (strcmp(type, "wheel") == 0) {
        double dy = 0, dx = 0;
        json_get_double(event_json, "dy", &dy);
        json_get_double(event_json, "dx", &dx);
        // v120 units keep sub-notch gestures. Also emit the corresponding
        // legacy detents for consumers without high-resolution wheel support.
        double units;
        if (!json_get_double(event_json, "v120", &units)) units = dy * 120;
        int delta = (int)fmax(-1200, fmin(1200, units));
        if (delta && g_bc.hires_wheel)
            uinput_emit(g_bc.uinput_fd, EV_REL, REL_WHEEL_HI_RES, delta);
        g_bc.wheel_remainder += delta;
        int steps = g_bc.wheel_remainder / 120;
        g_bc.wheel_remainder %= 120;
        if (steps) uinput_emit(g_bc.uinput_fd, EV_REL, REL_WHEEL, steps);
        if ((int)dx != 0) uinput_emit(g_bc.uinput_fd, EV_REL, REL_HWHEEL, (int32_t)dx);
        uinput_emit(g_bc.uinput_fd, EV_SYN, SYN_REPORT, 0);
    } else if (strcmp(type, "key") == 0) {
        char k[32] = "";
        double d = 1;
        json_get_str(event_json, "k", k, sizeof(k));
        json_get_double(event_json, "d", &d);
        int code = map_js_key_to_linux(k);
        if (code > 0) {
            uinput_emit(g_bc.uinput_fd, EV_KEY, (uint16_t)code, d > 0.5 ? 1 : 0);
            uinput_emit(g_bc.uinput_fd, EV_SYN, SYN_REPORT, 0);
        }
    } else if (strcmp(type, "keyframe") == 0) {
        atomic_store(&g_bc.force_keyframe, true);
    }
    return 0;
}

// ============================================================================
// Wayland Screen Capture (ext-image-copy-capture-v1)
// ============================================================================

typedef struct {
    struct wl_output *output;
    uint32_t global_name;
    int refresh_mhz;
    char name[128];
} WlOutputEntry;

#define BC_NUM_BUFS 3

typedef struct {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_shm *shm;
    struct zwp_linux_dmabuf_v1 *dmabuf_mgr;
    struct ext_output_image_capture_source_manager_v1 *source_mgr;
    struct ext_image_copy_capture_manager_v1 *capture_mgr;

    WlOutputEntry outputs[16];
    WlOutputEntry *selected;
    int output_count;

    struct ext_image_capture_source_v1 *source;
    struct ext_image_copy_capture_session_v1 *session;

    uint32_t buf_w;
    uint32_t buf_h;
    uint32_t shm_fmt;
    bool has_shm_fmt;
    bool has_dmabuf_fmt;
    uint32_t dmabuf_fmt;
    bool constraints_done;
    bool session_stopped;

    // Triple-buffered DMABUF Zero-Copy buffers (GPU VRAM — prevents Hyprland overwriting in-use slot!)
    bool use_dmabuf;
    int drm_fd;
    struct gbm_device *gbm;
    struct gbm_bo *bo[BC_NUM_BUFS];
    int dmabuf_fd[BC_NUM_BUFS];
    uint32_t dmabuf_stride[BC_NUM_BUFS];
    uint32_t dmabuf_offset[BC_NUM_BUFS];
    uint64_t dmabuf_mod[BC_NUM_BUFS];

    // Triple-buffered SHM fallback
    int shm_fd[BC_NUM_BUFS];
    void *shm_data[BC_NUM_BUFS];
    size_t shm_size;
    struct wl_shm_pool *shm_pool[BC_NUM_BUFS];
    struct wl_buffer *wl_buf[BC_NUM_BUFS];

    // Async in-flight frame state
    struct ext_image_copy_capture_frame_v1 *pending_frame;
    int capture_idx;
    int encode_idx;
    uint64_t submitted_us, presented_us;
    bool have_frame;
    bool frame_done;
    bool frame_failed;
    bool frame_has_damage;
} WlCapture;

static void wl_output_handle_geometry(void *d, struct wl_output *o, int32_t x, int32_t y,
    int32_t pw, int32_t ph, int32_t sub, const char *make, const char *model, int32_t tr) {
    (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sub; (void)make; (void)model; (void)tr;
}
static void wl_output_handle_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) {
    (void)o; (void)w; (void)h;
    if (f & WL_OUTPUT_MODE_CURRENT) ((WlOutputEntry *)d)->refresh_mhz = r;
}
static void wl_output_handle_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void wl_output_handle_scale(void *d, struct wl_output *o, int32_t s) { (void)d; (void)o; (void)s; }
static void wl_output_handle_name(void *data, struct wl_output *o, const char *name) {
    (void)o;
    WlOutputEntry *entry = (WlOutputEntry *)data;
    if (name) snprintf(entry->name, sizeof(entry->name), "%s", name);
}
static void wl_output_handle_desc(void *d, struct wl_output *o, const char *desc) { (void)d; (void)o; (void)desc; }

static const struct wl_output_listener g_wl_output_listener = {
    .geometry = wl_output_handle_geometry,
    .mode = wl_output_handle_mode,
    .done = wl_output_handle_done,
    .scale = wl_output_handle_scale,
    .name = wl_output_handle_name,
    .description = wl_output_handle_desc,
};

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *iface, uint32_t version) {
    WlCapture *cap = (WlCapture *)data;
    if (strcmp(iface, wl_shm_interface.name) == 0) {
        cap->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0) {
        uint32_t v = version >= 3 ? 3 : version;
        cap->dmabuf_mgr = wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, v);
    } else if (strcmp(iface, ext_output_image_capture_source_manager_v1_interface.name) == 0) {
        cap->source_mgr = wl_registry_bind(reg, name, &ext_output_image_capture_source_manager_v1_interface, 1);
    } else if (strcmp(iface, ext_image_copy_capture_manager_v1_interface.name) == 0) {
        cap->capture_mgr = wl_registry_bind(reg, name, &ext_image_copy_capture_manager_v1_interface, 1);
    } else if (strcmp(iface, wl_output_interface.name) == 0 && cap->output_count < 16) {
        uint32_t v = version >= 4 ? 4 : version;
        WlOutputEntry *e = &cap->outputs[cap->output_count++];
        memset(e, 0, sizeof(*e));
        e->global_name = name;
        e->output = wl_registry_bind(reg, name, &wl_output_interface, v);
        wl_output_add_listener(e->output, &g_wl_output_listener, e);
    }
}
static void registry_global_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }

static const struct wl_registry_listener g_registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static void sess_buffer_size(void *data, struct ext_image_copy_capture_session_v1 *s, uint32_t w, uint32_t h) {
    (void)s;
    WlCapture *cap = (WlCapture *)data;
    if (cap->constraints_done && (w != cap->buf_w || h != cap->buf_h)) {
        cap->session_stopped = true;
        return;
    }
    cap->buf_w = w;
    cap->buf_h = h;
}
static void sess_shm_format(void *data, struct ext_image_copy_capture_session_v1 *s, uint32_t fmt) {
    (void)s;
    WlCapture *cap = (WlCapture *)data;
    if (fmt == WL_SHM_FORMAT_XRGB8888 || fmt == WL_SHM_FORMAT_ARGB8888) {
        cap->shm_fmt = fmt;
        cap->has_shm_fmt = true;
    }
}
static void sess_dmabuf_device(void *d, struct ext_image_copy_capture_session_v1 *s, struct wl_array *dev) {
    (void)d; (void)s; (void)dev;
}
static void sess_dmabuf_format(void *data, struct ext_image_copy_capture_session_v1 *s, uint32_t fmt, struct wl_array *m) {
    (void)s; (void)m;
    WlCapture *cap = (WlCapture *)data;
    if (fmt == DRM_FORMAT_XRGB8888 || fmt == DRM_FORMAT_ARGB8888) {
        if (!cap->has_dmabuf_fmt || fmt == DRM_FORMAT_XRGB8888) {
            cap->dmabuf_fmt = fmt;
            cap->has_dmabuf_fmt = true;
        }
    }
}
static void sess_done(void *data, struct ext_image_copy_capture_session_v1 *s) {
    (void)s;
    ((WlCapture *)data)->constraints_done = true;
}
static void sess_stopped(void *data, struct ext_image_copy_capture_session_v1 *s) {
    (void)s;
    ((WlCapture *)data)->session_stopped = true;
}

static const struct ext_image_copy_capture_session_v1_listener g_session_listener = {
    .buffer_size = sess_buffer_size,
    .shm_format = sess_shm_format,
    .dmabuf_device = sess_dmabuf_device,
    .dmabuf_format = sess_dmabuf_format,
    .done = sess_done,
    .stopped = sess_stopped,
};

static void frame_transform(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t t) { (void)d; (void)f; (void)t; }
static void frame_damage(void *data, struct ext_image_copy_capture_frame_v1 *f, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)f; (void)x; (void)y;
    if (w > 0 && h > 0) ((WlCapture *)data)->frame_has_damage = true;
}
static void frame_pres_time(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t hi, uint32_t lo, uint32_t ns) {
    (void)f;
    ((WlCapture *)d)->presented_us = (((uint64_t)hi << 32) | lo) * 1000000ULL + ns / 1000;
}
static void frame_ready(void *data, struct ext_image_copy_capture_frame_v1 *f) {
    (void)f;
    ((WlCapture *)data)->frame_done = true;
}
static void frame_failed(void *data, struct ext_image_copy_capture_frame_v1 *f, uint32_t reason) {
    (void)f; (void)reason;
    WlCapture *cap = (WlCapture *)data;
    cap->frame_failed = true;
    cap->frame_done = true;
}

static const struct ext_image_copy_capture_frame_v1_listener g_frame_listener = {
    .transform = frame_transform,
    .damage = frame_damage,
    .presentation_time = frame_pres_time,
    .ready = frame_ready,
    .failed = frame_failed,
};

static void wl_capture_free_buffers(WlCapture *cap) {
    if (cap->pending_frame) {
        ext_image_copy_capture_frame_v1_destroy(cap->pending_frame);
        cap->pending_frame = NULL;
    }
    for (int i = 0; i < BC_NUM_BUFS; i++) {
        if (cap->wl_buf[i]) { wl_buffer_destroy(cap->wl_buf[i]); cap->wl_buf[i] = NULL; }
        if (cap->dmabuf_fd[i] >= 0) { close(cap->dmabuf_fd[i]); cap->dmabuf_fd[i] = -1; }
        if (cap->bo[i]) { gbm_bo_destroy(cap->bo[i]); cap->bo[i] = NULL; }
        if (cap->shm_pool[i]) { wl_shm_pool_destroy(cap->shm_pool[i]); cap->shm_pool[i] = NULL; }
        if (cap->shm_data[i] && cap->shm_data[i] != MAP_FAILED) { munmap(cap->shm_data[i], cap->shm_size); cap->shm_data[i] = NULL; }
        if (cap->shm_fd[i] >= 0) { close(cap->shm_fd[i]); cap->shm_fd[i] = -1; }
    }
    if (cap->gbm) { gbm_device_destroy(cap->gbm); cap->gbm = NULL; }
    if (cap->drm_fd >= 0) { close(cap->drm_fd); cap->drm_fd = -1; }
    cap->use_dmabuf = false;
}

static bool wl_capture_alloc_dmabuf(WlCapture *cap, const char *drm_node) {
    if (!cap->dmabuf_mgr || !cap->has_dmabuf_fmt || !drm_node || !drm_node[0]) return false;
    wl_capture_free_buffers(cap);

    cap->drm_fd = open(drm_node, O_RDWR | O_CLOEXEC);
    if (cap->drm_fd < 0) return false;
    cap->gbm = gbm_create_device(cap->drm_fd);
    if (!cap->gbm) { wl_capture_free_buffers(cap); return false; }

    uint32_t fmt = cap->dmabuf_fmt ? cap->dmabuf_fmt : DRM_FORMAT_XRGB8888;
    uint64_t linear_mod = DRM_FORMAT_MOD_LINEAR;
    for (int i = 0; i < BC_NUM_BUFS; i++) {
        cap->bo[i] = gbm_bo_create_with_modifiers(cap->gbm, cap->buf_w, cap->buf_h, fmt, &linear_mod, 1);
        if (!cap->bo[i]) {
            cap->bo[i] = gbm_bo_create(cap->gbm, cap->buf_w, cap->buf_h, fmt,
                                       GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR);
        }
        if (!cap->bo[i]) { wl_capture_free_buffers(cap); return false; }
        cap->dmabuf_fd[i] = gbm_bo_get_fd(cap->bo[i]);
        if (cap->dmabuf_fd[i] < 0) { wl_capture_free_buffers(cap); return false; }
        cap->dmabuf_stride[i] = gbm_bo_get_stride(cap->bo[i]);
        cap->dmabuf_offset[i] = gbm_bo_get_offset(cap->bo[i], 0);
        cap->dmabuf_mod[i] = gbm_bo_get_modifier(cap->bo[i]);
        if (cap->dmabuf_mod[i] == DRM_FORMAT_MOD_INVALID) {
            cap->dmabuf_mod[i] = DRM_FORMAT_MOD_LINEAR;
        }

        struct zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(cap->dmabuf_mgr);
        if (!params) { wl_capture_free_buffers(cap); return false; }
        zwp_linux_buffer_params_v1_add(params, cap->dmabuf_fd[i], 0,
            cap->dmabuf_offset[i], cap->dmabuf_stride[i],
            (uint32_t)(cap->dmabuf_mod[i] >> 32), (uint32_t)(cap->dmabuf_mod[i] & 0xffffffffULL));
        cap->wl_buf[i] = zwp_linux_buffer_params_v1_create_immed(
            params, (int32_t)cap->buf_w, (int32_t)cap->buf_h, fmt, 0);
        zwp_linux_buffer_params_v1_destroy(params);
        if (!cap->wl_buf[i]) { wl_capture_free_buffers(cap); return false; }
    }
    cap->use_dmabuf = true;
    cap->capture_idx = 0;
    cap->encode_idx = 0;
    cap->have_frame = false;
    return true;
}

static bool wl_capture_alloc_shm(WlCapture *cap) {
    wl_capture_free_buffers(cap);
    size_t stride = (size_t)cap->buf_w * 4;
    size_t sz = stride * (size_t)cap->buf_h;
    cap->shm_size = sz;
    for (int i = 0; i < BC_NUM_BUFS; i++) {
        int fd = memfd_create("blood-cast-shm", MFD_CLOEXEC);
        if (fd < 0) { wl_capture_free_buffers(cap); return false; }
        if (ftruncate(fd, (off_t)sz) < 0) { close(fd); wl_capture_free_buffers(cap); return false; }
        void *ptr = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (ptr == MAP_FAILED) { close(fd); wl_capture_free_buffers(cap); return false; }
        cap->shm_fd[i] = fd;
        cap->shm_data[i] = ptr;
        cap->shm_pool[i] = wl_shm_create_pool(cap->shm, fd, (int32_t)sz);
        if (!cap->shm_pool[i]) { wl_capture_free_buffers(cap); return false; }
        cap->wl_buf[i] = wl_shm_pool_create_buffer(cap->shm_pool[i], 0,
            (int32_t)cap->buf_w, (int32_t)cap->buf_h, (int32_t)stride,
            cap->has_shm_fmt ? cap->shm_fmt : WL_SHM_FORMAT_XRGB8888);
        if (!cap->wl_buf[i]) { wl_capture_free_buffers(cap); return false; }
    }
    cap->capture_idx = 0;
    cap->encode_idx = 0;
    cap->have_frame = false;
    return true;
}

static void wl_capture_submit_async(WlCapture *cap) {
    if (cap->pending_frame || cap->session_stopped) return;
    cap->presented_us = 0;
    cap->submitted_us = now_us();
    cap->frame_done = false;
    cap->frame_failed = false;
    cap->frame_has_damage = false;
    struct ext_image_copy_capture_frame_v1 *f = ext_image_copy_capture_session_v1_create_frame(cap->session);
    if (!f) { cap->session_stopped = true; return; }
    ext_image_copy_capture_frame_v1_add_listener(f, &g_frame_listener, cap);
    ext_image_copy_capture_frame_v1_attach_buffer(f, cap->wl_buf[cap->capture_idx]);
    ext_image_copy_capture_frame_v1_damage_buffer(f, 0, 0, (int32_t)cap->buf_w, (int32_t)cap->buf_h);
    ext_image_copy_capture_frame_v1_capture(f);
    wl_display_flush(cap->display);
    cap->pending_frame = f;
}

static bool wl_capture_init(WlCapture *cap, const char *target_monitor, bool prefer_dmabuf) {
    memset(cap, 0, sizeof(*cap));
    cap->drm_fd = -1;
    for (int i = 0; i < BC_NUM_BUFS; i++) {
        cap->dmabuf_fd[i] = -1;
        cap->shm_fd[i] = -1;
    }

    cap->display = wl_display_connect(NULL);
    if (!cap->display) return false;
    cap->registry = wl_display_get_registry(cap->display);
    if (!cap->registry) return false;
    wl_registry_add_listener(cap->registry, &g_registry_listener, cap);
    if (wl_display_roundtrip(cap->display) < 0 || wl_display_roundtrip(cap->display) < 0) return false; // receive wl_output names

    if (!cap->shm || !cap->source_mgr || !cap->capture_mgr || cap->output_count == 0) {
        return false;
    }

    struct wl_output *chosen = NULL;
    for (int i = 0; i < cap->output_count; i++) {
        if (target_monitor && target_monitor[0] && strcmp(cap->outputs[i].name, target_monitor) == 0) {
            cap->selected = &cap->outputs[i];
            chosen = cap->selected->output;
            break;
        }
    }
    if (!chosen) return false;

    cap->source = ext_output_image_capture_source_manager_v1_create_source(cap->source_mgr, chosen);
    if (!cap->source) return false;
    cap->session = ext_image_copy_capture_manager_v1_create_session(
        cap->capture_mgr, cap->source, EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS);
    if (!cap->session) return false;
    ext_image_copy_capture_session_v1_add_listener(cap->session, &g_session_listener, cap);

    double init_deadline = now_sec() + 1.0;
    while (!cap->constraints_done && !cap->session_stopped && atomic_load(&g_bc.running)) {
        while (wl_display_prepare_read(cap->display) != 0) {
            if (wl_display_dispatch_pending(cap->display) < 0) return false;
            if (cap->constraints_done || cap->session_stopped) break;
        }
        if (cap->constraints_done || cap->session_stopped) break;
        wl_display_flush(cap->display);
        double rem = init_deadline - now_sec();
        if (rem <= 0.0) {
            wl_display_cancel_read(cap->display);
            return false;
        }
        struct pollfd pfd = { .fd = wl_display_get_fd(cap->display), .events = POLLIN };
        int pr = poll(&pfd, 1, 100);
        if (pr > 0) {
            if (wl_display_read_events(cap->display) < 0) return false;
            if (wl_display_dispatch_pending(cap->display) < 0) return false;
        } else {
            wl_display_cancel_read(cap->display);
            if (pr < 0 && errno != EINTR) return false;
        }
    }
    if (!cap->constraints_done || cap->session_stopped || !cap->buf_w || !cap->buf_h ||
        cap->buf_w > 16384 || cap->buf_h > 16384) return false;
    bool ok = false;
    if (prefer_dmabuf) {
        ok = wl_capture_alloc_dmabuf(cap, g_bc.vaapi_device);
    }
    if (!ok && cap->has_shm_fmt) {
        ok = wl_capture_alloc_shm(cap);
    }
    if (!ok) return false;
    wl_capture_submit_async(cap);
    return true;
}

static void wl_capture_close(WlCapture *cap) {
    wl_capture_free_buffers(cap);
    if (cap->session) { ext_image_copy_capture_session_v1_destroy(cap->session); cap->session = NULL; }
    if (cap->source) { ext_image_capture_source_v1_destroy(cap->source); cap->source = NULL; }
    if (cap->capture_mgr) { ext_image_copy_capture_manager_v1_destroy(cap->capture_mgr); cap->capture_mgr = NULL; }
    if (cap->source_mgr) { ext_output_image_capture_source_manager_v1_destroy(cap->source_mgr); cap->source_mgr = NULL; }
    if (cap->dmabuf_mgr) { zwp_linux_dmabuf_v1_destroy(cap->dmabuf_mgr); cap->dmabuf_mgr = NULL; }
    for (int i = 0; i < cap->output_count; i++) {
        if (cap->outputs[i].output) wl_output_destroy(cap->outputs[i].output);
    }
    if (cap->shm) { wl_shm_destroy(cap->shm); cap->shm = NULL; }
    if (cap->registry) { wl_registry_destroy(cap->registry); cap->registry = NULL; }
    if (cap->display) { wl_display_disconnect(cap->display); cap->display = NULL; }
}

// Non-blocking poll of Wayland events (waits at most wait_ms).
// Returns false on fatal session error; sets *out_new_frame = true when a new buffer is ready.
static bool wl_capture_poll(WlCapture *cap, int wait_ms, bool *out_new_frame) {
    *out_new_frame = false;
    if (cap->session_stopped) return false;
    if (!cap->pending_frame) wl_capture_submit_async(cap);
    if (!cap->pending_frame) return false;

    while (wl_display_prepare_read(cap->display) != 0) {
        if (wl_display_dispatch_pending(cap->display) < 0) return false;
    }
    wl_display_flush(cap->display);

    struct pollfd pfd = { .fd = wl_display_get_fd(cap->display), .events = POLLIN };
    int pr = poll(&pfd, 1, wait_ms);
    if (pr > 0) {
        if (wl_display_read_events(cap->display) < 0) return false;
        if (wl_display_dispatch_pending(cap->display) < 0) return false;
    } else {
        wl_display_cancel_read(cap->display);
        if (pr < 0 && errno != EINTR) return false;
    }

    if (cap->session_stopped) return false;
    if (cap->frame_done && cap->pending_frame) {
        ext_image_copy_capture_frame_v1_destroy(cap->pending_frame);
        cap->pending_frame = NULL;
        if (cap->frame_failed) return false;
        cap->encode_idx = cap->capture_idx;
        cap->have_frame = true;
        *out_new_frame = true;
    }
    return true;
}

// ============================================================================
// Video Encoder (Intel VA-API -> NVIDIA NVENC -> libx264 ultrafast)
// ============================================================================

typedef struct {
    AVCodecContext *ctx;
    AVBufferRef *hw_device_ctx;
    AVFrame *sw_frame;
    AVFrame *hw_frame;
    AVPacket *pkt;
    struct SwsContext *sws;
    bool is_vaapi;
    int src_w, src_h;
    int dst_w, dst_h;
    int64_t pts;

    // VA-API VPP for DMABUF zero-copy RGBX -> NV12 directly on Intel GPU!
    VADisplay va_dpy;
    VAConfigID vpp_cfg;
    VAContextID vpp_ctx;
    bool vpp_ok;
    VASurfaceID dmabuf_surf[BC_NUM_BUFS];

} BcEncoder;

static void bc_encoder_vpp_clear_surfs(BcEncoder *enc) {
    if (enc->va_dpy) {
        for (int i = 0; i < BC_NUM_BUFS; i++) {
            if (enc->dmabuf_surf[i] != VA_INVALID_SURFACE) {
                vaDestroySurfaces(enc->va_dpy, &enc->dmabuf_surf[i], 1);
            }
            enc->dmabuf_surf[i] = VA_INVALID_SURFACE;
        }
    }
}

static void bc_encoder_close(BcEncoder *enc) {
    bc_encoder_vpp_clear_surfs(enc);
    if (enc->vpp_ok && enc->va_dpy) {
        if (enc->vpp_ctx != VA_INVALID_ID) vaDestroyContext(enc->va_dpy, enc->vpp_ctx);
        if (enc->vpp_cfg != VA_INVALID_ID) vaDestroyConfig(enc->va_dpy, enc->vpp_cfg);
        enc->vpp_ok = false;
    }
    if (enc->sws) { sws_freeContext(enc->sws); enc->sws = NULL; }
    if (enc->pkt) { av_packet_free(&enc->pkt); }
    if (enc->hw_frame) { av_frame_free(&enc->hw_frame); }
    if (enc->sw_frame) { av_frame_free(&enc->sw_frame); }
    if (enc->ctx) { avcodec_free_context(&enc->ctx); }
    if (enc->hw_device_ctx) { av_buffer_unref(&enc->hw_device_ctx); }
}

static void bc_encoder_vpp_init(BcEncoder *enc) {
    for (int i = 0; i < BC_NUM_BUFS; i++) {
        enc->dmabuf_surf[i] = VA_INVALID_SURFACE;
    }
    enc->vpp_cfg = VA_INVALID_ID;
    enc->vpp_ctx = VA_INVALID_ID;
    enc->vpp_ok = false;
    if (!enc->is_vaapi || !enc->hw_device_ctx) return;

    AVHWDeviceContext *dev_ctx = (AVHWDeviceContext *)enc->hw_device_ctx->data;
    AVVAAPIDeviceContext *va_hwctx = (AVVAAPIDeviceContext *)dev_ctx->hwctx;
    enc->va_dpy = va_hwctx->display;
    if (!enc->va_dpy) return;

    if (vaCreateConfig(enc->va_dpy, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &enc->vpp_cfg) != VA_STATUS_SUCCESS) {
        return;
    }
    if (vaCreateContext(enc->va_dpy, enc->vpp_cfg, enc->dst_w, enc->dst_h, VA_PROGRESSIVE, NULL, 0, &enc->vpp_ctx) != VA_STATUS_SUCCESS) {
        vaDestroyConfig(enc->va_dpy, enc->vpp_cfg);
        enc->vpp_cfg = VA_INVALID_ID;
        return;
    }
    enc->vpp_ok = true;
}

static bool bc_encoder_vpp_blit_dmabuf(BcEncoder *enc, int slot, int dmabuf_fd,
                                       int w, int h, uint32_t stride, uint32_t offset,
                                       uint64_t modifier, AVFrame *dst_hw_frame) {
    if (!enc->vpp_ok || slot < 0 || slot >= BC_NUM_BUFS || dmabuf_fd < 0) return false;

    if (enc->dmabuf_surf[slot] == VA_INVALID_SURFACE) {
        VADRMPRIMESurfaceDescriptor desc;
        memset(&desc, 0, sizeof(desc));
        desc.fourcc = VA_FOURCC_BGRX;
        desc.width = (uint32_t)w;
        desc.height = (uint32_t)h;
        desc.num_objects = 1;
        desc.objects[0].fd = dmabuf_fd;
        desc.objects[0].size = stride * (uint32_t)h;
        desc.objects[0].drm_format_modifier = modifier;
        desc.num_layers = 1;
        desc.layers[0].drm_format = DRM_FORMAT_XRGB8888;
        desc.layers[0].num_planes = 1;
        desc.layers[0].object_index[0] = 0;
        desc.layers[0].offset[0] = offset;
        desc.layers[0].pitch[0] = stride;

        VASurfaceAttrib attribs[2];
        memset(attribs, 0, sizeof(attribs));
        attribs[0].type = VASurfaceAttribMemoryType;
        attribs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
        attribs[0].value.type = VAGenericValueTypeInteger;
        attribs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
        attribs[1].type = VASurfaceAttribExternalBufferDescriptor;
        attribs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
        attribs[1].value.type = VAGenericValueTypePointer;
        attribs[1].value.value.p = &desc;

        VASurfaceID surf = VA_INVALID_SURFACE;
        VAStatus cst = vaCreateSurfaces(enc->va_dpy, VA_RT_FORMAT_RGB32, (unsigned int)w, (unsigned int)h,
                                        &surf, 1, attribs, 2);
        if (cst != VA_STATUS_SUCCESS) {
            fprintf(stderr, "[blood-cast] vaCreateSurfaces(DMABUF) failed: %s (mod=0x%llx)\n",
                    vaErrorStr(cst), (unsigned long long)modifier);
            return false;
        }
        enc->dmabuf_surf[slot] = surf;
    }

    VASurfaceID dst_surf = (VASurfaceID)(uintptr_t)dst_hw_frame->data[3];
    VARectangle rect = { .x = 0, .y = 0, .width = (uint16_t)w, .height = (uint16_t)h };

    VAProcPipelineParameterBuffer param;
    memset(&param, 0, sizeof(param));
    param.surface = enc->dmabuf_surf[slot];
    param.surface_region = &rect;
    VARectangle output = {0, 0, enc->dst_w, enc->dst_h};
    param.output_region = &output;
    param.output_color_standard = VAProcColorStandardBT709;
    param.pipeline_flags = VA_PROC_PIPELINE_FAST;

    VABufferID buf_id = VA_INVALID_ID;
    VAStatus bst = vaCreateBuffer(enc->va_dpy, enc->vpp_ctx, VAProcPipelineParameterBufferType,
                                  sizeof(param), 1, &param, &buf_id);
    if (bst != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[blood-cast] vaCreateBuffer(VPP) failed: %s\n", vaErrorStr(bst));
        return false;
    }
    VAStatus st = vaBeginPicture(enc->va_dpy, enc->vpp_ctx, dst_surf);
    if (st == VA_STATUS_SUCCESS) {
        st = vaRenderPicture(enc->va_dpy, enc->vpp_ctx, &buf_id, 1);
        VAStatus end = vaEndPicture(enc->va_dpy, enc->vpp_ctx);
        if (st == VA_STATUS_SUCCESS) st = end;
    }
    vaDestroyBuffer(enc->va_dpy, buf_id);
    // Keep the source slot reserved until GPU reads have completed.
    if (st == VA_STATUS_SUCCESS) st = vaSyncSurface(enc->va_dpy, dst_surf);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[blood-cast] VA VPP blit failed: %s\n", vaErrorStr(st));
        return false;
    }
    return true;
}

static bool bc_encoder_try_open(BcEncoder *enc, const char *codec_name, bool use_vaapi,
                                int src_w, int src_h, int dst_w, int dst_h, int fps, int bitrate_kbps) {
    memset(enc, 0, sizeof(*enc));
    dst_w &= ~1;
    dst_h &= ~1;
    if (dst_w < 64) dst_w = 64;
    if (dst_h < 64) dst_h = 64;

    const AVCodec *codec = avcodec_find_encoder_by_name(codec_name);
    if (!codec) return false;

    enc->ctx = avcodec_alloc_context3(codec);
    if (!enc->ctx) return false;

    int safe_fps = fps > 0 ? fps : 60;
    enc->ctx->width = dst_w;
    enc->ctx->height = dst_h;
    enc->ctx->time_base = (AVRational){1, safe_fps};
    enc->ctx->framerate = (AVRational){safe_fps, 1};
    enc->ctx->bit_rate = (int64_t)bitrate_kbps * 1000;
    enc->ctx->rc_max_rate = (int64_t)bitrate_kbps * 1200;
    // Target 250 ms of VBV at the nominal bitrate.
    enc->ctx->rc_buffer_size = (int)((int64_t)bitrate_kbps * 250);
    if (enc->ctx->rc_buffer_size < 250000) enc->ctx->rc_buffer_size = 250000;
    enc->ctx->gop_size = safe_fps;
    enc->ctx->max_b_frames = 0; // Zero B-frames = zero reorder latency!
    enc->ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    enc->ctx->flags2 |= AV_CODEC_FLAG2_FAST;
    enc->ctx->colorspace = AVCOL_SPC_BT709;
    enc->ctx->color_primaries = AVCOL_PRI_BT709;
    enc->ctx->color_trc = AVCOL_TRC_BT709;
    enc->ctx->color_range = AVCOL_RANGE_MPEG;

    if (use_vaapi) {
        if (av_hwdevice_ctx_create(&enc->hw_device_ctx, AV_HWDEVICE_TYPE_VAAPI,
                                   g_bc.vaapi_device, NULL, 0) < 0) {
            bc_encoder_close(enc);
            return false;
        }
        AVBufferRef *hw_frames_ref = av_hwframe_ctx_alloc(enc->hw_device_ctx);
        if (!hw_frames_ref) { bc_encoder_close(enc); return false; }
        AVHWFramesContext *frames_ctx = (AVHWFramesContext *)(hw_frames_ref->data);
        frames_ctx->format = AV_PIX_FMT_VAAPI;
        frames_ctx->sw_format = AV_PIX_FMT_NV12;
        frames_ctx->width = dst_w;
        frames_ctx->height = dst_h;
        frames_ctx->initial_pool_size = 12;
        if (av_hwframe_ctx_init(hw_frames_ref) < 0) {
            av_buffer_unref(&hw_frames_ref);
            bc_encoder_close(enc);
            return false;
        }
        enc->ctx->pix_fmt = AV_PIX_FMT_VAAPI;
        enc->ctx->hw_frames_ctx = hw_frames_ref;
        enc->is_vaapi = true;
        if (strstr(codec_name, "h264") != NULL) {
            // Level 5.2 is needed above the Level 5.1 macroblock rate.
            enc->ctx->profile = AV_PROFILE_H264_MAIN;
            enc->ctx->level = (int64_t)((dst_w+15)/16) * ((dst_h+15)/16) * safe_fps > 983040 ? 52 : 51;
        }
        av_opt_set(enc->ctx->priv_data, "rc_mode", "VBR", 0);
        av_opt_set(enc->ctx->priv_data, "async_depth", "1", 0);
        av_opt_set(enc->ctx->priv_data, "compression_level", "7", 0); // Fastest Intel VA-API preset for 120 FPS!
    } else if (strstr(codec_name, "nvenc") != NULL) {
        enc->ctx->pix_fmt = AV_PIX_FMT_NV12;
        av_opt_set(enc->ctx->priv_data, "preset", "p1", 0);
        av_opt_set(enc->ctx->priv_data, "tune", "ull", 0);
        av_opt_set(enc->ctx->priv_data, "zerolatency", "1", 0);
        av_opt_set(enc->ctx->priv_data, "delay", "0", 0);
        av_opt_set(enc->ctx->priv_data, "rc", "vbr", 0);
        av_opt_set(enc->ctx->priv_data, "repeat_headers", "1", 0);
    } else {
        enc->ctx->pix_fmt = AV_PIX_FMT_YUV420P;
        av_opt_set(enc->ctx->priv_data, "preset", "ultrafast", 0);
        av_opt_set(enc->ctx->priv_data, "tune", "zerolatency", 0);
        av_opt_set(enc->ctx->priv_data, "repeat-headers", "1", 0);
    }

    if (avcodec_open2(enc->ctx, codec, NULL) < 0) {
        bc_encoder_close(enc);
        return false;
    }

    enc->sw_frame = av_frame_alloc();
    if (!enc->sw_frame) { bc_encoder_close(enc); return false; }
    enc->sw_frame->format = use_vaapi ? AV_PIX_FMT_NV12 : enc->ctx->pix_fmt;
    enc->sw_frame->width = dst_w;
    enc->sw_frame->height = dst_h;
    if (av_frame_get_buffer(enc->sw_frame, 32) < 0) { bc_encoder_close(enc); return false; }

    if (use_vaapi) {
        enc->hw_frame = av_frame_alloc();
    }

    enc->pkt = av_packet_alloc();
    enc->sws = sws_getContext(src_w, src_h, AV_PIX_FMT_BGR0,
                              dst_w, dst_h, (enum AVPixelFormat)enc->sw_frame->format,
                              SWS_BILINEAR, NULL, NULL, NULL);
    if (!enc->pkt || !enc->sws || (use_vaapi && !enc->hw_frame)) { bc_encoder_close(enc); return false; }
    {
        const int *coeffs = sws_getCoefficients(SWS_CS_ITU709);
        sws_setColorspaceDetails(enc->sws, coeffs, 1, coeffs, 0, 0, 1 << 16, 1 << 16);
    }
    enc->src_w = src_w;
    enc->src_h = src_h;
    enc->dst_w = dst_w;
    enc->dst_h = dst_h;
    if (use_vaapi) bc_encoder_vpp_init(enc);
    pthread_mutex_lock(&g_bc.lock);
    snprintf(g_bc.active_encoder, sizeof(g_bc.active_encoder), "%s", codec_name);
    pthread_mutex_unlock(&g_bc.lock);
    return true;
}

static bool bc_encoder_open(BcEncoder *enc, int src_w, int src_h, const BcConfig *cfg) {
    // Always encode at native captured monitor dimensions (1:1 aspect ratio, zero stretching!)
    int dst_w = src_w;
    int dst_h = src_h;
    bool hevc = (cfg->codec_mode == 1);

    if (cfg->encoder_mode == 1 || cfg->encoder_mode == 0) {
        if (bc_encoder_try_open(enc, hevc ? "hevc_vaapi" : "h264_vaapi", true,
                                src_w, src_h, dst_w, dst_h, cfg->fps, cfg->bitrate_kbps)) {
            return true;
        }
    }
    if (cfg->encoder_mode == 2 || cfg->encoder_mode == 0) {
        if (bc_encoder_try_open(enc, hevc ? "hevc_nvenc" : "h264_nvenc", false,
                                src_w, src_h, dst_w, dst_h, cfg->fps, cfg->bitrate_kbps)) {
            return true;
        }
    }
    return bc_encoder_try_open(enc, hevc ? "libx265" : "libx264", false,
                               src_w, src_h, dst_w, dst_h, cfg->fps, cfg->bitrate_kbps);
}

// ============================================================================
// Decoupled Capture Thread + Paced 60 FPS Encode Thread (Sunshine-style!)
// ============================================================================

typedef struct {
    WlCapture cap;
    pthread_mutex_t frame_lock;
    pthread_cond_t available;

    // SHM fallback buffer
    uint8_t *latest_bgra;
    size_t latest_cap;
    // DMABUF zero-copy descriptor
    bool latest_is_dmabuf;
    int latest_slot;
    atomic_int locked_slot;
    uint64_t generation, ready_us;
    int latest_dmabuf_fd;
    uint32_t latest_stride;
    uint32_t latest_offset;
    uint64_t latest_mod;

    int latest_w;
    int refresh_mhz;
    int latest_h;
    uint64_t latest_seq;
    atomic_bool cap_running;
    atomic_bool cap_restart;
    atomic_bool force_shm;
    bool prefer_dmabuf;
    char target_monitor[128];
} CapShared;

static void *capture_thread_fn(void *arg) {
    CapShared *cs = (CapShared *)arg;
    bool cap_ok = false;
    unsigned failures = 0;

    while (atomic_load(&cs->cap_running) && atomic_load(&g_bc.running)) {
        if (atomic_exchange(&cs->cap_restart, false) && cap_ok) {
            pthread_mutex_lock(&cs->frame_lock);
            cs->latest_is_dmabuf = false;
            cs->latest_dmabuf_fd = -1;
            cs->latest_w = 0;
            cs->latest_h = 0;
            pthread_mutex_unlock(&cs->frame_lock);
            wl_capture_close(&cs->cap);
            cap_ok = false;
            sleep_ms(60);
        }
        if (!cap_ok) {
            bool want_dmabuf = cs->prefer_dmabuf && !atomic_load(&cs->force_shm);
            cap_ok = wl_capture_init(&cs->cap, cs->target_monitor, want_dmabuf);
            if (!cap_ok) {
                wl_capture_close(&cs->cap);
                if (++failures >= 30) { g_bc.running = false; break; }
                sleep_ms(100);
                continue;
            }
            pthread_mutex_lock(&cs->frame_lock);
            cs->generation++;
            pthread_mutex_unlock(&cs->frame_lock);
        }

        bool got_new = false;
        if (!wl_capture_poll(&cs->cap, 50, &got_new)) {
            if (++failures >= 3 && cs->cap.use_dmabuf) cs->force_shm = true;
            if (failures >= 30) { g_bc.running = false; break; }
            pthread_mutex_lock(&cs->frame_lock);
            cs->latest_is_dmabuf = false;
            cs->latest_dmabuf_fd = -1;
            cs->latest_w = 0;
            cs->latest_h = 0;
            pthread_mutex_unlock(&cs->frame_lock);
            wl_capture_close(&cs->cap);
            cap_ok = false;
            sleep_ms(60);
            continue;
        }
        if (got_new && cs->cap.have_frame) {
            failures = 0;
            uint64_t t0 = now_us();
            pthread_mutex_lock(&cs->frame_lock);
            if (cs->cap.use_dmabuf) {
                // ZERO-COPY GPU PATH: no memcpy at all!
                int idx = cs->cap.encode_idx;
                cs->latest_is_dmabuf = true;
                cs->latest_slot = idx;
                cs->latest_dmabuf_fd = cs->cap.dmabuf_fd[idx];
                cs->latest_stride = cs->cap.dmabuf_stride[idx];
                cs->latest_offset = cs->cap.dmabuf_offset[idx];
                cs->latest_mod = cs->cap.dmabuf_mod[idx];
                cs->latest_w = (int)cs->cap.buf_w;
                cs->latest_h = (int)cs->cap.buf_h;
                cs->latest_seq++;
            } else {
                size_t sz = (size_t)cs->cap.buf_w * (size_t)cs->cap.buf_h * 4;
                if (sz > cs->latest_cap) {
                    uint8_t *nb = (uint8_t *)realloc(cs->latest_bgra, sz);
                    if (nb) {
                        cs->latest_bgra = nb;
                        cs->latest_cap = sz;
                    }
                }
                if (cs->latest_bgra && sz <= cs->latest_cap) {
                    memcpy(cs->latest_bgra, cs->cap.shm_data[cs->cap.encode_idx], sz);
                    cs->latest_is_dmabuf = false;
                    cs->latest_w = (int)cs->cap.buf_w;
                    cs->latest_h = (int)cs->cap.buf_h;
                    cs->latest_seq++;
                }
            }
            cs->refresh_mhz = cs->cap.selected->refresh_mhz;
            cs->ready_us = t0;
            pthread_cond_signal(&cs->available);
            // Publish and select the next write slot under the same lock as reservation.
            int next = (cs->cap.encode_idx + 1) % BC_NUM_BUFS;
            if (next == atomic_load(&cs->locked_slot)) next = (next + 1) % BC_NUM_BUFS;
            cs->cap.capture_idx = next;
            pthread_mutex_unlock(&cs->frame_lock);
            atomic_fetch_add(&g_bc.frames_captured, 1);
            atomic_store(&g_bc.last_wait_us, t0 - cs->cap.submitted_us);
            uint64_t presented = cs->cap.presented_us;
            atomic_store(&g_bc.last_capture_us, presented && presented <= t0 ? t0 - presented : UINT64_MAX);
            wl_capture_submit_async(&cs->cap);
        }
    }

    if (cap_ok) wl_capture_close(&cs->cap);
    return NULL;
}

static struct timespec shift_ns(struct timespec t, long ns) {
    t.tv_nsec += ns;
    if (t.tv_nsec < 0) { t.tv_sec--; t.tv_nsec += 1000000000L; }
    if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
    return t;
}

// Only repeats consume the extra grace period. A fresh capture can arrive
// early, but never move the next repeat forward and accumulate excess sends.
static struct timespec advance_tick(struct timespec due, struct timespec now, long step_ns) {
    int64_t ahead = (due.tv_sec - now.tv_sec) * 1000000000LL + due.tv_nsec - now.tv_nsec;
    // Bound accumulated phase error if the compositor runs slightly fast.
    if (ahead < 0) ahead = 0;
    if (ahead > step_ns / 2) ahead = step_ns / 2;
    return shift_ns(now, step_ns + (long)ahead);
}

// Measure the oldest pending event up to the first subsequently ready frame.
// This does not imply the application has painted the event yet.
static uint64_t input_to_send(uint64_t ready, uint64_t sent) {
    uint_fast64_t event = atomic_load(&g_bc.pending_input_us);
    if (!event || event > ready || sent < ready) return 0;
    if (!atomic_compare_exchange_strong(&g_bc.pending_input_us, &event, 0)) return 0;
    return sent - event;
}

static int compare_us(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void *video_loop(void *arg) {
    (void)arg;
    CapShared cs;
    memset(&cs, 0, sizeof(cs));
    pthread_mutex_init(&cs.frame_lock, NULL);
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&cs.available, &attr);
    pthread_condattr_destroy(&attr);
    pthread_mutex_lock(&g_bc.lock);
    snprintf(cs.target_monitor, sizeof(cs.target_monitor), "%s", g_bc.cfg.monitor_name);
    cs.prefer_dmabuf = (g_bc.cfg.zero_copy != 0) && (g_bc.cfg.encoder_mode == 0 || g_bc.cfg.encoder_mode == 1);
    pthread_mutex_unlock(&g_bc.lock);
    atomic_init(&cs.locked_slot, -1);
    atomic_store(&cs.cap_running, true);
    atomic_store(&cs.cap_restart, false);
    atomic_store(&cs.force_shm, false);
    atomic_store(&g_bc.zero_copy_active, false);

    pthread_t cap_tid;
    bool cap_started = (pthread_create(&cap_tid, NULL, capture_thread_fn, &cs) == 0);
    if (!cap_started) g_bc.running = false;

    BcEncoder enc;
    memset(&enc, 0, sizeof(enc));
    bool enc_ok = false;
    bool hw_frame_valid = false;
    uint64_t last_encoded_seq = 0;
    uint64_t idle_ticks = 0, generation = 0;
    uint64_t work[256], queue_sum = 0, vpp_sum = 0;
    size_t samples = 0;
    uint64_t repeated = 0, superseded = 0, input_sum = 0;
    unsigned input_samples = 0;
    bool started = false;
    uint8_t *local_bgra = NULL;
    size_t local_cap = 0;
    prctl(PR_SET_TIMERSLACK, 50000L, 0, 0, 0); // 50us timer precision for rock-solid 60/120 FPS
    struct timespec next_tick;
    clock_gettime(CLOCK_MONOTONIC, &next_tick);

    while (atomic_load(&g_bc.running)) {
        if (!atomic_load(&g_bc.video_open)) {
            sleep_ms(10);
            clock_gettime(CLOCK_MONOTONIC, &next_tick);
            continue;
        }

        BcConfig cfg;
        pthread_mutex_lock(&g_bc.lock);
        cfg = g_bc.cfg;
        pthread_mutex_unlock(&g_bc.lock);

        int target_fps = cfg.fps > 0 ? cfg.fps : 60;
        long step_ns = 1000000000L / (long)target_fps;

        // A matched output already paces us. A second free-running clock
        // would introduce a variable wait of up to one refresh. Keep a
        // rate limiter for faster mirrors and outputs of unknown frequency.
        bool idle = idle_ticks >= 2 || !enc_ok;
        struct timespec earliest = shift_ns(next_tick, -step_ns * 2 / 5);
        struct timespec repeat_at = shift_ns(next_tick, idle_ticks == 0 ? step_ns / 2 : 0);
        bool matched = false;
        pthread_mutex_lock(&cs.frame_lock);
        for (;;) {
            bool fresh = cs.latest_seq != last_encoded_seq && cs.latest_w > 0;
            matched = cs.refresh_mhz > 0 && cs.refresh_mhz <= target_fps * 1000 + 500;
            if (fresh && (matched || idle)) break;
            const struct timespec *until = fresh ? &earliest : &repeat_at;
            if (pthread_cond_timedwait(&cs.available, &cs.frame_lock, until) != 0) break;
        }
        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        next_tick = advance_tick(next_tick, now_ts, step_ns);
        int refresh_mhz = cs.refresh_mhz;

        int cur_w = 0, cur_h = 0;
        uint64_t cur_seq = 0;
        bool is_dmabuf = false;
        int d_slot = 0, d_fd = -1;
        uint32_t d_stride = 0, d_offset = 0;
        uint64_t d_mod = 0;
        bool swapped_new = false;

        uint64_t current_generation = cs.generation;
        uint64_t ready_us = cs.ready_us;
        cur_w = cs.latest_w;
        cur_h = cs.latest_h;
        cur_seq = cs.latest_seq;
        is_dmabuf = cs.latest_is_dmabuf;
        if (cur_seq != last_encoded_seq && cur_w > 0 && cur_h > 0) {
            if (is_dmabuf && cs.latest_dmabuf_fd >= 0) {
                d_slot = cs.latest_slot;
                d_fd = dup(cs.latest_dmabuf_fd); // safe dup'd fd cannot be closed mid-import!
                d_stride = cs.latest_stride;
                d_offset = cs.latest_offset;
                d_mod = cs.latest_mod;
                swapped_new = (d_fd >= 0);
                if (swapped_new) atomic_store(&cs.locked_slot, d_slot);
            } else if (!is_dmabuf && cs.latest_bgra) {
                uint8_t *tmp_ptr = local_bgra;
                size_t tmp_cap = local_cap;
                local_bgra = cs.latest_bgra;
                local_cap = cs.latest_cap;
                cs.latest_bgra = tmp_ptr;
                cs.latest_cap = tmp_cap;
                swapped_new = true;
            }
        }
        pthread_mutex_unlock(&cs.frame_lock);

        if (current_generation != generation) {
            if (enc_ok) bc_encoder_vpp_clear_surfs(&enc);
            hw_frame_valid = false;
            generation = current_generation;
        }
        if (cur_w == 0 || cur_h == 0 || (cur_seq != last_encoded_seq && !swapped_new)) {
            if (d_fd >= 0) close(d_fd);
            continue;
        }

        if (!enc_ok && !swapped_new) continue;
        if (!enc_ok || enc.src_w != cur_w || enc.src_h != cur_h) {
            if (enc_ok) { bc_encoder_close(&enc); enc_ok = false; }
            enc_ok = bc_encoder_open(&enc, cur_w, cur_h, &cfg);
            if (!enc_ok) {
                if (d_fd >= 0) close(d_fd);
                atomic_store(&cs.locked_slot, -1);
                sleep_ms(120);
                continue;
            }
            atomic_store(&g_bc.force_keyframe, true);
            hw_frame_valid = false;
            swapped_new = true;
        }

        bool need_kf = atomic_exchange(&g_bc.force_keyframe, false);
        if (enc.pts == 0) need_kf = true;
        if (!swapped_new && !need_kf) {
            idle_ticks++;
            unsigned divisor = target_fps > 30 ? (unsigned)target_fps / 30 : 1;
            if (cfg.damage_only && idle_ticks > (uint64_t)target_fps && idle_ticks % divisor) {
                atomic_fetch_add(&g_bc.frames_skipped, 1);
                continue;
            }
        } else {
            idle_ticks = 0;
        }

        if (started && swapped_new && cur_seq > last_encoded_seq)
            superseded += cur_seq - last_encoded_seq - 1;
        uint64_t t1 = now_us();
        AVFrame *to_encode = enc.sw_frame;

        if (is_dmabuf && enc.is_vaapi && enc.vpp_ok) {
            if (swapped_new || !hw_frame_valid) {

                av_frame_unref(enc.hw_frame);
                bool blit_ok = (d_fd >= 0) &&
                    (av_hwframe_get_buffer(enc.ctx->hw_frames_ctx, enc.hw_frame, 0) >= 0) &&
                    bc_encoder_vpp_blit_dmabuf(&enc, d_slot, d_fd, cur_w, cur_h,
                                               d_stride, d_offset, d_mod, enc.hw_frame);
                atomic_store(&cs.locked_slot, -1);
                if (d_fd >= 0) { close(d_fd); d_fd = -1; }
                if (!blit_ok) {
                    // Seamless automatic fallback to SHM (clear stale DMABUF state first!)
                    pthread_mutex_lock(&cs.frame_lock);
                    cs.latest_is_dmabuf = false;
                    cs.latest_dmabuf_fd = -1;
                    cs.latest_w = 0;
                    cs.latest_h = 0;
                    pthread_mutex_unlock(&cs.frame_lock);
                    last_encoded_seq = cur_seq;
                    atomic_store(&cs.force_shm, true);
                    atomic_store(&cs.cap_restart, true);
                    atomic_store(&g_bc.zero_copy_active, false);
                    bc_encoder_vpp_clear_surfs(&enc);
                    hw_frame_valid = false;
                    continue;
                }
                hw_frame_valid = true;
                last_encoded_seq = cur_seq;
                atomic_store(&g_bc.zero_copy_active, true);
            } else if (d_fd >= 0) {
                close(d_fd);
                d_fd = -1;
            }
            to_encode = enc.hw_frame;
        } else {
            if (d_fd >= 0) { close(d_fd); d_fd = -1; }
            if (is_dmabuf) {
                atomic_store(&cs.locked_slot, -1);
                // Encoder is not VA-API (e.g. NVENC/x264) -> switch capture to SHM
                atomic_store(&cs.force_shm, true);
                atomic_store(&cs.cap_restart, true);
                atomic_store(&g_bc.zero_copy_active, false);
                continue;
            }
            atomic_store(&g_bc.zero_copy_active, false);
            if (swapped_new && local_bgra) {
                const uint8_t *src_slices[1] = { local_bgra };
                int src_stride[1] = { cur_w * 4 };
                if (av_frame_make_writable(enc.sw_frame) < 0) continue;
                sws_scale(enc.sws, src_slices, src_stride, 0, cur_h,
                          enc.sw_frame->data, enc.sw_frame->linesize);
                last_encoded_seq = cur_seq;
            }
            if (enc.is_vaapi && (swapped_new || !hw_frame_valid)) {
                av_frame_unref(enc.hw_frame);
                if (av_hwframe_get_buffer(enc.ctx->hw_frames_ctx, enc.hw_frame, 0) < 0 ||
                    av_hwframe_transfer_data(enc.hw_frame, enc.sw_frame, 0) < 0) {
                    bc_encoder_close(&enc);
                    enc_ok = false;
                    // The consumed SHM pixels are in local_bgra. Wait for fresh pixels.
                    last_encoded_seq = cur_seq;
                    atomic_store(&cs.cap_restart, true);
                    continue;
                }
                hw_frame_valid = true;
            }
            if (enc.is_vaapi) to_encode = enc.hw_frame;
        }

        uint64_t encode_start = now_us();
        if (swapped_new) {
            atomic_store(&g_bc.last_queue_us, t1 - ready_us);
            atomic_store(&g_bc.last_vpp_us, encode_start - t1);
        }
        to_encode->pts = enc.pts++;
        to_encode->pict_type = need_kf ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;

        if (avcodec_send_frame(enc.ctx, to_encode) >= 0) {
            while (avcodec_receive_packet(enc.ctx, enc.pkt) == 0) {
                uint64_t send_start = now_us();
                atomic_store(&g_bc.last_encode_us, send_start - encode_start);
                uint32_t rtp_ts = 0;
                // Timestamp the frame before GPU work. Encoding spikes should
                // not change the video sampling timeline.
                double elapsed_s = t1 / 1000000.0 - g_bc.stream_start_t;
                rtcTransformSecondsToTimestamp(g_bc.video_track, elapsed_s, &rtp_ts);
                rtcSetTrackRtpTimestamp(g_bc.video_track, rtp_ts);
                if (atomic_load(&g_bc.video_open) && g_bc.video_track > 0 &&
                    rtcSendMessage(g_bc.video_track, (const char *)enc.pkt->data, enc.pkt->size) >= 0) {
                    uint64_t sent = now_us();
                    atomic_store(&g_bc.last_send_us, sent - send_start);
                    if (!started) {
                        started = true;
                        g_bc.stats_window_start = sent / 1000000.0;
                        next_tick = shift_ns(now_ts, step_ns);
                    }
                    if (swapped_new) {
                        uint64_t latency = input_to_send(ready_us, sent);
                        if (latency) { input_sum += latency; input_samples++; }
                    }
                    if (!swapped_new) repeated++;
                    else if (g_bc.frames_encoded && samples < sizeof(work) / sizeof(*work)) {
                        work[samples++] = sent - t1;
                        queue_sum += t1 - ready_us;
                        vpp_sum += encode_start - t1;
                    }
                    atomic_fetch_add(&g_bc.frames_encoded, 1);
                    atomic_fetch_add(&g_bc.bytes_sent, (uint64_t)enc.pkt->size);
                    g_bc.stats_window_frames++;
                    g_bc.stats_window_bytes += (uint64_t)enc.pkt->size;
                }
                av_packet_unref(enc.pkt);
            }
        }
        double now = now_sec();
        double dt_win = now - g_bc.stats_window_start;
        if (started && dt_win >= 1.0) {
            qsort(work, samples, sizeof(*work), compare_us);
            pthread_mutex_lock(&g_bc.lock);
            g_bc.stream_width = cur_w;
            g_bc.stream_height = cur_h;
            g_bc.refresh_mhz = refresh_mhz;
            g_bc.input_frame_ms = input_samples ? input_sum / (1000.0 * input_samples) : 0;
            g_bc.input_samples = input_samples;
            input_sum = input_samples = 0;
            g_bc.superseded = superseded;
            g_bc.repeated = repeated;
            g_bc.queue_mean_ms = samples ? queue_sum / (1000.0 * samples) : 0;
            g_bc.vpp_mean_ms = samples ? vpp_sum / (1000.0 * samples) : 0;
            g_bc.work_p95_ms = samples ? work[(95 * samples - 1) / 100] / 1000.0 : 0;
            samples = queue_sum = vpp_sum = 0;
            g_bc.measured_fps = (double)g_bc.stats_window_frames / dt_win;
            g_bc.measured_mbps = ((double)g_bc.stats_window_bytes * 8.0) / (dt_win * 1000000.0);
            pthread_mutex_unlock(&g_bc.lock);
            g_bc.stats_window_frames = 0;
            g_bc.stats_window_bytes = 0;
            g_bc.stats_window_start = now;
        }
    }

    atomic_store(&cs.cap_running, false);
    if (cap_started) pthread_join(cap_tid, NULL);
    free(cs.latest_bgra);
    free(local_bgra);
    pthread_cond_destroy(&cs.available);
    pthread_mutex_destroy(&cs.frame_lock);
    if (enc_ok) bc_encoder_close(&enc);
    return NULL;
}

// ============================================================================
// Audio Capture (PipeWire/Pulse -> Opus -> WebRTC)
// ============================================================================

static void *audio_loop(void *arg) {
    (void)arg;
    const int sample_rate = 48000;
    const int channels = 2;
    const int frame_samples = 960; // 20 ms at 48 kHz

    pa_sample_spec ss = {
        .format = PA_SAMPLE_S16LE,
        .rate = (uint32_t)sample_rate,
        .channels = (uint8_t)channels,
    };

    int opus_err = 0;
    OpusEncoder *opus = opus_encoder_create(sample_rate, channels, OPUS_APPLICATION_AUDIO, &opus_err);
    if (!opus) return NULL;
    opus_encoder_ctl(opus, OPUS_SET_BITRATE(g_bc.cfg.audio_bitrate_kbps > 0 ? g_bc.cfg.audio_bitrate_kbps * 1000 : 128000));

    int pa_err = 0;
    pa_simple *pa = pa_simple_new(NULL, "BloodCast", PA_STREAM_RECORD, "@DEFAULT_MONITOR@",
                                  "Desktop Audio", &ss, NULL, NULL, &pa_err);
    if (!pa) {
        opus_encoder_destroy(opus);
        return NULL;
    }

    int16_t pcm[960 * 2];
    unsigned char opus_out[4000];

    while (atomic_load(&g_bc.running)) {
        if (!atomic_load(&g_bc.audio_open) || !g_bc.cfg.audio_enabled) {
            sleep_ms(30);
            continue;
        }
        if (pa_simple_read(pa, pcm, sizeof(pcm), &pa_err) < 0) {
            sleep_ms(50);
            continue;
        }
        int nb = opus_encode(opus, pcm, frame_samples, opus_out, sizeof(opus_out));
        if (nb > 0 && atomic_load(&g_bc.audio_open) && g_bc.audio_track > 0) {
            uint32_t ts_now = 0;
            rtcTransformSecondsToTimestamp(g_bc.audio_track, now_sec() - g_bc.stream_start_t, &ts_now);
            rtcSetTrackRtpTimestamp(g_bc.audio_track, ts_now);
            rtcSendMessage(g_bc.audio_track, (const char *)opus_out, nb);
        }
    }

    pa_simple_free(pa);
    opus_encoder_destroy(opus);
    return NULL;
}

// ============================================================================
// WebRTC Callbacks (libdatachannel)
// ============================================================================

static void on_state_change(int pc, rtcState state, void *ptr) {
    (void)ptr;
    pthread_mutex_lock(&g_bc.lock);
    if (pc != g_bc.pc) { pthread_mutex_unlock(&g_bc.lock); return; }
    if (state == RTC_CONNECTED && g_bc.running) {
        atomic_store(&g_bc.peer_connected, true);
    } else if (state == RTC_DISCONNECTED || state == RTC_FAILED || state == RTC_CLOSED) {
        atomic_store(&g_bc.peer_connected, false);
        atomic_store(&g_bc.video_open, false);
        atomic_store(&g_bc.audio_open, false);
        if (g_bc.running) g_bc.disconnected_at = now_sec();
        atomic_store(&g_bc.running, false);
        uinput_close();
    }
    pthread_mutex_unlock(&g_bc.lock);
}

static void on_gathering_state_change(int pc, rtcGatheringState state, void *ptr) {
    (void)ptr;
    if (state == RTC_GATHERING_COMPLETE) {
        pthread_mutex_lock(&g_bc.sdp_lock);
        if (pc == g_bc.pc)
            g_bc.sdp_ready = rtcGetLocalDescription(pc, g_bc.local_sdp, sizeof(g_bc.local_sdp)) > 0;
        pthread_cond_signal(&g_bc.sdp_cond);
        pthread_mutex_unlock(&g_bc.sdp_lock);
    }
}

static void on_video_open(int tr, void *ptr) {
    (void)ptr;
    pthread_mutex_lock(&g_bc.lock);
    if (tr == g_bc.video_track && g_bc.running) {
        g_bc.video_open = true;
        g_bc.force_keyframe = true;
    }
    pthread_mutex_unlock(&g_bc.lock);
}

static void on_audio_open(int tr, void *ptr) {
    (void)ptr;
    pthread_mutex_lock(&g_bc.lock);
    if (tr == g_bc.audio_track && g_bc.running) g_bc.audio_open = true;
    pthread_mutex_unlock(&g_bc.lock);
}

static void on_pli(int tr, void *ptr) {
    (void)ptr;
    pthread_mutex_lock(&g_bc.lock);
    if (tr == g_bc.video_track) g_bc.force_keyframe = true;
    pthread_mutex_unlock(&g_bc.lock);
}

int32_t bc_inject_input(const char *event_json) {
    pthread_mutex_lock(&g_bc.lock);
    int rc = inject_locked(event_json);
    pthread_mutex_unlock(&g_bc.lock);
    return rc;
}

// Only retain numeric receiver metrics. Never embed raw channel data in JSON.
static void receiver_report(const char *json) {
    static const char *fields[] = {"fps", "buffer_ms", "decode_ms", "rtt_ms",
        "decoded", "dropped", "lost", "nack", "pli", "jitter_ms", "buffer_target_ms", "buffer_min_ms"};
    char tmp[sizeof(g_bc.receiver)] = "{";
    size_t used = 1;
    for (size_t i = 0; i < sizeof(fields)/sizeof(*fields); ++i) {
        double value;
        if (!json_get_double(json, fields[i], &value)) continue;
        int n = snprintf(tmp + used, sizeof(tmp) - used, "%s\"%s\":%.2f",
                         used > 1 ? "," : "", fields[i], value);
        if (n < 0 || (size_t)n >= sizeof(tmp) - used - 1) return;
        used += n;
    }
    tmp[used++] = '}';
    tmp[used] = 0;
    memcpy(g_bc.receiver, tmp, used + 1);
    g_bc.receiver_at = now_sec();
}

static void on_dc_message(int dc, const char *message, int size, void *ptr) {
    (void)ptr;
    if (size >= 0 || !message) return;
    bool ping = !strncmp(message, "ping:", 5) && strlen(message) < 40;
    pthread_mutex_lock(&g_bc.lock);
    bool active = dc == g_bc.dc && g_bc.running;
    if (active && !ping) {
        if (!strncmp(message, "stats:", 6)) receiver_report(message + 6);
        else inject_locked(message);
    }
    pthread_mutex_unlock(&g_bc.lock);
    if (active && ping) rtcSendMessage(dc, message, -1);
}

static void on_datachannel(int pc, int dc, void *ptr) {
    (void)ptr;
    pthread_mutex_lock(&g_bc.lock);
    bool accept = pc == g_bc.pc && g_bc.running && !g_bc.dc;
    if (accept) g_bc.dc = dc;
    pthread_mutex_unlock(&g_bc.lock);
    if (accept) rtcSetMessageCallback(dc, on_dc_message);
    else rtcDeleteDataChannel(dc);
}

// ============================================================================
// Public C API
// ============================================================================

int32_t bc_init(void) {
    if (g_bc.initialized) return 0;
    memset(&g_bc, 0, sizeof(g_bc));
    pthread_mutex_init(&g_bc.lock, NULL);
    pthread_mutex_init(&g_bc.sdp_lock, NULL);
    pthread_cond_init(&g_bc.sdp_cond, NULL);
    g_bc.uinput_fd = -1;
    g_bc.last_capture_us = UINT64_MAX;
    setenv("LIBVA_DRIVER_NAME", "iHD", 1);
    detect_intel_vaapi_device(g_bc.vaapi_device, sizeof(g_bc.vaapi_device));
    snprintf(g_bc.cfg.monitor_name, sizeof(g_bc.cfg.monitor_name), "IPHONE-EXT");
    g_bc.cfg.width = 1920;
    g_bc.cfg.height = 888;
    g_bc.cfg.fps = 60;
    g_bc.cfg.bitrate_kbps = 12000;
    g_bc.cfg.damage_only = 1;
    g_bc.cfg.audio_enabled = 0;
    g_bc.cfg.audio_bitrate_kbps = 128;
    g_bc.cfg.zero_copy = 1;
    rtcInitLogger(RTC_LOG_WARNING, NULL);
    g_bc.initialized = true;
    return 0;
}

void bc_shutdown(void) {
    if (!g_bc.initialized) return;
    bc_session_stop();
    rtcCleanup();
    uinput_close();
    pthread_cond_destroy(&g_bc.sdp_cond);
    pthread_mutex_destroy(&g_bc.sdp_lock);
    pthread_mutex_destroy(&g_bc.lock);
    g_bc.initialized = false;
}

int32_t bc_session_configure(
    const char *monitor_name,
    int32_t width,
    int32_t height,
    int32_t fps,
    int32_t bitrate_kbps,
    int32_t codec_mode,
    int32_t encoder_mode,
    int32_t damage_only,
    int32_t audio_enabled,
    int32_t audio_bitrate_kbps,
    int32_t input_mode,
    int32_t zero_copy
) {
    if (!g_bc.initialized) bc_init();
    pthread_mutex_lock(&g_bc.lock);
    if (g_bc.pc > 0) { pthread_mutex_unlock(&g_bc.lock); return -1; }
    if (monitor_name && monitor_name[0]) {
        snprintf(g_bc.cfg.monitor_name, sizeof(g_bc.cfg.monitor_name), "%s", monitor_name);
    }
    g_bc.cfg.width = width > 0 ? width : 1920;
    g_bc.cfg.height = height > 0 ? height : 888;
    g_bc.cfg.fps = fps > 0 ? fps : 60;
    g_bc.cfg.bitrate_kbps = bitrate_kbps > 0 ? bitrate_kbps : 12000;
    g_bc.cfg.codec_mode = codec_mode;
    g_bc.cfg.encoder_mode = encoder_mode;
    g_bc.cfg.damage_only = damage_only;
    g_bc.cfg.audio_enabled = audio_enabled;
    g_bc.cfg.audio_bitrate_kbps = audio_bitrate_kbps > 0 ? audio_bitrate_kbps : 128;
    g_bc.cfg.input_mode = input_mode;
    g_bc.cfg.zero_copy = zero_copy;

    pthread_mutex_unlock(&g_bc.lock);
    return 0;
}

// Blood serializes lifecycle operations. Detach first, then join without
// holding the callback mutex. Track handles remain valid until workers exit.
void bc_session_stop(void) {
    pthread_mutex_lock(&g_bc.lock);
    int pc = atomic_exchange(&g_bc.pc, 0);
    int dc = g_bc.dc;
    g_bc.dc = 0;
    uinput_close();
    pthread_mutex_unlock(&g_bc.lock);
    atomic_store(&g_bc.running, false);
    atomic_store(&g_bc.video_open, false);
    atomic_store(&g_bc.audio_open, false);
    atomic_store(&g_bc.peer_connected, false);

    if (g_bc.video_thread_started) {
        pthread_join(g_bc.video_thread, NULL);
        g_bc.video_thread_started = false;
    }
    if (g_bc.audio_thread_started) {
        pthread_join(g_bc.audio_thread, NULL);
        g_bc.audio_thread_started = false;
    }
    pthread_mutex_lock(&g_bc.lock);
    int video = g_bc.video_track, audio = g_bc.audio_track;
    g_bc.video_track = g_bc.audio_track = 0;
    g_bc.measured_fps = g_bc.measured_mbps = 0;
    g_bc.repeated = g_bc.superseded = 0;
    g_bc.stream_width = g_bc.stream_height = g_bc.refresh_mhz = 0;
    g_bc.pending_input_us = g_bc.input_samples = 0;
    g_bc.input_frame_ms = 0;
    g_bc.queue_mean_ms = g_bc.vpp_mean_ms = g_bc.work_p95_ms = 0;
    g_bc.receiver[0] = 0;
    g_bc.active_encoder[0] = 0;
    g_bc.zero_copy_active = false;
    g_bc.last_capture_us = UINT64_MAX;
    g_bc.frames_captured = g_bc.frames_encoded = g_bc.frames_skipped = g_bc.bytes_sent = 0;
    g_bc.last_wait_us = g_bc.last_queue_us = g_bc.last_vpp_us = 0;
    g_bc.last_encode_us = g_bc.last_send_us = 0;
    pthread_mutex_unlock(&g_bc.lock);
    if (dc > 0) rtcDeleteDataChannel(dc);
    if (video > 0) rtcDeleteTrack(video);
    if (audio > 0) rtcDeleteTrack(audio);
    if (pc > 0) {
        rtcClosePeerConnection(pc);
        rtcDeletePeerConnection(pc);
    }
}

int32_t bc_expired(void) {
    pthread_mutex_lock(&g_bc.lock);
    bool expired = g_bc.pc > 0 && (!g_bc.running ?
        now_sec() - g_bc.disconnected_at > 2.0 :
        (!g_bc.peer_connected && now_sec() - g_bc.started_at > 15.0));
    pthread_mutex_unlock(&g_bc.lock);
    return expired;
}

// Browser payload numbers are dynamic, including H265 and Opus.
static int offered_pt(const char *sdp, const char *codec) {
    int fallback = -1;
    for (const char *p = sdp; p && *p; ) {
        int pt; char name[24];
        if (sscanf(p, "a=rtpmap:%3d %23[^/]/", &pt, name) == 2 &&
            pt >= 0 && pt <= 127 && !strcasecmp(name, codec)) {
            if (strcasecmp(codec, "H264")) return pt;
            char key[32];
            snprintf(key, sizeof(key), "\na=fmtp:%d ", pt);
            const char *fmt = strstr(sdp, key);
            if (fmt) {
                fmt++;
                size_t len = strcspn(fmt, "\r\n");
                if (memmem(fmt, len, "packetization-mode=1", 20)) {
                    if (memmem(fmt, len, "profile-level-id=4d", 19)) return pt;
                    if (fallback < 0) fallback = pt;
                }
            }
        }
        p = strchr(p, '\n');
        if (p) p++;
    }
    return fallback;
}

int32_t bc_webrtc_offer(const char *offer_sdp, uint8_t *out_buf, size_t out_cap) {
    if (!offer_sdp || !out_buf || out_cap < 128) return -1;
    if (!g_bc.initialized) bc_init();

    // Stop any previous peer session cleanly
    bc_session_stop();
    int video_pt = offered_pt(offer_sdp, g_bc.cfg.codec_mode ? "H265" : "H264");
    int audio_pt = offered_pt(offer_sdp, "opus");
    if (video_pt < 0 || (g_bc.cfg.audio_enabled && audio_pt < 0)) return -7;
    if (g_bc.cfg.input_mode != 2) uinput_init();

    rtcConfiguration cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.disableAutoNegotiation = true;
    cfg.forceMediaTransport = true;

    int pc = rtcCreatePeerConnection(&cfg);
    if (pc < 0) { uinput_close(); return -2; }
    g_bc.disconnected_at = 0;
    g_bc.started_at = now_sec();
    g_bc.running = true;
    g_bc.pc = pc;

    rtcSetStateChangeCallback(pc, on_state_change);
    rtcSetGatheringStateChangeCallback(pc, on_gathering_state_change);
    rtcSetDataChannelCallback(pc, on_datachannel);

    // Add Video Track (H.264 or H.265)
    rtcTrackInit vinit;
    memset(&vinit, 0, sizeof(vinit));
    vinit.direction = RTC_DIRECTION_SENDONLY;
    vinit.codec = (g_bc.cfg.codec_mode == 1) ? RTC_CODEC_H265 : RTC_CODEC_H264;
    vinit.payloadType = video_pt;
    vinit.ssrc = 42;
    vinit.mid = "0";
    vinit.name = "bloodcast-video";
    vinit.msid = "bloodcast";
    vinit.trackId = "video0";
    int64_t blocks = (int64_t)((g_bc.cfg.width+15)/16) * ((g_bc.cfg.height+15)/16) * g_bc.cfg.fps;
    vinit.profile = g_bc.cfg.codec_mode ? NULL : blocks > 983040 ?
        "profile-level-id=4d4034;packetization-mode=1;level-asymmetry-allowed=1" :
        "profile-level-id=4d4033;packetization-mode=1;level-asymmetry-allowed=1";

    int vtr = rtcAddTrackEx(pc, &vinit);
    if (vtr < 0) { bc_session_stop(); return -3; }
    g_bc.video_track = vtr;

    rtcPacketizerInit vp;
    memset(&vp, 0, sizeof(vp));
    vp.ssrc = 42;
    vp.cname = "bloodcast-video";
    vp.payloadType = video_pt;
    vp.clockRate = 90000;
    vp.maxFragmentSize = 1180; // Avoid Wi-Fi UDP IP fragmentation (prevents H.264 visual glitches)
    vp.nalSeparator = RTC_NAL_SEPARATOR_START_SEQUENCE;
    int packetizer = g_bc.cfg.codec_mode ? rtcSetH265Packetizer(vtr, &vp) :
                                            rtcSetH264Packetizer(vtr, &vp);
    if (packetizer < 0 || rtcChainRtcpSrReporter(vtr) < 0 ||
        rtcChainRtcpNackResponder(vtr, 64) < 0 || rtcChainPliHandler(vtr, on_pli) < 0 ||
        rtcSetOpenCallback(vtr, on_video_open) < 0) {
        bc_session_stop();
        return -10;
    }

    // Only attach Audio Track if audio_enabled (avoids Safari A/V sync buffering!)
    if (g_bc.cfg.audio_enabled) {
        rtcTrackInit ainit;
        memset(&ainit, 0, sizeof(ainit));
        ainit.direction = RTC_DIRECTION_SENDONLY;
        ainit.codec = RTC_CODEC_OPUS;
        ainit.payloadType = audio_pt;
        ainit.ssrc = 43;
        ainit.mid = "1";
        ainit.name = "bloodcast-audio";
        ainit.msid = "bloodcast";
        ainit.trackId = "audio0";

        int atr = rtcAddTrackEx(pc, &ainit);
        if (atr < 0) { bc_session_stop(); return -11; }
        {
            g_bc.audio_track = atr;
            rtcPacketizerInit ap;
            memset(&ap, 0, sizeof(ap));
            ap.ssrc = 43;
            ap.cname = "bloodcast-audio";
            ap.payloadType = audio_pt;
            ap.clockRate = 48000;
            if (rtcSetOpusPacketizer(atr, &ap) < 0 || rtcChainRtcpSrReporter(atr) < 0 ||
                rtcSetOpenCallback(atr, on_audio_open) < 0) {
                bc_session_stop();
                return -12;
            }
        }
    }

    pthread_mutex_lock(&g_bc.sdp_lock);
    g_bc.sdp_ready = false;
    g_bc.local_sdp[0] = '\0';
    pthread_mutex_unlock(&g_bc.sdp_lock);

    if (rtcSetRemoteDescription(pc, offer_sdp, "offer") < 0) {
        bc_session_stop();
        return -4;
    }
    if (rtcSetLocalDescription(pc, "answer") < 0) {
        bc_session_stop();
        return -5;
    }

    // Wait up to 3 seconds for LAN ICE gathering to complete
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 3;
    pthread_mutex_lock(&g_bc.sdp_lock);
    while (!g_bc.sdp_ready) {
        if (pthread_cond_timedwait(&g_bc.sdp_cond, &g_bc.sdp_lock, &ts) == ETIMEDOUT) {
            if (rtcGetLocalDescription(pc, g_bc.local_sdp, sizeof(g_bc.local_sdp)) <= 0) g_bc.local_sdp[0] = 0;
            break;
        }
    }
    size_t len = strlen(g_bc.local_sdp);
    if (len == 0 || len >= out_cap) {
        pthread_mutex_unlock(&g_bc.sdp_lock);
        bc_session_stop();
        return -6;
    }
    memcpy(out_buf, g_bc.local_sdp, len);
    pthread_mutex_unlock(&g_bc.sdp_lock);

    g_bc.stream_start_t = now_sec();
    g_bc.stats_window_start = g_bc.stream_start_t;
    g_bc.stats_window_frames = 0;
    g_bc.stats_window_bytes = 0;
    atomic_store(&g_bc.frames_encoded, 0);
    atomic_store(&g_bc.frames_skipped, 0);
    atomic_store(&g_bc.bytes_sent, 0);
    if (!g_bc.running) { bc_session_stop(); return -8; }

    if (pthread_create(&g_bc.video_thread, NULL, video_loop, NULL) == 0) {
        g_bc.video_thread_started = true;
    } else { bc_session_stop(); return -9; }
    if (g_bc.cfg.audio_enabled) {
        if (pthread_create(&g_bc.audio_thread, NULL, audio_loop, NULL) != 0) { bc_session_stop(); return -13; }
        g_bc.audio_thread_started = true;
    }

    return (int32_t)len;
}

void bc_request_keyframe(void) {
    atomic_store(&g_bc.force_keyframe, true);
}

int32_t bc_is_connected(void) {
    return atomic_load(&g_bc.peer_connected) ? 1 : 0;
}

int32_t bc_get_stats(uint8_t *out_buf, size_t out_cap) {
    if (!out_buf || out_cap < 128) return -1;
    pthread_mutex_lock(&g_bc.lock);
    char input[48] = "null";
    if (g_bc.input_samples) snprintf(input, sizeof(input), "%.2f", g_bc.input_frame_ms);
    char capture[48] = "null";
    uint64_t latency = atomic_load(&g_bc.last_capture_us);
    if (latency != UINT64_MAX) snprintf(capture, sizeof(capture), "%.2f", latency / 1000.0);
    int n = snprintf((char *)out_buf, out_cap,
        "{\"connected\":%s,\"zero_copy\":%s,\"encoder\":\"%s\",\"vaapi_device\":\"%s\","
        "\"fps\":%.1f,\"mbps\":%.2f,\"frames_encoded\":%llu,\"frames_skipped\":%llu,"
        "\"queue_ms\":%.2f,\"vpp_ms\":%.2f,\"send_ms\":%.2f,"
        "\"width\":%d,\"height\":%d,\"refresh_hz\":%.2f,\"target\":%d,"
        "\"input_frame_ms\":%s,\"input_samples\":%u,"
        "\"repeated\":%llu,\"superseded\":%llu,\"receiver\":%s,"
        "\"queue_mean_ms\":%.2f,\"vpp_mean_ms\":%.2f,\"work_p95_ms\":%.2f,"
        "\"frames_captured\":%llu,\"capture_wait_ms\":%.2f,\"capture_ms\":%s,\"encode_ms\":%.2f}",
        atomic_load(&g_bc.peer_connected) ? "true" : "false",
        atomic_load(&g_bc.zero_copy_active) ? "true" : "false",
        g_bc.active_encoder[0] ? g_bc.active_encoder : "idle",
        g_bc.vaapi_device,
        g_bc.measured_fps,
        g_bc.measured_mbps,
        (unsigned long long)atomic_load(&g_bc.frames_encoded),
        (unsigned long long)atomic_load(&g_bc.frames_skipped),
        (double)atomic_load(&g_bc.last_queue_us) / 1000.0,
        (double)atomic_load(&g_bc.last_vpp_us) / 1000.0,
        (double)atomic_load(&g_bc.last_send_us) / 1000.0,
        g_bc.stream_width, g_bc.stream_height, g_bc.refresh_mhz / 1000.0, g_bc.cfg.fps,
        input, g_bc.input_samples,
        (unsigned long long)g_bc.repeated, (unsigned long long)g_bc.superseded,
        g_bc.receiver[0] && now_sec() - g_bc.receiver_at < 4 ? g_bc.receiver : "null",
        g_bc.queue_mean_ms, g_bc.vpp_mean_ms, g_bc.work_p95_ms,
        (unsigned long long)atomic_load(&g_bc.frames_captured),
        atomic_load(&g_bc.last_wait_us) / 1000.0, capture,
        (double)atomic_load(&g_bc.last_encode_us) / 1000.0
    );
    pthread_mutex_unlock(&g_bc.lock);
    if (n < 0 || (size_t)n >= out_cap) return -1;
    return (int32_t)n;
}

int32_t bc_pairing_pin(void) {
    uint32_t value;
    do {
        if (getrandom(&value, sizeof(value), 0) != sizeof(value)) return -1;
    } while (value >= UINT32_MAX - UINT32_MAX % 900000U);
    return 100000 + (int32_t)(value % 900000U);
}

int32_t bc_token(uint8_t *out, size_t size) {
    unsigned char bytes[16];
    if (size < 32 || getrandom(bytes, sizeof(bytes), 0) != sizeof(bytes)) return -1;
    const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) {
        out[i*2] = hex[bytes[i] >> 4];
        out[i*2+1] = hex[bytes[i] & 15];
    }
    return 32;
}

int32_t bc_wait_read(int32_t fd, int32_t ms) {
    struct pollfd p = { .fd = fd, .events = POLLIN };
    return poll(&p, 1, ms);
}

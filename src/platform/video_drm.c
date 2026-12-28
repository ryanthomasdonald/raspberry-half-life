/*
 * video_drm.c - DRM/KMS backend for video.h.
 *
 * On a Raspberry Pi 5 the display pipeline is driven by the vc4 KMS driver
 * (/dev/dri/card*). The V3D GPU shows up as a separate render-only device,
 * so we probe cards until we find one with a connected connector.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "video.h"
#include "modepick.h"
#include "present_queue.h"
#include <pthread.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <linux/dma-buf.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

typedef struct {
    uint32_t handle, fb_id, pitch;
    uint64_t size;
    uint32_t *map;
} dumb_buf;

static struct {
    int fd;
    uint32_t conn_id, crtc_id;
    drmModeModeInfo mode;
    drmModeCrtc *saved_crtc;
    dumb_buf buf[2];
    int back;            /* index of the buffer we draw into next */
    int flip_pending;
    int vsync;
    rs_scaler sc;
    uint32_t pal[256];
    char conn_name[32];
    char monitor[16];           /* from the display's EDID */
    int modes;
    int buffered;               /* frames go through present_queue */
    rs_fit fit;
    int true_colour;            /* frames are XRGB8888, not 8-bit */
    const uint32_t *ov;         /* buffered: the overlay, for pq_submit */
    int ow, oh;
} V = { .fd = -1 };

static struct {
    int on;
    uint32_t plane, ovplane;
    /* properties of each plane, by name */
    struct plane_props {
        uint32_t fb_id, crtc_id, src_x, src_y, src_w, src_h, crtc_x, crtc_y, crtc_w, crtc_h;
        uint32_t filter;
        uint64_t nearest, smooth;
    } p, o;
    dumb_buf buf[2], ov[2];
    int back, ovback;
    const uint32_t *panel;      /* what rv_set_overlay said */
    int pw, ph;
    int panel_new;              /* it changed since it was copied */
    int panel_shown;            /* index into ov[], or -1 */
    int panel_pending;          /* the plane must be set again */
    int fails;
} H;

#define DIRECT_BUFS 3
static struct {                 /* rv_frame */
    int on, tried, back;
    dumb_buf buf[DIRECT_BUFS];
    int dmabuf[DIRECT_BUFS];
} D;

static void hw_setup(void);
static void hw_stop(void);
static int hw_present(const uint32_t *src);
static void direct_free(void);

static void show_frame(const uint8_t *src, const uint32_t pal[256],
                       const uint32_t *ov, int ow, int oh);

static const char *conn_type_name(uint32_t t)
{
    switch (t) {
    case DRM_MODE_CONNECTOR_DSI:   return "DSI";
    case DRM_MODE_CONNECTOR_HDMIA: return "HDMI-A";
    case DRM_MODE_CONNECTOR_DPI:   return "DPI";
    case DRM_MODE_CONNECTOR_Composite: return "Composite";
    case DRM_MODE_CONNECTOR_VIRTUAL:   return "Virtual";
    default: return "Unknown";
    }
}

void rv_default_config(rv_config *cfg, int src_w, int src_h)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->src_w = src_w;
    cfg->src_h = src_h;
    cfg->rotation = -1;
    cfg->fit = RS_FIT_ASPECT;
    cfg->vsync = 1;

    const char *e;
    if ((e = getenv("RHL_ROTATE")) && *e)
        cfg->rotation = atoi(e);
    if ((e = getenv("RHL_FIT")) && *e)
        cfg->fit = strcmp(e, "square") == 0 ? RS_FIT_SQUARE
                 : strcmp(e, "native") == 0 ? RS_FIT_NATIVE : RS_FIT_ASPECT;
    if ((e = getenv("RHL_VSYNC")) && *e)
        cfg->vsync = atoi(e) != 0;
    if ((e = getenv("RHL_BUFFERED")) && *e)
        cfg->buffered = atoi(e) != 0;
    if ((e = getenv("RHL_DRM_DEVICE")) && *e)
        cfg->device = e;
}

/* The display's name from its EDID (the "monitor name" descriptor), for
 * the stats panel; "" when it has none. */
static void read_monitor_name(int fd, drmModeConnector *c, char *out, size_t n)
{
    out[0] = 0;
    drmModeObjectProperties *props =
        drmModeObjectGetProperties(fd, c->connector_id, DRM_MODE_OBJECT_CONNECTOR);
    if (!props)
        return;
    for (uint32_t i = 0; i < props->count_props && !out[0]; i++) {
        drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);
        if (!p)
            continue;
        if (strcmp(p->name, "EDID") == 0 && (p->flags & DRM_MODE_PROP_BLOB)) {
            drmModePropertyBlobRes *b = drmModeGetPropertyBlob(fd, (uint32_t)props->prop_values[i]);
            if (b && b->length >= 128) {
                const uint8_t *e = b->data;
                /* four 18-byte descriptors from byte 54; 0xFC: the name */
                for (int d = 54; d <= 108 && !out[0]; d += 18)
                    if (!e[d] && !e[d + 1] && e[d + 3] == 0xFC) {
                        size_t k = 0;
                        for (int j = d + 5; j < d + 18 && e[j] != 0x0A && k + 1 < n; j++)
                            out[k++] = (char)(e[j] >= 32 && e[j] < 127 ? e[j] : ' ');
                        while (k && out[k - 1] == ' ')
                            k--;
                        out[k] = 0;
                    }
            }
            if (b)
                drmModeFreePropertyBlob(b);
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
}

/* Pick a connected connector, preferring DSI (the built-in panel) over
 * HDMI, and its preferred (native) mode. */
static int find_output(int fd, drmModeRes *res)
{
    drmModeConnector *best = NULL;
    for (int i = 0; i < res->count_connectors; i++) {
        drmModeConnector *c = drmModeGetConnector(fd, res->connectors[i]);
        if (!c)
            continue;
        if (c->connection != DRM_MODE_CONNECTED || c->count_modes == 0) {
            drmModeFreeConnector(c);
            continue;
        }
        if (!best || (c->connector_type == DRM_MODE_CONNECTOR_DSI &&
                      best->connector_type != DRM_MODE_CONNECTOR_DSI)) {
            if (best)
                drmModeFreeConnector(best);
            best = c;
        } else {
            drmModeFreeConnector(c);
        }
    }
    if (!best)
        return -1;

    /* the preferred mode, unless it's 4K-class or below 50 Hz (see
     * modepick.h); RHL_MODE=WxH overrides */
    mp_mode *mm = calloc((size_t)best->count_modes, sizeof(*mm));
    int m = 0;
    if (mm) {
        for (int i = 0; i < best->count_modes; i++) {
            mm[i].w = best->modes[i].hdisplay;
            mm[i].h = best->modes[i].vdisplay;
            mm[i].hz = (int)best->modes[i].vrefresh;
            mm[i].preferred = (best->modes[i].type & DRM_MODE_TYPE_PREFERRED) != 0;
        }
        m = mp_pick(mm, best->count_modes, getenv("RHL_MODE"));
        if (m < 0)
            m = 0;
        if (!mm[m].preferred)
            fprintf(stderr, "video: using %dx%d@%d instead of the preferred mode\n",
                    mm[m].w, mm[m].h, mm[m].hz);
        free(mm);
    }
    V.mode = best->modes[m];
    V.conn_id = best->connector_id;
    V.modes = best->count_modes;
    read_monitor_name(fd, best, V.monitor, sizeof(V.monitor));
    snprintf(V.conn_name, sizeof(V.conn_name), "%s-%u",
             conn_type_name(best->connector_type), best->connector_type_id);

    /* Find a CRTC this connector can drive: try the current encoder first,
     * then any encoder/CRTC combination that is compatible. */
    V.crtc_id = 0;
    if (best->encoder_id) {
        drmModeEncoder *enc = drmModeGetEncoder(fd, best->encoder_id);
        if (enc) {
            V.crtc_id = enc->crtc_id;
            drmModeFreeEncoder(enc);
        }
    }
    for (int e = 0; !V.crtc_id && e < best->count_encoders; e++) {
        drmModeEncoder *enc = drmModeGetEncoder(fd, best->encoders[e]);
        if (!enc)
            continue;
        for (int c = 0; c < res->count_crtcs; c++)
            if (enc->possible_crtcs & (1u << c)) {
                V.crtc_id = res->crtcs[c];
                break;
            }
        drmModeFreeEncoder(enc);
    }
    drmModeFreeConnector(best);
    return V.crtc_id ? 0 : -1;
}

static int g_quiet; /* suppress probe diagnostics while still retrying */

/* Open a card that can drive a connected display. On failure, explain why
 * on stderr: these messages are what you see on screen when it goes wrong. */
static int open_card(const char *path, int quiet_if_missing)
{
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        if (!g_quiet && (errno != ENOENT || !quiet_if_missing))
            fprintf(stderr, "video: %s: %s\n", path, strerror(errno));
        return -1;
    }
    const char *why = NULL;
    uint64_t has_dumb = 0;
    drmModeRes *res = NULL;
    drmVersionPtr ver = drmGetVersion(fd);

    if (drmGetCap(fd, DRM_CAP_DUMB_BUFFER, &has_dumb) < 0 || !has_dumb)
        why = "no scanout (dumb) buffers - render-only GPU node";
    else if (!(res = drmModeGetResources(fd)))
        why = "no display (KMS) resources";
    else if (find_output(fd, res) < 0)
        why = "no connected display on any connector";

    if (why && !g_quiet)
        fprintf(stderr, "video: %s (%s): %s\n", path,
                ver ? ver->name : "?", why);
    if (ver)
        drmFreeVersion(ver);
    if (res)
        drmModeFreeResources(res);
    if (why) {
        close(fd);
        return -1;
    }
    return fd;
}

static int create_buf_format(dumb_buf *b, int w, int h, uint32_t format)
{
    struct drm_mode_create_dumb creq = { .width = w, .height = h, .bpp = 32 };
    if (drmIoctl(V.fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0)
        return -1;
    b->handle = creq.handle;
    b->pitch = creq.pitch;
    b->size = creq.size;

    uint32_t handles[4] = { b->handle }, pitches[4] = { b->pitch },
             offsets[4] = { 0 };
    if (drmModeAddFB2(V.fd, w, h, format, handles, pitches,
                      offsets, &b->fb_id, 0) < 0)
        return -1;

    struct drm_mode_map_dumb mreq = { .handle = b->handle };
    if (drmIoctl(V.fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0)
        return -1;
    b->map = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, V.fd,
                  mreq.offset);
    if (b->map == MAP_FAILED) {
        b->map = NULL;
        return -1;
    }
    return 0;
}

static int create_buf(dumb_buf *b, int w, int h)
{
    return create_buf_format(b, w, h, DRM_FORMAT_XRGB8888);
}

static void destroy_buf(dumb_buf *b)
{
    if (b->map)
        munmap(b->map, b->size);
    if (b->fb_id)
        drmModeRmFB(V.fd, b->fb_id);
    if (b->handle) {
        struct drm_mode_destroy_dumb d = { .handle = b->handle };
        drmIoctl(V.fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
    }
    memset(b, 0, sizeof(*b));
}

int rv_init(const rv_config *cfg)
{
    /* At boot the display driver may still be probing: on a Pi 4 the 3D
     * engine (v3d, render-only) can appear as card0 before the display
     * controller (vc4) is ready. Keep re-probing for up to
     * RHL_DISPLAY_WAIT seconds (default 10), quietly except for the last
     * attempt, which explains what was found. */
    const char *e = getenv("RHL_DISPLAY_WAIT");
    int attempts = ((e && *e) ? atoi(e) : 10) * 4 + 1;
    for (int a = 1; a <= attempts && V.fd < 0; a++) {
        int verbose = (a == attempts);
        if (!verbose)
            g_quiet = 1;
        if (cfg->device) {
            V.fd = open_card(cfg->device, 0);
        } else {
            char path[32];
            for (int i = 0; i < 8 && V.fd < 0; i++) {
                snprintf(path, sizeof(path), "/dev/dri/card%d", i);
                V.fd = open_card(path, 1);
            }
        }
        g_quiet = 0;
        if (V.fd < 0 && !verbose)
            usleep(250 * 1000);
        else if (V.fd >= 0 && a > 1)
            fprintf(stderr, "video: display ready after %.2fs\n",
                    (a - 1) * 0.25);
    }
    if (V.fd < 0) {
        if (access("/dev/dri", F_OK) != 0)
            fprintf(stderr, "video: /dev/dri does not exist: no display "
                    "driver is loaded (check 'dmesg' and 'lsmod')\n");
        fprintf(stderr, "video: no DRM device with a connected display\n");
        return -1;
    }

    int pw = V.mode.hdisplay, ph = V.mode.vdisplay;
    int rot = cfg->rotation;
    if (rot < 0)
        rot = ph > pw ? 90 : 0; /* portrait panel -> play in landscape */

    V.fit = cfg->fit;
    V.true_colour = cfg->true_colour;
    if (rs_setup(&V.sc, cfg->src_w, cfg->src_h, pw, ph, (rs_rotation)rot,
                 cfg->fit) < 0) {
        fprintf(stderr, "video: bad scaler setup (rotation %d)\n", rot);
        rv_shutdown();
        return -1;
    }
    if (cfg->buffered) {
        /* the caller draws on one core meanwhile: the presenter and its
         * helpers take the others */
        int n = rs_bands_from_env();
        rs_set_bands(&V.sc, n > 1 ? n - 1 : 1);
        V.buffered = pq_start(show_frame, cfg->src_w, cfg->src_h, V.true_colour ? 4 : 1) == 0;
    } else
        rs_set_bands(&V.sc, rs_bands_from_env());
    printf("video: scaling in %d band(s)%s\n", V.sc.bands,
           V.buffered ? ", buffered (on a presenter thread)" : "");

    for (int i = 0; i < 2; i++) {
        if (create_buf(&V.buf[i], pw, ph) < 0) {
            fprintf(stderr, "video: dumb buffer: %s\n", strerror(errno));
            rv_shutdown();
            return -1;
        }
        rs_clear(&V.sc, V.buf[i].map, V.buf[i].pitch, 0xff000000u);
    }

    V.saved_crtc = drmModeGetCrtc(V.fd, V.crtc_id);
    if (drmModeSetCrtc(V.fd, V.crtc_id, V.buf[0].fb_id, 0, 0, &V.conn_id, 1,
                       &V.mode) < 0) {
        fprintf(stderr, "video: modeset failed: %s\n", strerror(errno));
        rv_shutdown();
        return -1;
    }
    V.back = 1;
    V.vsync = cfg->vsync;

    hw_setup();

    /* Greyscale until the game installs a real palette. */
    for (int i = 0; i < 256; i++)
        V.pal[i] = 0xff000000u | (uint32_t)i << 16 | (uint32_t)i << 8 | i;
    return 0;
}

void rv_get_info(rv_info *info)
{
    memset(info, 0, sizeof(*info));
    info->phys_w = V.sc.phys_w;
    info->phys_h = V.sc.phys_h;
    info->refresh_hz = V.mode.vrefresh;
    info->log_w = V.sc.log_w;
    info->log_h = V.sc.log_h;
    info->scale_x = V.sc.scale_x;
    info->scale_y = V.sc.scale_y;
    info->img_w = V.sc.img_w;
    info->img_h = V.sc.img_h;
    info->filtered = V.sc.filtered;
    info->off_x = V.sc.off_x;
    info->off_y = V.sc.off_y;
    info->rotation = V.sc.rotation;
    snprintf(info->connector, sizeof(info->connector), "%s", V.conn_name);
    long long t = (long long)V.mode.htotal * V.mode.vtotal;
    info->refresh_mhz = t ? (int)((long long)V.mode.clock * 1000000LL / t)
                          : (int)V.mode.vrefresh * 1000;
    info->clock_khz = (int)V.mode.clock;
    info->preferred = (V.mode.type & DRM_MODE_TYPE_PREFERRED) != 0;
    info->modes = V.modes;
    info->vsync = V.vsync;
    info->hardware = H.on;
    info->no_copy = H.on && D.on;
    snprintf(info->monitor, sizeof(info->monitor), "%s", V.monitor);
}

void rv_set_palette(const uint8_t rgb[768])
{
    for (int i = 0; i < 256; i++)
        V.pal[i] = 0xff000000u | (uint32_t)rgb[i * 3] << 16 |
                   (uint32_t)rgb[i * 3 + 1] << 8 | rgb[i * 3 + 2];
}

static void on_flip(int fd, unsigned seq, unsigned sec, unsigned usec,
                    void *data)
{
    (void)fd; (void)seq; (void)sec; (void)usec; (void)data;
    V.flip_pending = 0;
}

static void wait_flip(void)
{
    drmEventContext ev = { .version = 2, .page_flip_handler = on_flip };
    struct pollfd pfd = { .fd = V.fd, .events = POLLIN };
    while (V.flip_pending) {
        int r = poll(&pfd, 1, 100);
        if (r < 0 && errno != EINTR)
            break;
        if (r == 0) {       /* no vblank within 100ms: don't hang forever */
            V.flip_pending = 0;
            break;
        }
        if (r > 0)
            drmHandleEvent(V.fd, &ev);
    }
}

static rv_timing T;
static pthread_mutex_t T_lock = PTHREAD_MUTEX_INITIALIZER;  /* T (buffered:
                                                         * the presenter adds) */

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

void rv_get_timing(rv_timing *t)
{
    pthread_mutex_lock(&T_lock);
    *t = T;
    pthread_mutex_unlock(&T_lock);
    t->helper_cpu = rs_helper_cpu();
    t->bands = V.sc.bands;
    if (V.buffered) {
        /* the caller's waits are for the presenter; the presenter is one
         * more of the threads scaling */
        t->wait_present = pq_wait_time();
        t->helper_cpu += pq_presenter_cpu();
        t->bands = V.sc.bands + 1;
        t->buffered = 1;
    }
}

void rv_set_overlay(const uint32_t *ov, int w, int h)
{
    if (V.buffered) {           /* copied with each frame (pq_submit) */
        V.ov = ov;
        V.ow = w;
        V.oh = h;
        return;
    }
    rs_set_overlay(&V.sc, ov, w, h);
    if (H.panel != ov || H.pw != w || H.ph != h) {
        H.panel = ov;
        H.pw = w;
        H.ph = h;
        H.panel_new = 1;
    }
}

void rv_overlay_changed(void)
{
    H.panel_new = 1;
}

void rv_wait_ready(void)
{
    if (V.buffered)
        return;     /* the presenter waits for the screen, not the caller */
    if (V.fd >= 0) {
        double t0 = now_s();
        wait_flip();
        double w = now_s() - t0;
        pthread_mutex_lock(&T_lock);
        T.wait_ready += w;
        pthread_mutex_unlock(&T_lock);
    }
}

static void flip(dumb_buf *b);

/* ---------------------------------------------------- hardware scaling */

/* The Pi's display chip (the HVS) enlarges a picture by itself, on its way to
 * the screen. By a whole number, with its "nearest neighbour" filter, that is
 * exactly what int_band() draws: but instead of 1.9 million screen pixels a
 * frame, only the game's own 480,000 are written. The stats panel becomes a
 * second plane over it, and is only copied when it changes.
 *
 * By any other number (1280x800 on 1920x1200) it is smoothed, with the chip's own
 * filter (Mitchell-Netravali on the vc4): a little softer than scale.c's, which
 * took a Pi 4 10.5 ms a frame, on all four cores.
 *
 * Only unrotated, with vsync and unbuffered: everything else, and any screen or
 * driver that refuses, is drawn by scale.c as ever. */

/* the picture is a whole number of times larger each way */
static int hw_exact(void)
{
    return V.sc.img_w % V.sc.src_w == 0 && V.sc.img_h % V.sc.src_h == 0;
}


/* The ids of a plane's properties; 0 if it lacks one we need. */
static int hw_props(uint32_t plane, struct plane_props *p, uint64_t *type)
{
    memset(p, 0, sizeof(*p));
    drmModeObjectProperties *props = drmModeObjectGetProperties(V.fd, plane, DRM_MODE_OBJECT_PLANE);
    if (!props)
        return 0;
    for (uint32_t i = 0; i < props->count_props; i++) {
        drmModePropertyRes *r = drmModeGetProperty(V.fd, props->props[i]);
        if (!r)
            continue;
        static const struct { const char *name; size_t at; } NAMES[] = {
            { "FB_ID", offsetof(struct plane_props, fb_id) },
            { "CRTC_ID", offsetof(struct plane_props, crtc_id) },
            { "SRC_X", offsetof(struct plane_props, src_x) },
            { "SRC_Y", offsetof(struct plane_props, src_y) },
            { "SRC_W", offsetof(struct plane_props, src_w) },
            { "SRC_H", offsetof(struct plane_props, src_h) },
            { "CRTC_X", offsetof(struct plane_props, crtc_x) },
            { "CRTC_Y", offsetof(struct plane_props, crtc_y) },
            { "CRTC_W", offsetof(struct plane_props, crtc_w) },
            { "CRTC_H", offsetof(struct plane_props, crtc_h) },
        };
        for (size_t k = 0; k < sizeof(NAMES) / sizeof(NAMES[0]); k++)
            if (strcmp(r->name, NAMES[k].name) == 0)
                *(uint32_t *)((char *)p + NAMES[k].at) = r->prop_id;
        if (strcmp(r->name, "type") == 0)
            *type = props->prop_values[i];
        if (strcmp(r->name, "SCALING_FILTER") == 0)
            for (int e = 0; e < r->count_enums; e++)
                if (strcmp(r->enums[e].name, "Nearest Neighbor") == 0) {
                    p->filter = r->prop_id;
                    p->nearest = r->enums[e].value;
                } else if (strcmp(r->enums[e].name, "Default") == 0)
                    p->smooth = r->enums[e].value;
        drmModeFreeProperty(r);
    }
    drmModeFreeObjectProperties(props);
    return p->fb_id && p->crtc_id && p->src_x && p->src_y && p->src_w && p->src_h &&
           p->crtc_x && p->crtc_y && p->crtc_w && p->crtc_h;
}

static int hw_has_format(const drmModePlane *pl, uint32_t format)
{
    for (uint32_t i = 0; i < pl->count_formats; i++)
        if (pl->formats[i] == format)
            return 1;
    return 0;
}

/* Our screen's own plane, and one to put over it. */
static int hw_find_planes(void)
{
    int crtc = -1;
    drmModeRes *res = drmModeGetResources(V.fd);
    if (!res)
        return -1;
    for (int i = 0; i < res->count_crtcs; i++)
        if (res->crtcs[i] == V.crtc_id)
            crtc = i;
    drmModeFreeResources(res);
    drmModePlaneRes *planes = crtc < 0 ? NULL : drmModeGetPlaneResources(V.fd);
    if (!planes)
        return -1;
    H.plane = H.ovplane = 0;
    for (uint32_t i = 0; i < planes->count_planes; i++) {
        drmModePlane *pl = drmModeGetPlane(V.fd, planes->planes[i]);
        if (!pl)
            continue;
        struct plane_props p;
        uint64_t type = DRM_PLANE_TYPE_CURSOR;
        if ((pl->possible_crtcs & (1u << crtc)) && hw_props(pl->plane_id, &p, &type)) {
            /* (the primary one is the one showing our buffer now, if there
             * are several that could) */
            if (type == DRM_PLANE_TYPE_PRIMARY && p.filter &&
                (!H.plane || pl->crtc_id == V.crtc_id)) {
                H.plane = pl->plane_id;
                H.p = p;
            } else if (type == DRM_PLANE_TYPE_OVERLAY && !H.ovplane && !pl->crtc_id &&
                       hw_has_format(pl, DRM_FORMAT_ARGB8888)) {
                H.ovplane = pl->plane_id;
                H.o = p;
            }
        }
        drmModeFreePlane(pl);
    }
    drmModeFreePlaneResources(planes);
    return H.plane && H.ovplane ? 0 : -1;
}

static void hw_set_plane(drmModeAtomicReq *r, uint32_t plane, const struct plane_props *p,
                         uint32_t fb, int sw, int sh, int x, int y, int w, int h)
{
#define SET(prop, v) drmModeAtomicAddProperty(r, plane, p->prop, (uint64_t)(v))
    SET(fb_id, fb);
    SET(crtc_id, fb ? V.crtc_id : 0);
    SET(src_x, 0);
    SET(src_y, 0);
    SET(src_w, (uint64_t)sw << 16);
    SET(src_h, (uint64_t)sh << 16);
    SET(crtc_x, x);
    SET(crtc_y, y);
    SET(crtc_w, w);
    SET(crtc_h, h);
#undef SET
}

static int hw_commit(uint32_t fb, uint32_t flags)
{
    drmModeAtomicReq *r = drmModeAtomicAlloc();
    if (!r)
        return -ENOMEM;
    hw_set_plane(r, H.plane, &H.p, fb, V.sc.src_w, V.sc.src_h, V.sc.off_x, V.sc.off_y,
                 V.sc.img_w, V.sc.img_h);
    drmModeAtomicAddProperty(r, H.plane, H.p.filter, hw_exact() ? H.p.nearest : H.p.smooth);
    if (H.panel_pending) {
        if (H.panel_shown >= 0)
            hw_set_plane(r, H.ovplane, &H.o, H.ov[H.panel_shown].fb_id, H.pw, H.ph,
                         V.sc.off_x + V.sc.img_w - H.pw, V.sc.off_y, H.pw, H.ph);
        else
            hw_set_plane(r, H.ovplane, &H.o, 0, 0, 0, 0, 0, 0, 0);
    }
    int e = drmModeAtomicCommit(V.fd, r, flags, NULL);
    drmModeAtomicFree(r);
    return e;
}

static void hw_free(void)
{
    for (int i = 0; i < 2; i++) {
        destroy_buf(&H.buf[i]);
        destroy_buf(&H.ov[i]);
    }
    H.on = 0;
    H.panel = NULL;
    H.panel_shown = -1;
    H.panel_pending = 0;
}

/* Turn it on, if everything it needs is there (called after each change of
 * size too). */
static void hw_setup(void)
{
    const char *e = getenv("RHL_HW_SCALE");
    const char *why = NULL;

    hw_free();
    if (e && *e && atoi(e) == 0)
        return;
    if (!V.true_colour || V.buffered || !V.vsync || V.sc.rotation != RS_ROTATE_0)
        return;
    if (e && atoi(e) == 2 && !hw_exact())
        return;

    if (drmSetClientCap(V.fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) < 0 ||
        drmSetClientCap(V.fd, DRM_CLIENT_CAP_ATOMIC, 1) < 0)
        why = "no atomic modesetting";
    else if (hw_find_planes() < 0)
        why = "no planes for it";
    for (int i = 0; i < 2 && !why; i++)
        if (create_buf_format(&H.buf[i], V.sc.src_w, V.sc.src_h, DRM_FORMAT_XRGB8888) < 0)
            why = "no memory for it";
    if (!why) {
        memset(H.buf[0].map, 0, H.buf[0].size);
        int r = hw_commit(H.buf[0].fb_id, DRM_MODE_ATOMIC_TEST_ONLY);
        if (r < 0)
            why = strerror(-r);
    }
    if (why) {
        printf("video: the display chip can't scale this (%s): the CPU does\n", why);
        hw_free();
        return;
    }
    H.on = 1;
    H.back = 0;
    H.fails = 0;
    printf("video: %dx%d scaled to %dx%d by the display chip (%s)\n", V.sc.src_w, V.sc.src_h,
           V.sc.img_w, V.sc.img_h, hw_exact() ? "exact" : "smooth");
}

/* Back to scale.c, with the whole screen as one picture. */
static void hw_stop(void)
{
    if (!H.on)
        return;
    wait_flip();
    H.panel_shown = -1;
    if (H.ov[0].map) {
        drmModeAtomicReq *r = drmModeAtomicAlloc();
        if (r) {
            hw_set_plane(r, H.ovplane, &H.o, 0, 0, 0, 0, 0, 0, 0);
            drmModeAtomicCommit(V.fd, r, 0, NULL);
            drmModeAtomicFree(r);
        }
    }
    drmModeSetCrtc(V.fd, V.crtc_id, V.buf[V.back ^ 1].fb_id, 0, 0, &V.conn_id, 1, &V.mode);
    hw_free();
}

/* The panel's picture, if it changed: into the buffer that isn't shown. */
static void hw_panel(void)
{
    const int want = H.panel && H.pw > 0 && H.ph > 0;

    if (!want) {
        if (H.panel_shown >= 0) {
            H.panel_shown = -1;
            H.panel_pending = 1;
        }
        return;
    }
    if (!H.panel_new && H.panel_shown >= 0)
        return;
    dumb_buf *b = &H.ov[H.ovback];
    if (!b->map || (int)(b->pitch / 4) < H.pw || b->size / b->pitch < (uint64_t)H.ph) {
        destroy_buf(b);         /* (not on screen: the other one is) */
        if (create_buf_format(b, H.pw + 32, H.ph + 32, DRM_FORMAT_ARGB8888) < 0)
            return;
    }
    for (int y = 0; y < H.ph; y++)
        memcpy((uint8_t *)b->map + (size_t)y * b->pitch, H.panel + (size_t)y * H.pw,
               sizeof(uint32_t) * (size_t)H.pw);
    H.panel_shown = H.ovback;
    H.ovback ^= 1;
    H.panel_new = 0;
    H.panel_pending = 1;
}

/* ---------------------------------------------------------- without a copy */

/*
 * "Dumb" buffers are not cached: writing to them is fine, but what is drawn over
 * (glass, smoke, the HUD) has to be read first, and that is very slow. So a frame is
 * drawn in ordinary memory, and copied: on a Pi 4 that took 1.6 ms of every frame at
 * 960x600. The kernel's "dma-buf heap" has memory that is cached, and in one piece,
 * as the display chip wants it. What is left to do is to write out what is still in
 * the caches (DMA_BUF_IOCTL_SYNC) before the chip reads it.
 *
 * Three of them: one on screen, one waiting for the next vertical blank, and one to
 * draw in.
 */
struct heap_alloc { uint64_t len; uint32_t fd, fd_flags; uint64_t heap_flags; };
#define HEAP_IOCTL_ALLOC _IOWR('H', 0x0, struct heap_alloc) /* linux/dma-heap.h: newer than the toolchain */

static int direct_sync(int i, uint64_t when)
{
    struct dma_buf_sync s = { .flags = when | DMA_BUF_SYNC_WRITE };
    int r;

    do
        r = ioctl(D.dmabuf[i], DMA_BUF_IOCTL_SYNC, &s);
    while (r < 0 && (errno == EINTR || errno == EAGAIN));
    return r;
}

static void direct_free(void)
{
    for (int i = 0; i < DIRECT_BUFS; i++) {
        dumb_buf *b = &D.buf[i];

        if (b->fb_id)
            drmModeRmFB(V.fd, b->fb_id);
        if (b->map)
            munmap(b->map, b->size);
        if (b->handle) {
            struct drm_gem_close c = { .handle = b->handle };
            drmIoctl(V.fd, DRM_IOCTL_GEM_CLOSE, &c);
        }
        if (D.tried && D.dmabuf[i] >= 0)
            close(D.dmabuf[i]);
    }
    memset(&D, 0, sizeof(D));
}

static int direct_open_heap(void)
{
    static const char *const names[] = { "linux,cma", "default_cma_region", "reserved" };

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/dma_heap/%s", names[i]);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd >= 0)
            return fd;
    }
    return -1;
}

static const char *direct_create(int heap, int i)
{
    dumb_buf *b = &D.buf[i];
    const int w = V.sc.src_w, h = V.sc.src_h;
    struct heap_alloc a = { .fd_flags = O_RDWR | O_CLOEXEC };

    b->pitch = (uint32_t)w * 4;
    b->size = ((uint64_t)b->pitch * h + 4095) & ~4095ull;
    a.len = b->size;
    if (ioctl(heap, HEAP_IOCTL_ALLOC, &a) < 0)
        return "no memory for it";
    D.dmabuf[i] = (int)a.fd;
    b->map = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, D.dmabuf[i], 0);
    if (b->map == MAP_FAILED) {
        b->map = NULL;
        return "its memory can't be mapped";
    }
    if (drmPrimeFDToHandle(V.fd, D.dmabuf[i], &b->handle) < 0)
        return "the display won't take its memory";
    uint32_t handles[4] = { b->handle }, pitches[4] = { b->pitch }, offsets[4] = { 0 };
    if (drmModeAddFB2(V.fd, w, h, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &b->fb_id, 0) < 0)
        return "the display won't show its memory";
    if (direct_sync(i, DMA_BUF_SYNC_START) < 0)
        return "its caches can't be written out";
    memset(b->map, 0, b->size);
    return NULL;
}

static void direct_setup(void)
{
    const char *e = getenv("RHL_NO_COPY"), *why = NULL;

    D.tried = 1;
    for (int i = 0; i < DIRECT_BUFS; i++)
        D.dmabuf[i] = -1;
    if (e && *e && atoi(e) == 0)
        return;

    int heap = direct_open_heap();
    if (heap < 0)
        why = "no dma-buf heap";
    for (int i = 0; i < DIRECT_BUFS && !why; i++)
        why = direct_create(heap, i);
    if (heap >= 0)
        close(heap);
    if (!why) {
        int r = hw_commit(D.buf[0].fb_id, DRM_MODE_ATOMIC_TEST_ONLY);
        if (r < 0)
            why = strerror(-r);
    }
    if (why) {
        printf("video: frames are copied to the display (%s)\n", why);
        direct_free();
        D.tried = 1;
        for (int i = 0; i < DIRECT_BUFS; i++)
            D.dmabuf[i] = -1;
        return;
    }
    D.on = 1;
    printf("video: frames are drawn straight into the display's memory\n");
}

uint32_t *rv_frame(void)
{
    if (V.fd < 0 || !V.true_colour)
        return NULL;
    if (!D.tried && H.on)
        direct_setup();
    return D.on ? D.buf[D.back].map : NULL;
}

/* A frame: 0, or -1 if it couldn't be shown this way. */
static int hw_present(const uint32_t *src)
{
    const int direct = D.on && src == D.buf[D.back].map;
    dumb_buf *b = direct ? &D.buf[D.back] : &H.buf[H.back];

    if (direct)
        direct_sync(D.back, DMA_BUF_SYNC_END);
    else
        rs_copy32(&V.sc, b->map, b->pitch, src, V.sc.src_w, V.sc.src_h);
    hw_panel();
    int e = hw_commit(b->fb_id, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT);
    if (e < 0) {
        if (++H.fails < 3 && e == -EBUSY)
            return 0;           /* (a frame dropped) */
        fprintf(stderr, "video: the display chip refused a frame (%s): the CPU scales from now on\n",
                strerror(-e));
        hw_stop();
        return -1;
    }
    H.fails = 0;
    H.panel_pending = 0;
    V.flip_pending = 1;
    if (direct) {               /* (the frame before is still on screen) */
        D.back = (D.back + 1) % DIRECT_BUFS;
        direct_sync(D.back, DMA_BUF_SYNC_START);
    } else
        H.back ^= 1;
    return 0;
}

/* A frame in the game's own pixels. */
static void blit(dumb_buf *b, const uint8_t *src, const uint32_t pal[256])
{
    if (V.true_colour)
        rs_blit32(&V.sc, b->map, b->pitch, (const uint32_t *)(const void *)src);
    else
        rs_blit(&V.sc, b->map, b->pitch, src, pal);
}

/* Buffered: one frame, on the presenter thread (the only thread that
 * touches the scanout buffers, the flips and the scaler meanwhile). */
static void show_frame(const uint8_t *src, const uint32_t pal[256],
                       const uint32_t *ov, int ow, int oh)
{
    wait_flip();
    double t1 = now_s();
    dumb_buf *b = &V.buf[V.back];
    rs_set_overlay(&V.sc, ov, ow, oh);
    blit(b, src, pal);
    double t2 = now_s();
    pthread_mutex_lock(&T_lock);
    T.scale += t2 - t1;
    pthread_mutex_unlock(&T_lock);
    flip(b);
}

void rv_present(const void *src)
{
    if (V.fd < 0)
        return;
    if (V.buffered) {
        pq_submit(src, V.pal, V.ov, V.ow, V.oh);
        return;
    }
    /* The back buffer may still be on screen until the previous flip
     * completes, so wait for it before drawing. */
    double t0 = now_s();
    wait_flip();
    double t1 = now_s();
    if (H.on && hw_present(src) == 0) {
        pthread_mutex_lock(&T_lock);
        T.wait_present += t1 - t0;
        T.scale += now_s() - t1;
        pthread_mutex_unlock(&T_lock);
        return;
    }
    dumb_buf *b = &V.buf[V.back];
    blit(b, src, V.pal);
    pthread_mutex_lock(&T_lock);
    T.wait_present += t1 - t0;
    T.scale += now_s() - t1;
    pthread_mutex_unlock(&T_lock);
    flip(b);
}

void rv_present32(const uint32_t *src)
{
    if (V.fd < 0)
        return;
    pq_drain();         /* (buffered: the presenter's frame first) */
    wait_flip();
    if (H.on && hw_present(src) == 0)
        return;
    dumb_buf *b = &V.buf[V.back];
    rs_blit32(&V.sc, b->map, b->pitch, src);
    flip(b);
}

static void flip(dumb_buf *b)
{
    if (V.vsync &&
        drmModePageFlip(V.fd, V.crtc_id, b->fb_id, DRM_MODE_PAGE_FLIP_EVENT,
                        NULL) == 0) {
        V.flip_pending = 1;
    } else {
        drmModeSetCrtc(V.fd, V.crtc_id, b->fb_id, 0, 0, &V.conn_id, 1,
                       &V.mode);
    }
    V.back ^= 1;
}

void rv_shutdown(void)
{
    if (V.fd < 0)
        return;
    pq_stop();
    V.buffered = 0;
    wait_flip();
    hw_stop();
    direct_free();
    if (V.saved_crtc) {
        drmModeSetCrtc(V.fd, V.saved_crtc->crtc_id, V.saved_crtc->buffer_id,
                       V.saved_crtc->x, V.saved_crtc->y, &V.conn_id, 1,
                       &V.saved_crtc->mode);
        drmModeFreeCrtc(V.saved_crtc);
        V.saved_crtc = NULL;
    }
    for (int i = 0; i < 2; i++)
        destroy_buf(&V.buf[i]);
    rs_free(&V.sc);
    close(V.fd);
    V.fd = -1;
}

int rv_resize(int src_w, int src_h, int fit)
{
    if (V.fd < 0)
        return -1;
    rs_fit f = fit >= 0 ? (rs_fit)fit : V.fit;
    rs_scaler n;
    if (rs_setup(&n, src_w, src_h, V.sc.phys_w, V.sc.phys_h, V.sc.rotation, f) < 0)
        return -1;
    int buffered = V.buffered, bands = V.sc.bands;
    pq_stop();                  /* (its frames are the old size) */
    V.buffered = 0;
    wait_flip();
    hw_stop();
    direct_free();
    rs_free(&V.sc);
    V.sc = n;
    V.fit = f;
    V.ov = NULL;
    rs_set_bands(&V.sc, bands);
    for (int i = 0; i < 2; i++)  /* new borders */
        rs_clear(&V.sc, V.buf[i].map, V.buf[i].pitch, 0xff000000u);
    if (buffered)
        V.buffered = pq_start(show_frame, src_w, src_h, V.true_colour ? 4 : 1) == 0;
    hw_setup();
    return 0;
}

void rv_set_vsync(int on)
{
    if (V.fd < 0)
        return;
    wait_flip();
    if (!on)
        hw_stop();              /* (it always waits for the screen) */
    V.vsync = on != 0;
    if (on && !H.on)
        hw_setup();
}

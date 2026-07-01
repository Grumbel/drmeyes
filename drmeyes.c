/*
 * drmeyes.c — an xeyes clone rendered via raw DRM/KMS, one layer below
 * fbeyes.c. No fbdev, no GBM, no EGL, no GPU-accelerated rendering at all —
 * just the kernel's DRM subsystem and a CPU-drawn "dumb buffer".
 *
 * Compared to fbeyes.c (/dev/fb0):
 *   - We talk to /dev/dri/card0 directly instead of the fbdev compat shim.
 *   - We explicitly become "DRM master" (drmSetMaster / open semantics) —
 *     if a compositor (X11/Wayland) already owns the display, we get a
 *     clean, deterministic failure instead of fbeyes' silent pixel race.
 *   - We allocate a "dumb buffer": plain CPU-writable memory the kernel
 *     knows how to scan out, via DRM_IOCTL_MODE_CREATE_DUMB. This is NOT
 *     GPU-accelerated rendering (that's what GBM+EGL+OpenGL/Vulkan are
 *     for) — it's the lowest-level way to get pixels on screen: draw with
 *     plain memory writes, same as fbeyes, just via a different kernel
 *     buffer/scanout path.
 *   - We use double-buffering with real page flips (drmModePageFlip),
 *     which is what fbeyes was faking via memcpy — this is the actual
 *     mechanism the kernel provides for tear-free updates.
 *
 * Build (needs libdrm-dev):
 *   gcc -O2 -o drmeyes drmeyes.c $(pkg-config --cflags --libs libdrm) -lm
 *
 * Run (must NOT be running under an active X11/Wayland session — see the
 * master-conflict check below — and needs root or 'video'/'render' group
 * membership plus a logind/seat session, or plain root+VT):
 *   sudo ./drmeyes
 *
 * Quit with Ctrl+C.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/ioctl.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>

/* ---- state torn down on exit ------------------------------------------ */

typedef struct {
    uint32_t handle;   /* GEM handle for this dumb buffer */
    uint32_t fb_id;    /* DRM framebuffer object wrapping it */
    uint32_t pitch;
    uint64_t size;
    uint8_t *map;      /* CPU-mapped pointer */
} buffer_t;

static int drmfd = -1;
static drmModeConnector *conn = NULL;
static drmModeRes *res = NULL;
static drmModeCrtc *saved_crtc = NULL;
static uint32_t crtc_id = 0;
static buffer_t bufs[2];
static int front = 0; /* index of buffer currently scanned out */
static volatile sig_atomic_t running = 1;

static void cleanup(void) {
    /* Restore whatever mode/framebuffer was on screen before we started
     * (important if a getty or previous program had something set up). */
    if (saved_crtc) {
        drmModeSetCrtc(drmfd, saved_crtc->crtc_id, saved_crtc->buffer_id,
                        saved_crtc->x, saved_crtc->y, &conn->connector_id, 1,
                        &saved_crtc->mode);
        drmModeFreeCrtc(saved_crtc);
        saved_crtc = NULL;
    }
    for (int i = 0; i < 2; i++) {
        if (bufs[i].map) munmap(bufs[i].map, bufs[i].size);
        if (bufs[i].fb_id) drmModeRmFB(drmfd, bufs[i].fb_id);
        if (bufs[i].handle) {
            struct drm_mode_destroy_dumb destroy = { .handle = bufs[i].handle };
            ioctl(drmfd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
        }
    }
    if (conn) drmModeFreeConnector(conn);
    if (res) drmModeFreeResources(res);
    if (drmfd >= 0) {
        drmDropMaster(drmfd); /* release master before closing, if we had it */
        close(drmfd);
    }
}

static void on_signal(int sig) {
    (void)sig;
    running = 0; /* let the main loop exit cleanly and clean up */
}

/* ---- dumb buffer allocation -------------------------------------------- */

static int create_dumb_fb(buffer_t *b, uint32_t width, uint32_t height) {
    struct drm_mode_create_dumb creq = {
        .width = width,
        .height = height,
        .bpp = 32,
    };
    if (ioctl(drmfd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) {
        perror("DRM_IOCTL_MODE_CREATE_DUMB");
        return -1;
    }
    b->handle = creq.handle;
    b->pitch = creq.pitch;
    b->size = creq.size;

    /* Wrap the dumb buffer in a DRM framebuffer object so we can flip to it. */
    if (drmModeAddFB(drmfd, width, height, 24, 32, b->pitch, b->handle, &b->fb_id) < 0) {
        perror("drmModeAddFB");
        return -1;
    }

    struct drm_mode_map_dumb mreq = { .handle = b->handle };
    if (ioctl(drmfd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
        perror("DRM_IOCTL_MODE_MAP_DUMB");
        return -1;
    }
    b->map = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, drmfd, mreq.offset);
    if (b->map == MAP_FAILED) {
        perror("mmap dumb buffer");
        b->map = NULL;
        return -1;
    }
    return 0;
}

/* ---- pixel drawing (32bpp XRGB8888, the standard dumb-buffer format) --- */

static uint32_t g_pitch;
static uint8_t *g_target;
static uint32_t g_w, g_h;

static inline uint32_t pack_xrgb(uint8_t r, uint8_t g, uint8_t b) {
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
}

static inline void put_pixel(int x, int y, uint32_t color) {
    if (x < 0 || y < 0 || (uint32_t)x >= g_w || (uint32_t)y >= g_h) return;
    uint32_t *row = (uint32_t *)(g_target + (size_t)y * g_pitch);
    row[x] = color;
}

static void fill_rect(int x0, int y0, int w, int h, uint32_t color) {
    for (int y = y0; y < y0 + h; y++)
        for (int x = x0; x < x0 + w; x++)
            put_pixel(x, y, color);
}

static void fill_circle(int cx, int cy, int radius, uint32_t color) {
    int r2 = radius * radius;
    for (int y = -radius; y <= radius; y++) {
        int yy = y * y;
        if (yy > r2) continue;
        int dx = (int)sqrt((double)(r2 - yy));
        for (int x = -dx; x <= dx; x++)
            put_pixel(cx + x, cy + y, color);
    }
}

static void ring_circle(int cx, int cy, int radius, int thickness, uint32_t color) {
    int r2 = radius * radius;
    int inner = radius - thickness;
    int ir2 = inner > 0 ? inner * inner : 0;
    for (int y = -radius; y <= radius; y++) {
        for (int x = -radius; x <= radius; x++) {
            int d2 = x * x + y * y;
            if (d2 <= r2 && d2 >= ir2)
                put_pixel(cx + x, cy + y, color);
        }
    }
}

/* ---- page flip bookkeeping ---------------------------------------------- */

static volatile int flip_pending = 0;

static void flip_handler(int fd, unsigned int frame, unsigned int sec,
                          unsigned int usec, void *data) {
    (void)fd; (void)frame; (void)sec; (void)usec; (void)data;
    flip_pending = 0;
}

typedef struct { double x, y; } vec2;

int main(void) {
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    /* Open the DRM device. DRM_CLOEXEC keeps the fd from leaking to children. */
    drmfd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (drmfd < 0) {
        perror("open /dev/dri/card0");
        fprintf(stderr, "Are you root / in the 'video' or 'render' group?\n");
        return 1;
    }

    /* Explicitly claim DRM master. If X11/Wayland (or another DRM client)
     * already owns the display, this fails cleanly instead of racing pixel
     * writes the way fbeyes silently did on /dev/fb0. */
    if (drmSetMaster(drmfd) < 0) {
        fprintf(stderr, "drmSetMaster failed: %s\n", strerror(errno));
        fprintf(stderr,
            "Something else already owns the display (an X server, a Wayland\n"
            "compositor, or another DRM client). drmeyes needs exclusive\n"
            "access to a VT with nothing else controlling /dev/dri/card0.\n"
            "Switch to a free VT (Ctrl+Alt+F3) with no display manager on it,\n"
            "or stop your compositor, and try again.\n");
        close(drmfd);
        return 1;
    }

    /* Some systems expose multiple DRM nodes (card0 = integrated,
     * card1 = discrete, etc). We just use card0 for simplicity; a more
     * complete tool would enumerate /dev/dri/card* and try each. */

    res = drmModeGetResources(drmfd);
    if (!res) {
        perror("drmModeGetResources");
        cleanup();
        return 1;
    }

    /* Find the first connected connector (monitor actually plugged in). */
    for (int i = 0; i < res->count_connectors; i++) {
        drmModeConnector *c = drmModeGetConnector(drmfd, res->connectors[i]);
        if (c && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
            conn = c;
            break;
        }
        if (c) drmModeFreeConnector(c);
    }
    if (!conn) {
        fprintf(stderr, "No connected display found on /dev/dri/card0\n");
        cleanup();
        return 1;
    }

    /* Use the connector's preferred mode (usually native resolution). */
    drmModeModeInfo mode = conn->modes[0];
    for (int i = 0; i < conn->count_modes; i++) {
        if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED) {
            mode = conn->modes[i];
            break;
        }
    }
    fprintf(stderr, "Using mode %dx%d@%d\n", mode.hdisplay, mode.vdisplay, mode.vrefresh);

    /* Find an encoder/CRTC that can drive this connector. */
    drmModeEncoder *enc = NULL;
    if (conn->encoder_id) enc = drmModeGetEncoder(drmfd, conn->encoder_id);

    if (enc && enc->crtc_id) {
        crtc_id = enc->crtc_id;
    } else {
        /* Fall back: search all encoders this connector supports, and all
         * CRTCs each encoder supports, for one that's usable. */
        for (int i = 0; i < conn->count_encoders && !crtc_id; i++) {
            drmModeEncoder *e = drmModeGetEncoder(drmfd, conn->encoders[i]);
            if (!e) continue;
            for (int j = 0; j < res->count_crtcs; j++) {
                if (e->possible_crtcs & (1 << j)) {
                    crtc_id = res->crtcs[j];
                    break;
                }
            }
            drmModeFreeEncoder(e);
        }
    }
    if (enc) drmModeFreeEncoder(enc);
    if (!crtc_id) {
        fprintf(stderr, "No usable CRTC found for this connector\n");
        cleanup();
        return 1;
    }

    /* Save the current CRTC config so we can restore it on exit. */
    saved_crtc = drmModeGetCrtc(drmfd, crtc_id);

    uint32_t W = mode.hdisplay, H = mode.vdisplay;

    if (create_dumb_fb(&bufs[0], W, H) < 0 || create_dumb_fb(&bufs[1], W, H) < 0) {
        cleanup();
        return 1;
    }

    /* Set the initial mode, scanning out buffer 0. */
    if (drmModeSetCrtc(drmfd, crtc_id, bufs[0].fb_id, 0, 0,
                        &conn->connector_id, 1, &mode) < 0) {
        perror("drmModeSetCrtc");
        cleanup();
        return 1;
    }
    front = 0;

    srand((unsigned)time(NULL));
    uint32_t COL_BG      = pack_xrgb(30, 30, 34);
    uint32_t COL_WHITE   = pack_xrgb(245, 245, 245);
    uint32_t COL_OUTLINE = pack_xrgb(10, 10, 10);
    uint32_t COL_PUPIL   = pack_xrgb(15, 15, 20);

    int eye_r = (int)((W < H ? W : H) / 6);
    if (eye_r < 20) eye_r = 20;
    int pupil_r = eye_r / 3;
    int move_r = eye_r - pupil_r - eye_r / 8;
    int cy = H / 2;
    int cx1 = W / 2 - eye_r - eye_r / 2;
    int cx2 = W / 2 + eye_r + eye_r / 2;

    vec2 cur = {0, 0}, target = {0, 0};
    int frames_to_target = 0;

    drmEventContext evctx = {
        .version = DRM_EVENT_CONTEXT_VERSION,
        .page_flip_handler = flip_handler,
    };

    while (running) {
        int back = 1 - front;

        if (frames_to_target <= 0) {
            double angle = ((double)rand() / RAND_MAX) * 2.0 * M_PI;
            double mag = ((double)rand() / RAND_MAX) * move_r;
            target.x = cos(angle) * mag;
            target.y = sin(angle) * mag;
            frames_to_target = 40 + rand() % 80;
        } else {
            frames_to_target--;
        }
        cur.x += (target.x - cur.x) * 0.08;
        cur.y += (target.y - cur.y) * 0.08;

        /* Draw the next frame straight into the back buffer's dumb-buffer
         * memory (CPU writes, exactly like fbeyes — no GPU rendering). */
        g_target = bufs[back].map;
        g_pitch = bufs[back].pitch;
        g_w = W; g_h = H;

        fill_rect(0, 0, W, H, COL_BG);
        ring_circle(cx1, cy, eye_r, eye_r / 6 + 1, COL_OUTLINE);
        fill_circle(cx1, cy, eye_r - eye_r / 6, COL_WHITE);
        fill_circle(cx1 + (int)cur.x, cy + (int)cur.y, pupil_r, COL_PUPIL);
        ring_circle(cx2, cy, eye_r, eye_r / 6 + 1, COL_OUTLINE);
        fill_circle(cx2, cy, eye_r - eye_r / 6, COL_WHITE);
        fill_circle(cx2 + (int)cur.x, cy + (int)cur.y, pupil_r, COL_PUPIL);

        /* Ask the kernel to flip to the buffer we just drew, synced to
         * vblank — this is the real tear-free swap fbeyes could only fake. */
        flip_pending = 1;
        if (drmModePageFlip(drmfd, crtc_id, bufs[back].fb_id,
                             DRM_MODE_PAGE_FLIP_EVENT, NULL) < 0) {
            perror("drmModePageFlip");
            break;
        }

        /* Block until the flip event arrives (i.e. until vblank). */
        while (flip_pending && running) {
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(drmfd, &fds);
            struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
            int r = select(drmfd + 1, &fds, NULL, NULL, &tv);
            if (r < 0) {
                if (errno == EINTR) continue;
                perror("select");
                running = 0;
                break;
            }
            if (r == 0) continue; /* timeout, loop and check `running` */
            drmHandleEvent(drmfd, &evctx);
        }

        front = back;
    }

    cleanup();
    return 0;
}

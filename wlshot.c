/*
 * wlshot — minimal Wayland screenshot tool (zwlr_screencopy_manager_v1).
 *
 * Used only to verify find-my-mouse; writes a binary PPM (P6) to stdout or
 * to the file given as argv[1].
 *
 * Build: gcc -O2 -o wlshot wlshot.c wlr-screencopy-unstable-v1-protocol.c \
 *            -lwayland-client
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wlr-screencopy-unstable-v1-client-protocol.h"

struct Shot {
    struct wl_display *dpy;
    struct wl_shm *shm;
    struct zwlr_screencopy_manager_v1 *mgr;
    struct wl_output *out;
    struct zwlr_screencopy_frame_v1 *frame;
    struct wl_buffer *buf;
    uint32_t *data;
    int w, h, stride;
    int yinv, ready, failed;
    size_t size;
};

static void frame_buffer(void *d, struct zwlr_screencopy_frame_v1 *f,
                         uint32_t format, uint32_t w, uint32_t h,
                         uint32_t stride) {
    struct Shot *s = d;
    s->w = (int)w; s->h = (int)h; s->stride = (int)stride;
    s->size = (size_t)stride * h;
    int fd = memfd_create("wlshot", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)s->size) < 0) {
        fprintf(stderr, "wlshot: shm file: %s\n", strerror(errno));
        exit(1);
    }
    void *m = mmap(NULL, s->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { fprintf(stderr, "wlshot: mmap\n"); exit(1); }
    s->data = m;
    struct wl_shm_pool *pool = wl_shm_create_pool(s->shm, fd, (int32_t)s->size);
    s->buf = wl_shm_pool_create_buffer(pool, 0, w, h, (int)stride, format);
    wl_shm_pool_destroy(pool);
    close(fd);
    zwlr_screencopy_frame_v1_copy(f, s->buf);
}

static void frame_flags(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t flags) {
    (void)f;
    ((struct Shot *)d)->yinv = flags & 1;
}
static void frame_ready(void *d, struct zwlr_screencopy_frame_v1 *f,
                        uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec) {
    (void)f; (void)tv_sec_hi; (void)tv_sec_lo; (void)tv_nsec;
    ((struct Shot *)d)->ready = 1;
}
static void frame_failed(void *d, struct zwlr_screencopy_frame_v1 *f) {
    (void)f;
    ((struct Shot *)d)->failed = 1;
}
static void frame_damage(void *d, struct zwlr_screencopy_frame_v1 *f,
                         uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    (void)d; (void)f; (void)x; (void)y; (void)w; (void)h;
}
static const struct zwlr_screencopy_frame_v1_listener frame_listener = {
    .buffer = frame_buffer, .flags = frame_flags,
    .ready = frame_ready, .failed = frame_failed, .damage = frame_damage
};

static void reg_global(void *d, struct wl_registry *r, uint32_t name,
                       const char *iface, uint32_t ver) {
    struct Shot *s = d;
    if (!strcmp(iface, wl_shm_interface.name))
        s->shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, zwlr_screencopy_manager_v1_interface.name))
        s->mgr = wl_registry_bind(r, name, &zwlr_screencopy_manager_v1_interface,
                                  ver < 1 ? ver : 1);
    else if (!strcmp(iface, wl_output_interface.name) && !s->out)
        s->out = wl_registry_bind(r, name, &wl_output_interface, 1);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) {
    (void)d; (void)r; (void)n;
}
static const struct wl_registry_listener registry_listener = {
    .global = reg_global, .global_remove = reg_remove
};

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "-";
    struct Shot s;
    memset(&s, 0, sizeof s);
    s.dpy = wl_display_connect(NULL);
    if (!s.dpy) { fprintf(stderr, "wlshot: no wayland display\n"); return 1; }
    struct wl_registry *reg = wl_display_get_registry(s.dpy);
    wl_registry_add_listener(reg, &registry_listener, &s);
    wl_display_roundtrip(s.dpy);
    wl_display_roundtrip(s.dpy);
    if (!s.mgr || !s.shm || !s.out) {
        fprintf(stderr, "wlshot: missing screencopy support\n");
        return 1;
    }
    s.frame = zwlr_screencopy_manager_v1_capture_output(s.mgr, 0, s.out);
    zwlr_screencopy_frame_v1_add_listener(s.frame, &frame_listener, &s);
    while (!s.ready && !s.failed) {
        if (wl_display_dispatch(s.dpy) < 0) {
            fprintf(stderr, "wlshot: dispatch failed\n");
            return 1;
        }
    }
    if (s.failed) { fprintf(stderr, "wlshot: capture failed\n"); return 1; }

    FILE *f = strcmp(path, "-") ? fopen(path, "wb") : stdout;
    if (!f) { fprintf(stderr, "wlshot: %s: %s\n", path, strerror(errno)); return 1; }
    fprintf(f, "P6\n%d %d\n255\n", s.w, s.h);
    int bpp = s.stride / s.w;
    for (int y = 0; y < s.h; y++) {
        int row = s.yinv ? (s.h - 1 - y) : y;
        const unsigned char *p = (const unsigned char *)s.data + (size_t)row * s.stride;
        for (int x = 0; x < s.w; x++) {
            const unsigned char *q = p + (size_t)x * bpp;
            unsigned char rgb[3] = { q[2], q[1], q[0] };
            fwrite(rgb, 1, 3, f);
        }
    }
    if (f != stdout) fclose(f);
    return 0;
}

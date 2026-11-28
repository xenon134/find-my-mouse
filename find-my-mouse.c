/*
 * find-my-mouse — a tiny PowerToys-style "Find My Mouse" spotlight.
 *
 * Shows a full-screen overlay that dims everything except a bright spotlight
 * around the pointer.  The overlay's see-through (transmittance) profile is
 *
 *   v(x,y) = b + (1-b) * exp( -(((|x-px|^pi + |y-py|^pi) / s) ^ (p/pi)) )
 *
 * so the desktop shows through 100% under the pointer and drops to b far
 * away from it; the dim overlay's alpha is 1 - v.
 *
 * pi = 2 gives the circular form |dx|^2+|dy|^2 (outer exponent p/2);
 * pi < 1 (e.g. 0.36) bends the level sets into a 4-pointed starburst whose
 * spikes run along the axes.  Spotlight reach along the axes is s^(1/pi);
 * by default s is chosen so that reach stays ~141 px for any pi, and
 * --reach R sets that radius directly.
 *
 * Two backends, chosen at runtime:
 *
 *   Wayland — a zwlr_layer_shell_v1 surface on the "overlay" layer, anchored
 *             to all four edges, drawn into a wl_shm ARGB buffer with
 *             premultiplied per-pixel alpha.  The compositor blends it over
 *             the live desktop, so nothing is ever captured.  The pointer
 *             position comes from the surface's own wl_pointer enter/motion
 *             events (the overlay is the topmost thing on screen, so the
 *             pointer is already inside it the moment it maps).
 *
 *   X11     — an override-redirect ARGB window (or an XShape hole when there
 *             is no compositor), as before.
 *
 * Build:
 *   wayland-scanner client-header wlr-layer-shell-unstable-v1.xml \
 *       wlr-layer-shell-unstable-v1-client-protocol.h
 *   wayland-scanner private-code  wlr-layer-shell-unstable-v1.xml \
 *       wlr-layer-shell-unstable-v1-protocol.c
 *   gcc -O2 -Wall -o find-my-mouse find-my-mouse.c \
 *       wlr-layer-shell-unstable-v1-protocol.c \
 *       -lwayland-client -lX11 -lXext -lm
 *
 * Dismiss: click, press any key (Wayland: unless --no-grab), or move the
 * pointer more than --threshold px.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#define FADE_STEPS 10
#define FADE_MS    12 /* per step */

/* spotlight reach (px along the axes) that the default -s tracks */
#define DEFAULT_REACH 141.4213562

typedef struct {
    double p;          /* falloff exponent                                  */
    double pi;         /* inner exponent on |dx|,|dy| (2 = circular)        */
    double s;          /* scale (axis reach = s^(1/pi))                     */
    double b;          /* visibility floor far from the pointer             */
    int    follow;     /* spotlight tracks the pointer until click/key      */
    double dot_r;      /* white dot radius at the pointer (0 = off)         */
    double threshold;  /* dismiss when pointer moves this many px           */
    int    use_center; /* spotlight at screen center, ignore pointer        */
    int    pos_set;
    double pos_x, pos_y;
    long   delay_ms;
    int    no_fade;
    int    grab_keys;  /* Wayland: take exclusive keyboard focus            */
    int    force_x11;  /* skip the Wayland backend                          */
    const char *display;    /* X11 display                                  */
    const char *wl_display; /* Wayland display                              */
    int    quiet;
} Options;

static volatile sig_atomic_t g_stop = 0;
static void on_signal(int sig) { (void)sig; g_stop = 1; }

static void msleep(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* v(t): how much of the desktop shows through, t = |dx|^pi + |dy|^pi. */
static double vis_from_t(double t, const Options *o) {
    double u = pow(t / o->s, o->p / o->pi);
    return o->b + (1.0 - o->b) * exp(-u);
}

/* ---------------------------------------------------------------- the canvas */

typedef struct {
    uint32_t *px;   /* ARGB pixels: 0xAARRGGBB, RGB always black/white   */
    int w, h;
    float *lut;     /* overlay alpha (0..255) by t, t in [0, maxsum]     */
    long lut_n;
    double lut_h;   /* t step between LUT entries                        */
    double *col, *row; /* per-column / per-row |d|^pi scratch            */
    int premult;    /* write premultiplied alpha (Wayland wl_shm)        */
    float gain;     /* extra alpha multiplier, used for the fade         */
} Canvas;

static void canvas_init(Canvas *c, int W, int H, const Options *o, int premult) {
    c->w = W; c->h = H;
    c->px = NULL;
    c->premult = premult;
    c->gain = 1.0f;
    c->col = malloc(sizeof(double) * (size_t)W);
    c->row = malloc(sizeof(double) * (size_t)H);
    double maxsum = pow((double)(W > 1 ? W - 1 : 1), o->pi)
                  + pow((double)(H > 1 ? H - 1 : 1), o->pi);
    c->lut_n = 1L << 20;
    c->lut_h = maxsum / (double)(c->lut_n - 1);
    c->lut = malloc(sizeof(float) * (size_t)c->lut_n);
    if (!c->col || !c->row || !c->lut) {
        fprintf(stderr, "find-my-mouse: out of memory\n");
        exit(1);
    }
    for (long i = 0; i < c->lut_n; i++)
        c->lut[i] = (float)(255.0 * (1.0 - vis_from_t((double)i * c->lut_h, o)));
}

static void canvas_free(Canvas *c) {
    free(c->lut); free(c->col); free(c->row);
    c->lut = NULL; c->col = NULL; c->row = NULL;
}

static void canvas_render(Canvas *c, double px, double py, const Options *o) {
    const float g = c->gain;
    for (int x = 0; x < c->w; x++)
        c->col[x] = pow(fabs((double)x - px), o->pi);
    for (int y = 0; y < c->h; y++) {
        double rowt = pow(fabs((double)y - py), o->pi);
        uint32_t *out = c->px + (size_t)y * c->w;
        int near_y = o->dot_r > 0.0 && fabs((double)y - py) < o->dot_r + 1.0;
        for (int x = 0; x < c->w; x++) {
            double t = rowt + c->col[x];
            long idx = (long)(t / c->lut_h);
            if (idx >= c->lut_n) idx = c->lut_n - 1;
            if (idx < 0) idx = 0;
            float a8 = c->lut[idx];
            if (near_y) {
                double adx = fabs((double)x - px);
                if (adx < o->dot_r + 1.0) {
                    double ady = fabs((double)y - py);
                    double dr = sqrt(adx * adx + ady * ady);
                    if (dr < o->dot_r + 1.0) {
                        /* soft white dot, composited over the dim layer */
                        double wgt = (dr <= o->dot_r) ? 1.0
                                   : (o->dot_r + 1.0 - dr);
                        double ad = a8 / 255.0;
                        double aa = wgt + ad * (1.0 - wgt);
                        double cc = c->premult ? 255.0 * wgt
                                               : 255.0 * wgt / aa;
                        uint32_t A = (uint32_t)(g * aa * 255.0 + 0.5);
                        uint32_t C = (uint32_t)(c->premult ? g * cc + 0.5
                                                          : cc + 0.5);
                        if (C > 255u) C = 255u;
                        if (A > 255u) A = 255u;
                        out[x] = (A << 24) | (C << 16) | (C << 8) | C;
                        continue;
                    }
                }
            }
            uint32_t a = (uint32_t)(a8 * g + 0.5f);
            if (a > 255u) a = 255u;
            out[x] = a << 24;
        }
    }
}

/* ------------------------------------------------------------------- usage */

static void usage(FILE *out) {
    fputs(
"find-my-mouse — PowerToys-style \"Find My Mouse\" spotlight.\n"
"\n"
"Usage: find-my-mouse [options]\n"
"  -p, --exponent P   falloff exponent                  (default 14)\n"
"  -i, --pi EI        inner exponent on |dx|,|dy|       (default 2 = circular;\n"
"                     try 0.36 for a 4-point starburst)\n"
"  -s, --scale S      scale; axis reach = s^(1/pi)      (default: reach 141 px)\n"
"  -r, --reach R      spotlight radius in px, i.e. s = R^pi  (default 141)\n"
"  -b, --floor B      visibility far from the pointer   (default 0.4)\n"
"  -f, --follow       spotlight follows the pointer until click/key\n"
"  -t, --threshold N  dismiss when pointer moves > N px (default 10, 0 = off)\n"
"  -c, --center       spotlight at screen center instead of the pointer\n"
"      --pos X,Y      spotlight at a fixed position\n"
"      --dot R        white dot radius at the pointer   (default 3, 0 = off)\n"
"      --delay MS     wait MS milliseconds before showing\n"
"      --no-fade      skip fade in/out\n"
"      --no-grab      Wayland: don't take keyboard focus (click dismisses only)\n"
"      --x11          force the X11 backend\n"
"  -d, --display D    X11 display                       (default $DISPLAY)\n"
"  -q, --quiet        be silent\n"
"  -h, --help         this help\n"
"\n"
"See-through profile:\n"
"  v(x,y) = b + (1-b)*exp(-(((|x-px|^pi + |y-py|^pi)/s)^(p/pi)))\n"
"Dismiss: click, any key, or pointer movement (unless --follow / -t 0).\n"
"Backend: Wayland (wlr-layer-shell) when $WAYLAND_DISPLAY is set, else X11.\n",
    out);
}

/* ============================================================ X11 backend */

static void prop_cardinal(Display *dpy, Window w, Atom prop, long val) {
    XChangeProperty(dpy, w, prop, XA_CARDINAL, 32, PropModeReplace,
                    (unsigned char *)&val, 1);
}

static void prop_atoms(Display *dpy, Window w, Atom prop, Atom a, Atom b) {
    long v[2] = { (long)a, (long)b };
    XChangeProperty(dpy, w, prop, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)v, b == None ? 1 : 2);
}

static int compositor_running(Display *dpy, int screen) {
    char name[64];
    snprintf(name, sizeof name, "_NET_WM_CM_S%d", screen);
    Atom a = XInternAtom(dpy, name, True);
    return a != None && XGetSelectionOwner(dpy, a) != None;
}

static void set_opacity(Display *dpy, Window w, double frac) {
    Atom a = XInternAtom(dpy, "_NET_WM_WINDOW_OPACITY", False);
    long v = (long)(0xFFFFFFFFu * frac);
    prop_cardinal(dpy, w, a, v);
}

/* Fallback when there is no compositor: opaque window, hard-edged hole
 * (scanline spans, so it works for any pi) punched with XShape.         */
static void shape_hole(Display *dpy, Window win, int W, int H,
                       double px, double py, const Options *o) {
    double t_hole = o->s * pow(1.5, o->pi) * pow(log(2.0), o->pi / o->p);
    double reach = pow(t_hole, 1.0 / o->pi);
    Pixmap m = XCreatePixmap(dpy, win, W, H, 1);
    GC g = XCreateGC(dpy, m, 0, NULL);
    XSetForeground(dpy, g, 1);
    XFillRectangle(dpy, m, g, 0, 0, W, H);
    XSetForeground(dpy, g, 0);
    int y0 = (int)fmax(0.0, py - reach);
    int y1 = (int)fmin((double)H - 1, py + reach);
    for (int y = y0; y <= y1; y++) {
        double rem = t_hole - pow(fabs((double)y - py), o->pi);
        if (rem <= 0.0) continue;
        double halfw = pow(rem, 1.0 / o->pi);
        int xa = (int)fmax(0.0, px - halfw);
        int xb = (int)fmin((double)W - 1, px + halfw);
        if (xb < xa) continue;
        XFillRectangle(dpy, m, g, xa, y, xb - xa + 1, 1);
    }
    XShapeCombineMask(dpy, win, ShapeBounding, 0, 0, m, ShapeSet);
    XShapeCombineMask(dpy, win, ShapeInput, 0, 0, m, ShapeSet);
    XFreeGC(dpy, g);
    XFreePixmap(dpy, m);
}

static int run_x11(const Options *o) {
    Display *dpy = XOpenDisplay(o->display);
    if (!dpy) { fprintf(stderr, "find-my-mouse: cannot open display\n"); return 1; }
    int scr = DefaultScreen(dpy);
    Window root = RootWindow(dpy, scr);
    int W = DisplayWidth(dpy, scr);
    int H = DisplayHeight(dpy, scr);

    /* spotlight position */
    double px, py;
    if (o->pos_set)      { px = o->pos_x; py = o->pos_y; }
    else if (o->use_center) { px = W / 2.0; py = H / 2.0; }
    else {
        Window rr, cr; int rx, ry, wx, wy; unsigned msk;
        if (XQueryPointer(dpy, root, &rr, &cr, &rx, &ry, &wx, &wy, &msk)
                && rx >= 0 && rx < W && ry >= 0 && ry < H) {
            px = rx; py = ry;
        } else { px = W / 2.0; py = H / 2.0; }
    }
    if (!o->quiet)
        fprintf(stderr, "find-my-mouse: spotlight at (%.0f, %.0f) on %dx%d "
                "(pi=%.2f, s=%g, axis reach %.0f px)\n",
                px, py, W, H, o->pi, o->s, pow(o->s, 1.0 / o->pi));

    /* prefer a 32-bit ARGB visual (per-pixel alpha through the compositor);
     * fall back to an opaque window with a hard-edged XShape hole otherwise */
    XVisualInfo vinfo;
    int depth = 0;
    int have_argb = XMatchVisualInfo(dpy, scr, 32, TrueColor, &vinfo);
    if (have_argb) depth = 32;

    XSetWindowAttributes swa = { 0 };
    if (have_argb) {
        swa.colormap = XCreateColormap(dpy, root, vinfo.visual, AllocNone);
        swa.background_pixmap = None;
    } else {
        swa.background_pixel = BlackPixel(dpy, scr);
        if (!o->quiet && !compositor_running(dpy, scr))
            fprintf(stderr, "find-my-mouse: no compositing manager detected; "
                            "using a hard-edged hole (enable the xfwm4 "
                            "compositor for the smooth gradient)\n");
    }
    swa.override_redirect = True;
    swa.border_pixel = 0;
    swa.event_mask = ExposureMask | ButtonPressMask | KeyPressMask;

    Window win = XCreateWindow(dpy, root, 0, 0, W, H, 0, depth,
                               InputOutput,
                               have_argb ? vinfo.visual : DefaultVisual(dpy, scr),
                               CWOverrideRedirect | CWBorderPixel |
                               CWEventMask | (have_argb ? CWColormap :
                                                          CWBackPixel),
                               &swa);
    XStoreName(dpy, win, "find-my-mouse");
    XClassHint ch = { (char *)"find-my-mouse", (char *)"find-my-mouse" };
    XSetClassHint(dpy, win, &ch);
    prop_atoms(dpy, win, XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False),
               XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DOCK", False), None);
    prop_atoms(dpy, win, XInternAtom(dpy, "_NET_WM_STATE", False),
               XInternAtom(dpy, "_NET_WM_STATE_ABOVE", False), None);

    Canvas cv = { 0 };
    XImage *img = NULL;
    GC gc = XCreateGC(dpy, win, 0, NULL);
    if (have_argb) {
        canvas_init(&cv, W, H, o, 0);
        cv.px = malloc(sizeof(uint32_t) * (size_t)W * H);
        if (!cv.px) { fprintf(stderr, "find-my-mouse: out of memory\n"); return 1; }
        img = XCreateImage(dpy, vinfo.visual, 32, ZPixmap, 0,
                           (char *)cv.px, W, H, 32, 0);
        img->byte_order = LSBFirst;
        canvas_render(&cv, px, py, o);
    } else {
        shape_hole(dpy, win, W, H, px, py, o);
    }

    XMapRaised(dpy, win);
    XGrabKeyboard(dpy, win, True, GrabModeAsync, GrabModeAsync, CurrentTime);
    XFlush(dpy);

    if (!o->no_fade) {
        for (int i = 1; i <= FADE_STEPS; i++) {
            set_opacity(dpy, win, (double)i / FADE_STEPS);
            XFlush(dpy);
            msleep(FADE_MS);
        }
    }

    int done = 0;
    while (!done && !g_stop) {
        while (XPending(dpy) > 0) {
            XEvent ev;
            XNextEvent(dpy, &ev);
            if (ev.type == ButtonPress || ev.type == KeyPress) { done = 1; break; }
            if (ev.type == Expose && have_argb) {
                XPutImage(dpy, win, gc, img, 0, 0, 0, 0, W, H);
            }
        }
        if (done || g_stop) break;

        Window rr, cr; int rx, ry, wx, wy; unsigned msk;
        if (XQueryPointer(dpy, root, &rr, &cr, &rx, &ry, &wx, &wy, &msk)
                && rx >= 0 && rx < W && ry >= 0 && ry < H) {
            if (o->follow) {
                if ((double)rx != px || (double)ry != py) {
                    px = rx; py = ry;
                    if (have_argb) {
                        canvas_render(&cv, px, py, o);
                        XPutImage(dpy, win, gc, img, 0, 0, 0, 0, W, H);
                    } else {
                        shape_hole(dpy, win, W, H, px, py, o);
                    }
                    XFlush(dpy);
                }
            } else if (o->threshold > 0) {
                double dx = rx - px, dy = ry - py;
                if (dx * dx + dy * dy > o->threshold * o->threshold) { done = 1; break; }
            }
        }
        msleep(16);
    }

    if (!o->no_fade) {
        for (int i = FADE_STEPS - 1; i >= 0; i--) {
            set_opacity(dpy, win, (double)i / FADE_STEPS);
            XFlush(dpy);
            msleep(FADE_MS);
        }
    }
    XUngrabKeyboard(dpy, CurrentTime);
    XDestroyWindow(dpy, win);
    if (img) img->data = NULL; /* cv.px is freed below */
    if (img) XDestroyImage(img);
    free(cv.px);
    canvas_free(&cv);
    XFreeGC(dpy, gc);
    XCloseDisplay(dpy);
    return 0;
}

/* ======================================================== Wayland backend */

typedef struct Wl Wl;

struct Wl {
    struct wl_display   *dpy;
    struct wl_compositor *comp;
    struct wl_shm       *shm;
    struct zwlr_layer_shell_v1 *shell;
    struct wl_seat      *seat;
    struct wl_pointer   *ptr;
    struct wl_keyboard  *kbd;
    struct wl_output    *out;

    struct wl_surface  *surf;
    struct zwlr_layer_surface_v1 *lsurf;

    struct wl_buffer *buf[2];
    uint32_t *map[2];
    size_t    bsize[2];
    int       busy[2];
    int       nbuf;
    int       cur;

    int ow, oh, oscale;  /* output mode size + scale                  */
    int W, H;            /* surface size, surface-local px            */
    int bw, bh;          /* buffer size = W*scale, H*scale            */
    int scale;
    int configured;
    int want_draw;
    int have_pos;
    double px, py;       /* spotlight centre, in buffer px            */
    double ox, oy;       /* first pointer position, surface-local     */
    int quit;
    int warned;
    long last_draw;
    long t0;
    Canvas cv;
    const Options *o;
    int grab;
};

static void wl_buf_release(void *data, struct wl_buffer *b) {
    Wl *w = data;
    for (int i = 0; i < w->nbuf; i++)
        if (w->buf[i] == b) w->busy[i] = 0;
}
static const struct wl_buffer_listener wl_buf_listener = {
    .release = wl_buf_release
};

static void wl_drop_bufs(Wl *w) {
    for (int i = 0; i < w->nbuf; i++) {
        if (w->buf[i]) wl_buffer_destroy(w->buf[i]);
        if (w->map[i]) munmap(w->map[i], w->bsize[i]);
        w->buf[i] = NULL; w->map[i] = NULL;
        w->bsize[i] = 0;  w->busy[i] = 0;
    }
    w->nbuf = 0;
}

static int wl_make_buf(Wl *w, int i) {
    int stride = w->bw * 4;
    size_t size = (size_t)stride * (size_t)w->bh;
    int fd = memfd_create("find-my-mouse", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) < 0) { close(fd); return -1; }
    void *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { close(fd); return -1; }
    struct wl_shm_pool *pool = wl_shm_create_pool(w->shm, fd, (int32_t)size);
    w->buf[i] = wl_shm_pool_create_buffer(pool, 0, w->bw, w->bh, stride,
                                          WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (!w->buf[i]) { munmap(m, size); return -1; }
    w->map[i] = m;
    w->bsize[i] = size;
    w->busy[i] = 0;
    wl_buffer_add_listener(w->buf[i], &wl_buf_listener, w);
    return 0;
}

/* Non-blocking pump: dispatch whatever the socket has, never block. */
static int wl_pump(Wl *w, int timeout_ms) {
    struct wl_display *d = w->dpy;
    while (wl_display_prepare_read(d) != 0) {
        if (wl_display_dispatch_pending(d) < 0) return -1;
    }
    if (wl_display_flush(d) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(d);
        return -1;
    }
    struct pollfd p = { wl_display_get_fd(d), POLLIN, 0 };
    int rc = poll(&p, 1, timeout_ms);
    if (rc > 0) {
        if (wl_display_read_events(d) < 0) return -1;
    } else {
        wl_display_cancel_read(d);
        if (rc < 0 && errno != EINTR) return -1;
    }
    if (wl_display_dispatch_pending(d) < 0) return -1;
    return rc > 0 ? 1 : 0;
}

static int dbg_on(void) {
    static int v = -1;
    if (v < 0) v = getenv("FMM_DEBUG") != NULL;
    return v;
}
static long g_t0;
#define DBG(...) do { if (dbg_on()) { fprintf(stderr, "dbg[%4ldms]: ", \
    now_ms() - g_t0); fprintf(stderr, __VA_ARGS__); } } while (0)

static int wl_draw(Wl *w, double gain) {
    int i = -1;
    for (int k = 0; k < w->nbuf; k++) {
        int j = (w->cur + k) % w->nbuf;
        if (!w->busy[j]) { i = j; break; }
    }
    if (i < 0) return -1;
    w->cur = (i + 1) % w->nbuf;
    w->cv.px = w->map[i];
    w->cv.gain = (float)gain;
    canvas_render(&w->cv, w->px, w->py, w->o);
    wl_surface_attach(w->surf, w->buf[i], 0, 0);
    wl_surface_damage(w->surf, 0, 0, w->W, w->H);
    wl_surface_commit(w->surf);
    w->busy[i] = 1;
    wl_display_flush(w->dpy);
    w->last_draw = now_ms();
    DBG("draw buf=%d gain=%.2f at %.1f,%.1f\n", i, gain, w->px, w->py);
    return 0;
}

/* --- layer surface --- */

static void ls_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                         uint32_t serial, uint32_t width, uint32_t height) {
    Wl *w = data;
    zwlr_layer_surface_v1_ack_configure(ls, serial);

    int sc = w->oscale > 0 ? w->oscale : 1;
    int W = width  ? (int)width  : (w->ow ? w->ow / sc : 0);
    int H = height ? (int)height : (w->oh ? w->oh / sc : 0);
    if (W <= 0 || H <= 0) { W = 1920; H = 1080; }

    DBG("configure serial=%u %ux%u scale=%d\n", serial, width, height, sc);
    if (w->nbuf && W == w->W && H == w->H && sc == w->scale) {
        w->want_draw = 1;
        return;
    }

    wl_drop_bufs(w);
    canvas_free(&w->cv);
    w->scale = sc;
    w->W = W; w->H = H;
    w->bw = W * sc; w->bh = H * sc;
    canvas_init(&w->cv, w->bw, w->bh, w->o, 1);
    wl_surface_set_buffer_scale(w->surf, sc);

    for (int i = 0; i < 2; i++) {
        if (wl_make_buf(w, i) < 0) {
            fprintf(stderr, "find-my-mouse: cannot create wl_shm buffer\n");
            w->quit = 1;
            return;
        }
    }
    w->nbuf = 2;
    w->cur = 0;

    /* map with a fully transparent frame (memfd starts zeroed) */
    wl_surface_attach(w->surf, w->buf[0], 0, 0);
    wl_surface_damage(w->surf, 0, 0, w->W, w->H);
    wl_surface_commit(w->surf);
    w->busy[0] = 1;
    w->cur = 1;
    w->configured = 1;

    if (w->o->pos_set) {
        w->px = w->o->pos_x * sc; w->py = w->o->pos_y * sc;
        w->have_pos = 1; w->want_draw = 1;
    } else if (w->o->use_center) {
        w->px = w->bw / 2.0; w->py = w->bh / 2.0;
        w->have_pos = 1; w->want_draw = 1;
    }
    wl_display_flush(w->dpy);
}

static void ls_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
    (void)ls; ((Wl *)data)->quit = 1;
}

static const struct zwlr_layer_surface_v1_listener ls_listener = {
    .configure = ls_configure,
    .closed = ls_closed
};

/* --- pointer --- */

static void ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
                      struct wl_surface *s, wl_fixed_t sx, wl_fixed_t sy) {
    (void)p; (void)serial;
    Wl *w = data;
    if (s != w->surf) return;
    double x = wl_fixed_to_double(sx), y = wl_fixed_to_double(sy);
    DBG("pointer enter %.1f,%.1f\n", x, y);
    if (!w->have_pos) {
        w->ox = x; w->oy = y;
        w->px = x * w->scale; w->py = y * w->scale;
        w->have_pos = 1;
        w->want_draw = 1;
    } else if (w->o->follow) {
        w->px = x * w->scale; w->py = y * w->scale;
        w->want_draw = 1;
    }
}

static void ptr_leave(void *data, struct wl_pointer *p, uint32_t serial,
                      struct wl_surface *s) {
    (void)data; (void)p; (void)serial; (void)s;
}

static void ptr_motion(void *data, struct wl_pointer *p, uint32_t time,
                       wl_fixed_t sx, wl_fixed_t sy) {
    (void)p; (void)time;
    Wl *w = data;
    double x = wl_fixed_to_double(sx), y = wl_fixed_to_double(sy);
    DBG("pointer motion %.1f,%.1f\n", x, y);
    if (!w->have_pos) {
        w->ox = x; w->oy = y;
        w->px = x * w->scale; w->py = y * w->scale;
        w->have_pos = 1;
        w->want_draw = 1;
        return;
    }
    if (w->o->follow) {
        w->px = x * w->scale; w->py = y * w->scale;
        if (now_ms() - w->last_draw >= 8) w->want_draw = 1;
    } else if (w->o->threshold > 0) {
        double dx = x - w->ox, dy = y - w->oy;
        if (dx * dx + dy * dy > w->o->threshold * w->o->threshold) w->quit = 1;
    }
}

static void ptr_button(void *data, struct wl_pointer *p, uint32_t serial,
                       uint32_t time, uint32_t button, uint32_t state) {
    (void)p; (void)serial; (void)time; (void)button;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) ((Wl *)data)->quit = 1;
}

static void ptr_axis(void *data, struct wl_pointer *p, uint32_t time,
                     uint32_t axis, wl_fixed_t value) {
    (void)data; (void)p; (void)time; (void)axis; (void)value;
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = ptr_enter, .leave = ptr_leave, .motion = ptr_motion,
    .button = ptr_button, .axis = ptr_axis
};

/* --- keyboard --- */

static void kbd_keymap(void *data, struct wl_keyboard *k, uint32_t format,
                       int32_t fd, uint32_t size) {
    (void)data; (void)k; (void)format; (void)size;
    if (fd >= 0) close(fd);
}
static void kbd_enter(void *data, struct wl_keyboard *k, uint32_t serial,
                      struct wl_surface *s, struct wl_array *keys) {
    (void)data; (void)k; (void)serial; (void)s; (void)keys;
}
static void kbd_leave(void *data, struct wl_keyboard *k, uint32_t serial,
                      struct wl_surface *s) {
    (void)data; (void)k; (void)serial; (void)s;
}
static void kbd_key(void *data, struct wl_keyboard *k, uint32_t serial,
                    uint32_t time, uint32_t key, uint32_t state) {
    (void)k; (void)serial; (void)time; (void)key;
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) ((Wl *)data)->quit = 1;
}
static void kbd_modifiers(void *data, struct wl_keyboard *k, uint32_t serial,
                          uint32_t dep, uint32_t lat, uint32_t lock,
                          uint32_t grp) {
    (void)data; (void)k; (void)serial; (void)dep; (void)lat; (void)lock; (void)grp;
}
static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = kbd_keymap, .enter = kbd_enter, .leave = kbd_leave,
    .key = kbd_key, .modifiers = kbd_modifiers
};

/* --- seat / output / registry --- */

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    Wl *w = data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !w->ptr) {
        w->ptr = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(w->ptr, &pointer_listener, w);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && w->ptr) {
        wl_pointer_release(w->ptr);
        w->ptr = NULL;
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !w->kbd) {
        w->kbd = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(w->kbd, &keyboard_listener, w);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && w->kbd) {
        wl_keyboard_release(w->kbd);
        w->kbd = NULL;
    }
}
static void seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}
static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_caps, .name = seat_name
};

static void out_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                         int32_t pw, int32_t ph, int32_t subpixel,
                         const char *make, const char *model,
                         int32_t transform) {
    (void)data; (void)o; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model; (void)transform;
}
static void out_mode(void *data, struct wl_output *o, uint32_t flags,
                     int32_t width, int32_t height, int32_t refresh) {
    (void)o; (void)refresh;
    Wl *w = data;
    if (flags & WL_OUTPUT_MODE_CURRENT) { w->ow = width; w->oh = height; }
}
static void out_done(void *data, struct wl_output *o) { (void)data; (void)o; }
static void out_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)o;
    Wl *w = data;
    if (factor > 0) w->oscale = factor;
}
static const struct wl_output_listener output_listener = {
    .geometry = out_geometry, .mode = out_mode,
    .done = out_done, .scale = out_scale
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t ver) {
    Wl *w = data;
    if (!strcmp(iface, wl_compositor_interface.name))
        w->comp = wl_registry_bind(reg, name, &wl_compositor_interface,
                                   ver < 4 ? ver : 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        w->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name))
        w->shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface,
                                    ver < 4 ? ver : 4);
    else if (!strcmp(iface, wl_seat_interface.name) && !w->seat) {
        w->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                   ver < 3 ? ver : 3);
        wl_seat_add_listener(w->seat, &seat_listener, w);
    } else if (!strcmp(iface, wl_output_interface.name) && !w->out) {
        w->out = wl_registry_bind(reg, name, &wl_output_interface,
                                  ver < 2 ? ver : 2);
        wl_output_add_listener(w->out, &output_listener, w);
    }
}
static void reg_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener registry_listener = {
    .global = reg_global, .global_remove = reg_remove
};

static void wl_teardown(Wl *w) {
    if (w->lsurf) zwlr_layer_surface_v1_destroy(w->lsurf);
    if (w->surf)  wl_surface_destroy(w->surf);
    if (w->ptr)   wl_pointer_release(w->ptr);
    if (w->kbd)   wl_keyboard_release(w->kbd);
    if (w->seat)  wl_seat_destroy(w->seat);
    if (w->out)   wl_output_destroy(w->out);
    if (w->shell) zwlr_layer_shell_v1_destroy(w->shell);
    if (w->shm)   wl_shm_destroy(w->shm);
    if (w->comp)  wl_compositor_destroy(w->comp);
    canvas_free(&w->cv);
}

/* returns 0 on success, 1 if Wayland can't be used (try X11), 2 on error */
static int run_wayland(const Options *o) {
    Wl w;
    memset(&w, 0, sizeof w);
    w.o = o;
    w.grab = o->grab_keys;
    w.oscale = 1;
    g_t0 = now_ms();

    w.dpy = wl_display_connect(o->wl_display);
    if (!w.dpy) {
        if (!o->quiet)
            fprintf(stderr, "find-my-mouse: cannot connect to the Wayland display\n");
        return 1;
    }

    struct wl_registry *reg = wl_display_get_registry(w.dpy);
    wl_registry_add_listener(reg, &registry_listener, &w);
    wl_display_roundtrip(w.dpy);   /* globals */
    wl_display_roundtrip(w.dpy);   /* seat caps, output info */

    if (!w.comp || !w.shm || !w.shell) {
        if (!o->quiet)
            fprintf(stderr, "find-my-mouse: compositor lacks wlr-layer-shell "
                            "(needed for a full-screen overlay)\n");
        return 1;
    }
    if (!w.seat) {
        fprintf(stderr, "find-my-mouse: no wl_seat (no input devices?)\n");
        return 2;
    }

    w.surf = wl_compositor_create_surface(w.comp);
    w.lsurf = zwlr_layer_shell_v1_get_layer_surface(
        w.shell, w.surf, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
        "find-my-mouse");
    zwlr_layer_surface_v1_add_listener(w.lsurf, &ls_listener, &w);
    zwlr_layer_surface_v1_set_anchor(w.lsurf,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_size(w.lsurf, 0, 0);
    zwlr_layer_surface_v1_set_exclusive_zone(w.lsurf, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(w.lsurf,
        w.grab ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE
               : ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    wl_surface_commit(w.surf);          /* initial commit, no buffer */
    wl_display_flush(w.dpy);

    long t0 = now_ms();
    while (!w.configured && !w.quit && !g_stop) {
        if (wl_pump(&w, 250) < 0) {
            fprintf(stderr, "find-my-mouse: Wayland connection lost\n");
            return 2;
        }
        if (now_ms() - t0 > 5000) {
            fprintf(stderr, "find-my-mouse: compositor never configured the "
                            "overlay surface\n");
            return 2;
        }
    }
    if (w.quit || g_stop) { wl_teardown(&w); return 0; }

    if (!o->quiet) {
        fprintf(stderr, "find-my-mouse: spotlight on %dx%d "
                "(pi=%.2f, s=%g, axis reach %.0f px, wayland)\n",
                w.W, w.H, o->pi, o->s, pow(o->s, 1.0 / o->pi));
    }

    int faded = 0;
    while (!w.quit && !g_stop) {
        if (w.want_draw) {
            w.want_draw = 0;
            if (!faded && !o->no_fade) {
                faded = 1;
                for (int i = 1; i <= FADE_STEPS && !w.quit && !g_stop; i++) {
                    if (wl_draw(&w, (double)i / FADE_STEPS) == 0)
                        msleep(FADE_MS);
                    else
                        wl_pump(&w, 2);
                }
            } else {
                faded = 1;
                if (wl_draw(&w, 1.0) < 0) wl_pump(&w, 2);
            }
        }
        if (w.quit || g_stop) break;

        if (!w.have_pos) {
            if (now_ms() - t0 > 1500) {
                if (!w.warned) {
                    w.warned = 1;
                    if (!o->quiet)
                        fprintf(stderr, "find-my-mouse: no pointer event from "
                                        "the compositor; using the centre\n");
                }
                w.px = w.bw / 2.0; w.py = w.bh / 2.0;
                w.have_pos = 1;
                w.want_draw = 1;
                continue;
            }
            wl_pump(&w, 100);
            continue;
        }
        wl_pump(&w, 200);
    }

    if (!o->no_fade) {
        for (int i = FADE_STEPS - 1; i >= 0 && !w.quit && !g_stop; i--) {
            if (wl_draw(&w, (double)i / FADE_STEPS) == 0)
                msleep(FADE_MS);
            else
                wl_pump(&w, 2);
        }
    }
    if (w.surf) {
        wl_surface_attach(w.surf, NULL, 0, 0);
        wl_surface_commit(w.surf);
        wl_display_flush(w.dpy);
    }
    wl_display_roundtrip(w.dpy);
    wl_teardown(&w);
    wl_display_disconnect(w.dpy);
    return 0;
}

/* ===================================================================== main */

int main(int argc, char **argv) {
    Options o = { .p = 14.0, .pi = 2.0, .s = 0.0, .b = 0.4, .follow = 0,
                  .dot_r = 3.0, .threshold = 10.0, .use_center = 0,
                  .pos_set = 0, .pos_x = 0, .pos_y = 0, .delay_ms = 0,
                  .no_fade = 0, .grab_keys = 1, .force_x11 = 0,
                  .display = NULL, .wl_display = NULL, .quiet = 0 };
    int s_given = 0;
    double reach = 0.0;
    int reach_given = 0;

    static const struct option lo[] = {
        { "exponent",  required_argument, 0, 'p' },
        { "pi",        required_argument, 0, 'i' },
        { "scale",     required_argument, 0, 's' },
        { "reach",     required_argument, 0, 'r' },
        { "floor",     required_argument, 0, 'b' },
        { "follow",    no_argument,       0, 'f' },
        { "threshold", required_argument, 0, 't' },
        { "center",    no_argument,       0, 'c' },
        { "pos",       required_argument, 0,  1  },
        { "dot",       required_argument, 0,  2  },
        { "delay",     required_argument, 0,  3  },
        { "no-fade",   no_argument,       0,  4  },
        { "no-grab",   no_argument,       0,  5  },
        { "x11",       no_argument,       0,  6  },
        { "display",   required_argument, 0, 'd' },
        { "quiet",     no_argument,       0, 'q' },
        { "help",      no_argument,       0, 'h' },
        { 0, 0, 0, 0 }
    };
    int ci;
    while ((ci = getopt_long(argc, argv, "p:i:s:r:b:ft:cd:qh", lo, NULL)) != -1) {
        switch (ci) {
        case 'p': o.p = atof(optarg); break;
        case 'i': o.pi = atof(optarg); break;
        case 's': o.s = atof(optarg); s_given = 1; break;
        case 'r': reach = atof(optarg); reach_given = 1; break;
        case 'b': o.b = atof(optarg); break;
        case 'f': o.follow = 1; break;
        case 't': o.threshold = atof(optarg); break;
        case 'c': o.use_center = 1; break;
        case 1: if (sscanf(optarg, "%lf,%lf", &o.pos_x, &o.pos_y) != 2) {
                    fprintf(stderr, "find-my-mouse: bad --pos '%s'\n", optarg);
                    return 2;
                }
                o.pos_set = 1; break;
        case 2: o.dot_r = atof(optarg); break;
        case 3: o.delay_ms = atol(optarg); break;
        case 4: o.no_fade = 1; break;
        case 5: o.grab_keys = 0; break;
        case 6: o.force_x11 = 1; break;
        case 'd': o.display = optarg; break;
        case 'q': o.quiet = 1; break;
        case 'h': usage(stdout); return 0;
        default:  usage(stderr); return 2;
        }
    }
    /* default -s tracks a constant ~141 px axis reach for any pi */
    if (reach_given) o.s = pow(reach, o.pi);
    else if (!s_given) o.s = pow(DEFAULT_REACH, o.pi);
    if (o.p <= 0 || o.pi <= 0 || o.s <= 0 || o.b < 0 || o.b > 1) {
        fprintf(stderr, "find-my-mouse: need p>0, pi>0, s>0, 0<=b<=1\n");
        return 2;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    if (o.delay_ms > 0) msleep(o.delay_ms);

    const char *wl = getenv("WAYLAND_DISPLAY");
    if (!o.force_x11 && wl && *wl) {
        int rc = run_wayland(&o);
        if (rc == 0) return 0;
        if (rc == 2) return 1;
        if (!o.quiet)
            fprintf(stderr, "find-my-mouse: falling back to the X11 backend\n");
    }
    return run_x11(&o);
}

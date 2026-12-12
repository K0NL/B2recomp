/* [Recomps#1] Linux only: the vblanks of the monitor the game's window is on, for display.c's display lock (on Windows the
 * kernel's vblank of the window's monitor through D3DKMT; findings 122, 125, 143). A program that does not own the display
 * gets no such call on Linux, so the vblanks come from the window system the SDL window is on:
 *   Wayland: presentation times (wp_presentation). For a picture of ours the compositor tells at which vblank of the output
 *     the window is on it was shown (time, the output's vblank counter, its refresh period). A feedback is asked for the
 *     window's next picture whenever none is pending; from the answers this thread keeps a model of that output's vblanks
 *     (the newest vblank seen + the period measured over the last seconds) and hands display.c one vblank at every
 *     predicted time, also when no picture is shown (the period of a monitor is steady).
 *   X11: Present's vblank notifications (PresentNotifyMSC on the window, on a connection of our own): the X server's
 *     vblank counter and time of the CRTC the window is on, one notification per vblank.
 * libwayland-client / libxcb + libxcb-present are loaded at run time (SDL3 loads them the same way): nothing else is needed
 * from the system, and without them the game keeps its own clock as before.
 * Only presentation times the compositor marks as synchronised to the display's refresh (vsync) count as vblanks; a
 * compositor that repaints on a timer (WSLg's remote desktop) or a refresh that is not constant (variable refresh rate)
 * leaves the game on its own clock, as a monitor that is not k x 60 Hz does.
 * SSBU_VBLANK_SRC=wayland|x11|none chooses (default: the one of SDL's video driver). SSBU_VBLANK_LOG=<n>: the first n
 * answers, one line each. Test switches as on Windows: SSBU_VBLANK_GAP=<s>,<ms> (no vblank for <ms> once, <s> after the
 * start), SSBU_VBLANK_DRIFT=<s>,<percent>[,<s long>] (one vblank in 100/<percent> not counted); TEST ONLY (Wayland, for
 * WSL, whose compositor has no vblank): SSBU_VBLANK_SOFT=1 = presentation times that are not vsync'd count too;
 * SSBU_VBLANK_SIM=<Hz> = every answer is replaced by the newest vblank of a perfect <Hz> display (the whole lock can be
 * tried: 60, 59.94, 120 with frame_rate 120, 144 = no lock). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include <poll.h>
#include <dlfcn.h>
#include <windows.h>
#include <SDL3/SDL.h>

void lx_vb_state(LONG st); LONG lx_vb_get_state(void); void lx_vb_measured(double period); void lx_vb_period(double period);      /* display.c */
void lx_vb_tick(LONG64 steps, LONG64 t);

static int64_t mono_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec; }
static int g_log;                                      /* SSBU_VBLANK_LOG: answers still to print */
static int g_soft;                                     /* TEST SSBU_VBLANK_SOFT=1: lock to presentation times that are not vsync'd (WSLg's timer) */
static double g_sim;                                   /* TEST SSBU_VBLANK_SIM=<Hz>: each answer is replaced by the newest vblank of a perfect <Hz> display */

/* ---- the test switches, then display.c */
static int64_t g_gap_at, g_drift_at, g_drift_end;
static int g_gap_ms;
static LONG64 g_drift_every, g_drift_i;
static void tests_init(void) {
    const char *e = getenv("SSBU_VBLANK_GAP");
    int64_t now = mono_ns();
    if (e) { double s = atof(e); const char *c = strchr(e, ','); g_gap_ms = c ? atoi(c + 1) : 0; if (s > 0 && g_gap_ms > 0) g_gap_at = now + (int64_t)(s * 1e9); }
    e = getenv("SSBU_VBLANK_DRIFT");
    if (e) {
        double s = atof(e), pc = 0, len = 0;
        const char *c = strchr(e, ',');
        if (c) { pc = atof(c + 1); c = strchr(c + 1, ','); if (c) len = atof(c + 1); }
        if (s > 0 && pc > 0) { g_drift_every = (LONG64)(100.0 / pc + 0.5); g_drift_at = now + (int64_t)(s * 1e9); if (len > 0) g_drift_end = g_drift_at + (int64_t)(len * 1e9); }
    }
    e = getenv("SSBU_VBLANK_LOG");
    g_log = e ? atoi(e) : 0;
    e = getenv("SSBU_VBLANK_SOFT");
    g_soft = e && atoi(e) != 0;
    e = getenv("SSBU_VBLANK_SIM");
    g_sim = e ? atof(e) : 0;
    if (g_sim > 0) printf("display: SSBU_VBLANK_SIM=%s: the presentation times are those of a perfect %.3f Hz display (a test)\n", e, g_sim);
}
/* hands display.c `steps` vblanks, the newest at time t (CLOCK_MONOTONIC ns = QPC). 0 = not taken (a test gap began: the
 * caller counts them again with the next one, as the Windows thread counts the refreshes it slept through) */
static int tick(LONG64 steps, int64_t t) {
    int64_t now = mono_ns();
    if (g_gap_at && now >= g_gap_at) {
        g_gap_at = 0;
        printf("display: SSBU_VBLANK_GAP: the vblank source stops for %d ms (a test)\n", g_gap_ms);
        Sleep((DWORD)g_gap_ms);
        return 0;
    }
    if (g_drift_every && lx_vb_get_state() == 2 && now >= g_drift_at) {
        if (g_drift_end && now >= g_drift_end) { g_drift_every = 0; printf("display: SSBU_VBLANK_DRIFT: every vblank counted again (a test)\n"); }
        else {
            LONG64 keep = 0;
            if (!g_drift_i) printf("display: SSBU_VBLANK_DRIFT: one vblank in %lld is not counted from now (a test)\n", (long long)g_drift_every);
            for (LONG64 s = 0; s < steps; s++) if (++g_drift_i % g_drift_every) keep++;
            if (!keep) return 1;
            steps = keep;
        }
    }
    lx_vb_tick(steps, t);
    return 1;
}

/* ================================================================ Wayland: presentation times
 * The few libwayland-client names used, declared here (their ABI is stable; no wayland headers at build time). */
struct wl_proxy; struct wl_display; struct wl_event_queue;
struct wl_interface;
struct wl_message { const char *name, *signature; const struct wl_interface **types; };
struct wl_interface { const char *name; int version, method_count; const struct wl_message *methods; int event_count; const struct wl_message *events; };
typedef void (*wl_fn)(void);
static struct {
    struct wl_event_queue *(*create_queue)(struct wl_display *);
    void *(*create_wrapper)(void *);
    void (*wrapper_destroy)(void *);
    void (*set_queue)(struct wl_proxy *, struct wl_event_queue *);
    struct wl_proxy *(*marshal_flags)(struct wl_proxy *, uint32_t, const struct wl_interface *, uint32_t, uint32_t, ...);   /* libwayland 1.20+ */
    struct wl_proxy *(*marshal_ctor)(struct wl_proxy *, uint32_t, const struct wl_interface *, uint32_t, ...);            /* 1.10+ */
    int (*add_listener)(struct wl_proxy *, wl_fn *, void *);
    void (*destroy)(struct wl_proxy *);
    uint32_t (*version)(struct wl_proxy *);
    int (*roundtrip_queue)(struct wl_display *, struct wl_event_queue *);
    int (*dispatch_pending)(struct wl_display *, struct wl_event_queue *);
    int (*prepare_read)(struct wl_display *, struct wl_event_queue *);
    int (*read_events)(struct wl_display *);
    void (*cancel_read)(struct wl_display *);
    int (*flush)(struct wl_display *);
    int (*get_fd)(struct wl_display *);
    int (*get_error)(struct wl_display *);
    const struct wl_interface *registry_if, *surface_if, *output_if;
} W;
/* presentation-time.xml, version 1 (bound as 1: there a refresh that is not constant must be answered as 0) */
static const struct wl_interface *g_pt_types[10];     /* [7] wl_surface, [8] the feedback, [9] wl_output: filled at run time */
static const struct wl_message k_pres_req[2] = { {"destroy", "", g_pt_types}, {"feedback", "on", g_pt_types + 7} };
static const struct wl_message k_pres_ev[1] = { {"clock_id", "u", g_pt_types} };
static const struct wl_interface k_pres_if = { "wp_presentation", 1, 2, k_pres_req, 1, k_pres_ev };
static const struct wl_message k_fb_ev[3] = { {"sync_output", "o", g_pt_types + 9}, {"presented", "uuuuuuu", g_pt_types}, {"discarded", "", g_pt_types} };
static const struct wl_interface k_fb_if = { "wp_presentation_feedback", 1, 0, NULL, 3, k_fb_ev };

static struct {
    struct wl_display *dpy;
    struct wl_event_queue *q;
    struct wl_proxy *reg, *pres, *fb, *surface, *output, *out_seen;
    int clk, fb_pending, discarded, outputs;
} L;
/* the model of the output's vblanks: vblank m is at base_t + (m - base_m) * P. A presentation time within a quarter of a
 * refresh of its predicted vblank moves base_t a quarter of the way to it (the phase follows slowly: one late answer cannot
 * move the ticks); 3 in a row further off start the model again from the newest (another output, a mode change). P is
 * measured over the anchor's last seconds. */
typedef struct { double t; int64_t m; } Samp;
static struct {
    double P;                                          /* ns per refresh, 0 = not known yet */
    double base_t;                                     /* the model's vblank base_m (CLOCK_MONOTONIC ns) */
    int64_t base_m;
    int64_t first_t;
    uint32_t refresh;                                  /* the compositor's last refresh (ns), 0 = none */
    int seq_ok;                                        /* the compositor gives the output's vblank counter */
    int off_run;                                       /* answers in a row more than a quarter of a refresh off */
    LONG64 n, nzero, nvsync, nhw, njump, nout;
    Samp ring[64];                                     /* one anchor per 100 ms or more: the oldest is the long baseline */
    int ring_n, ring_i;
    double err_sum, err_max; LONG64 err_n;             /* |presented - predicted| since the last stats line */
    LONG64 stat_next;
} M;

static int64_t to_mono(int64_t t) {                    /* the presentation clock (clock_id) to CLOCK_MONOTONIC */
    if (L.clk == CLOCK_MONOTONIC) return t;
    struct timespec a, b;
    clock_gettime((clockid_t)L.clk, &a); clock_gettime(CLOCK_MONOTONIC, &b);
    return t + ((int64_t)b.tv_sec - (int64_t)a.tv_sec) * 1000000000 + (b.tv_nsec - a.tv_nsec);
}
static const char *window_display_name(void *w) {
    SDL_DisplayID d = SDL_GetDisplayForWindow((SDL_Window *)w);
    const char *n = d ? SDL_GetDisplayName(d) : NULL;
    return n && n[0] ? n : "?";
}
static void *g_sdl_window;
static void model_restart(int64_t t, int64_t m) { M.base_t = (double)t; M.base_m = m; M.ring_n = 0; M.off_run = 0; }
static void model_sample(int64_t t, uint32_t refresh, uint64_t seq, uint32_t flags) {
    M.n++;
    if (flags & 1) M.nvsync++;
    if (flags & 2) M.nhw++;
    if (!refresh) M.nzero++; else M.refresh = refresh;
    if (M.n == 1) { M.seq_ok = seq != 0; M.first_t = t; }
    else if (!seq && M.seq_ok) { M.seq_ok = 0; M.ring_n = 0; }      /* the counter stopped: count by time from here */
    if (M.P <= 0 && refresh) M.P = (double)refresh;
    double P = M.P;
    int64_t m = 0;
    double err = 0;
    const char *what = "";
    if (M.n == 1 || P <= 0) { model_restart(t, M.seq_ok ? (int64_t)seq : 0); what = ": the model starts here"; }
    else {
        m = M.seq_ok ? (int64_t)seq : M.base_m + llround(((double)t - M.base_t) / P);
        err = (double)t - M.base_t - (double)(m - M.base_m) * P;
        if (fabs(err) <= P / 4 && m >= M.base_m) {    /* on the model: the phase follows a quarter of the way */
            M.base_t += (double)(m - M.base_m) * P + err / 4;
            M.base_m = m;
            M.off_run = 0;
            M.err_sum += fabs(err); M.err_n++; if (fabs(err) > M.err_max) M.err_max = fabs(err);
        } else if (++M.off_run < 3) { M.nout++; what = ": off the model, left out"; }
        else {                                         /* 3 in a row: another output, a mode change, a counter that jumped */
            M.njump++;
            if (lx_vb_get_state() == 2 && M.njump <= 10)
                printf("display: the presentation times moved by %.2f ms (%lld vblanks counted): the vblank model starts again from the newest%s\n", err / 1e6, (long long)(m - M.base_m),
                       M.njump == 10 ? " (said 10 times: not again)" : "");
            model_restart(t, m);
            what = ": the model starts again here";
        }
    }
    if (g_log > 0) {
        g_log--;
        printf("display: presented at %.3f ms, refresh %u ns, vblank counter %llu, flags %u%s; predicted %+.3f ms off%s\n", (double)t / 1e6, refresh,
               (unsigned long long)seq, flags, flags & 1 ? " (vsync)" : "", err / 1e6, what);
    }
    if (M.off_run) return;
    if (!M.ring_n || M.base_t - M.ring[(M.ring_i - 1) & 63].t >= 1e8) {
        M.ring[M.ring_i & 63].t = M.base_t; M.ring[M.ring_i & 63].m = M.base_m; M.ring_i++;
        if (M.ring_n < 64) M.ring_n++;
    }
    const Samp *o = &M.ring[(M.ring_i - M.ring_n) & 63];
    if (M.base_t - o->t >= 1e9 && M.base_m > o->m) M.P = (M.base_t - o->t) / (double)(M.base_m - o->m);      /* the period over a second and more */
    LONG st = lx_vb_get_state();
    if (st == 1 && M.n >= 24 && M.nzero * 2 > M.n) {
        printf("display: Wayland output %s: the compositor gives no constant refresh (%lld of %lld presentation times without one: a variable refresh rate?): "
               "no display lock, our own clock paces the game\n", window_display_name(g_sdl_window), (long long)M.nzero, (long long)M.n);
        lx_vb_state(-1);
    } else if (st == 1 && M.n >= 24 && M.nvsync * 2 < M.n && !g_soft) {
        printf("display: Wayland output %s: the compositor's presentation times are not synchronised to the display's refresh (vsync in %lld of %lld: a timer, "
               "a remote desktop?): no display lock, our own clock paces the game\n", window_display_name(g_sdl_window), (long long)M.nvsync, (long long)M.n);
        lx_vb_state(-1);
    } else if (st == 1 && M.n >= 24 && M.P > 0 && t - M.first_t >= 400000000 && M.nzero * 10 <= M.n && (M.nout + 3 * M.njump) * 5 > M.n) {
        if (M.n >= 600) {                              /* a display's vblanks lie on one grid; these do not (a variable refresh rate?) */
            printf("display: Wayland output %s: the presentation times keep no steady refresh (%lld of %lld off the model, %lld new starts): no display lock, "
                   "our own clock paces the game\n", window_display_name(g_sdl_window), (long long)M.nout, (long long)M.n, (long long)M.njump);
            lx_vb_state(-1);
        }
    } else if (st == 1 && M.n >= 24 && M.P > 0 && t - M.first_t >= 400000000 && M.nzero * 10 <= M.n) {
        double span = (M.base_t - o->t) / 1e9;
        printf("display: Wayland output %s: refresh measured %.3f Hz from the compositor's presentation times (%lld pictures over %.2f s; the compositor says %.3f Hz; "
               "vblank counter %s; vsync %lld of %lld, hardware clock %lld)%s\n", window_display_name(g_sdl_window), 1e9 / M.P, (long long)M.n, (double)(t - M.first_t) / 1e9,
               M.refresh ? 1e9 / (double)M.refresh : 0.0, M.seq_ok ? (span >= 1.0 ? "given (period measured on it)" : "given") : "none (counted by time)",
               (long long)M.nvsync, (long long)M.n, (long long)M.nhw, M.nvsync * 2 < M.n ? "; SSBU_VBLANK_SOFT=1: locked although not vsync'd (a test)" : "");
        lx_vb_measured(M.P);
        M.stat_next = M.n + 600;
    } else if (st == 2) {
        lx_vb_period(M.P);
        if (M.n >= M.stat_next && M.err_n) {
            printf("display: vblank model: %lld presentation times, refresh %.4f Hz, predicted vblank %.3f ms off on average (at most %.3f), %lld left out, %lld new starts\n",
                   (long long)M.n, 1e9 / M.P, M.err_sum / (double)M.err_n / 1e6, M.err_max / 1e6, (long long)M.nout, (long long)M.njump);
            M.err_sum = M.err_max = 0; M.err_n = 0;
            M.stat_next = M.n + 18000;                 /* about every 5 minutes at 60 fps */
        }
    }
}
static void pres_clock(void *d, struct wl_proxy *p, uint32_t clk) { (void)d; (void)p; L.clk = (int)clk; }
static wl_fn k_pres_listener[1] = { (wl_fn)pres_clock };
static void fb_sync_output(void *d, struct wl_proxy *fb, struct wl_proxy *output) { (void)d; (void)fb; L.output = output; }
static void fb_presented(void *d, struct wl_proxy *fb, uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec, uint32_t refresh, uint32_t seq_hi, uint32_t seq_lo, uint32_t flags) {
    (void)d;
    W.destroy(fb);
    L.fb = NULL; L.fb_pending = 0;
    if (L.output && L.output != L.out_seen) { L.outputs++; L.out_seen = L.output; if (L.outputs > 1 && L.outputs <= 5) printf("display: the window is shown on another output now (%s)\n", window_display_name(g_sdl_window)); }
    int64_t t = to_mono((int64_t)(((uint64_t)sec_hi << 32) | sec_lo) * 1000000000 + (int64_t)nsec);
    uint64_t seq = (uint64_t)seq_hi << 32 | seq_lo;
    if (g_sim > 0) {                                   /* TEST: the newest vblank before this answer on an exact grid */
        static int64_t t0;
        int64_t now = mono_ns();
        double P = 1e9 / g_sim;
        if (!t0) t0 = now;
        int64_t k = (int64_t)floor((double)(now - t0) / P);
        t = t0 + llround((double)k * P); refresh = (uint32_t)llround(P); seq = 1000 + (uint64_t)k; flags = 1 | 2 | 4;
    }
    model_sample(t, refresh, seq, flags);
}
static void fb_discarded(void *d, struct wl_proxy *fb) { (void)d; W.destroy(fb); L.fb = NULL; L.fb_pending = 0; L.discarded++; }
static wl_fn k_fb_listener[3] = { (wl_fn)fb_sync_output, (wl_fn)fb_presented, (wl_fn)fb_discarded };
static void reg_global(void *d, struct wl_proxy *reg, uint32_t name, const char *iface, uint32_t ver) {
    (void)d; (void)ver;
    if (L.pres || strcmp(iface, "wp_presentation")) return;
    L.pres = W.marshal_flags ? W.marshal_flags(reg, 0, &k_pres_if, 1, 0, name, k_pres_if.name, 1u, NULL)
                             : W.marshal_ctor(reg, 0, &k_pres_if, 1, name, k_pres_if.name, 1u, NULL);
    if (L.pres) W.add_listener(L.pres, k_pres_listener, NULL);
}
static void reg_remove(void *d, struct wl_proxy *reg, uint32_t name) { (void)d; (void)reg; (void)name; }
static wl_fn k_reg_listener[2] = { (wl_fn)reg_global, (wl_fn)reg_remove };
static void ask_feedback(void) {
    uint32_t v = W.version(L.pres);
    L.fb = W.marshal_flags ? W.marshal_flags(L.pres, 1, &k_fb_if, v, 0, L.surface, NULL) : W.marshal_ctor(L.pres, 1, &k_fb_if, v, L.surface, NULL);
    if (L.fb) { W.add_listener(L.fb, k_fb_listener, NULL); L.fb_pending = 1; }
}
/* waits for our queue's events until `until` (CLOCK_MONOTONIC ns), the way libwayland wants several threads to read one
 * connection (SDL's window thread reads it too): prepare, flush, poll, read or cancel, dispatch. -1 = the connection failed. */
static int wl_pump(int64_t until) {
    while (W.prepare_read(L.dpy, L.q) != 0) if (W.dispatch_pending(L.dpy, L.q) < 0) return -1;
    W.flush(L.dpy);
    int64_t left = until - mono_ns();
    if (left < 0) left = 0;
    struct timespec ts = { (time_t)(left / 1000000000), (long)(left % 1000000000) };
    struct pollfd p = { W.get_fd(L.dpy), POLLIN, 0 };
    int r = ppoll(&p, 1, &ts, NULL);
    if (r > 0 && (p.revents & POLLIN)) { if (W.read_events(L.dpy) < 0) return -1; }
    else { W.cancel_read(L.dpy); if (r > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1; }
    return W.dispatch_pending(L.dpy, L.q) < 0 ? -1 : 0;
}
static const char *wl_source(void *w) {
    void *lib = dlopen("libwayland-client.so.0", RTLD_NOW | RTLD_NOLOAD);
    if (!lib) lib = dlopen("libwayland-client.so.0", RTLD_NOW);
    if (!lib) return "libwayland-client.so.0 not loaded";
#define WSYM(f, n) (*(void **)&W.f = dlsym(lib, n))
    WSYM(create_queue, "wl_display_create_queue"); WSYM(create_wrapper, "wl_proxy_create_wrapper"); WSYM(wrapper_destroy, "wl_proxy_wrapper_destroy");
    WSYM(set_queue, "wl_proxy_set_queue"); WSYM(marshal_flags, "wl_proxy_marshal_flags"); WSYM(marshal_ctor, "wl_proxy_marshal_constructor_versioned");
    WSYM(add_listener, "wl_proxy_add_listener"); WSYM(destroy, "wl_proxy_destroy"); WSYM(version, "wl_proxy_get_version");
    WSYM(roundtrip_queue, "wl_display_roundtrip_queue"); WSYM(dispatch_pending, "wl_display_dispatch_queue_pending");
    WSYM(prepare_read, "wl_display_prepare_read_queue"); WSYM(read_events, "wl_display_read_events"); WSYM(cancel_read, "wl_display_cancel_read");
    WSYM(flush, "wl_display_flush"); WSYM(get_fd, "wl_display_get_fd"); WSYM(get_error, "wl_display_get_error");
    WSYM(registry_if, "wl_registry_interface"); WSYM(surface_if, "wl_surface_interface"); WSYM(output_if, "wl_output_interface");
#undef WSYM
    if (!W.create_queue || !W.create_wrapper || !W.wrapper_destroy || !W.set_queue || (!W.marshal_flags && !W.marshal_ctor) || !W.add_listener || !W.destroy || !W.version ||
        !W.roundtrip_queue || !W.dispatch_pending || !W.prepare_read || !W.read_events || !W.cancel_read || !W.flush || !W.get_fd || !W.get_error ||
        !W.registry_if || !W.surface_if || !W.output_if)
        return "libwayland-client lacks a function this needs (older than 1.10?)";
    g_pt_types[7] = W.surface_if; g_pt_types[8] = &k_fb_if; g_pt_types[9] = W.output_if;
    SDL_PropertiesID pr = SDL_GetWindowProperties((SDL_Window *)w);
    L.dpy = SDL_GetPointerProperty(pr, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, NULL);
    L.surface = SDL_GetPointerProperty(pr, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, NULL);
    if (!L.dpy || !L.surface) return "SDL gives no Wayland display or surface for the window";
    L.clk = CLOCK_MONOTONIC;
    L.q = W.create_queue(L.dpy);
    void *wrap = L.q ? W.create_wrapper(L.dpy) : NULL;  /* the registry is made on our own queue: SDL's events stay SDL's */
    if (!wrap) return "no event queue of our own";
    W.set_queue(wrap, L.q);
    L.reg = W.marshal_flags ? W.marshal_flags(wrap, 1, W.registry_if, W.version(wrap), 0, NULL) : W.marshal_ctor(wrap, 1, W.registry_if, W.version(wrap), NULL);
    W.wrapper_destroy(wrap);
    if (!L.reg) return "no registry";
    W.add_listener(L.reg, k_reg_listener, NULL);
    if (W.roundtrip_queue(L.dpy, L.q) < 0) return "the Wayland connection failed";
    if (!L.pres) return "the compositor has no presentation times (wp_presentation)";
    if (W.roundtrip_queue(L.dpy, L.q) < 0) return "the Wayland connection failed";
    printf("display: vblank source: the compositor's presentation times (wp_presentation, clock %d) for the window's pictures; the refresh is measured from the first ones\n", L.clk);
    lx_vb_state(1);
    int64_t t_pub = 0;
    for (;;) {
        if (!L.fb_pending) ask_feedback();
        int64_t now = mono_ns(), until = now + 50000000;
        if (M.P > 0 && M.n) {                          /* wake just after the next predicted vblank */
            double nx = M.base_t + (floor(((double)now - M.base_t) / M.P) + 1.0) * M.P;
            if (nx < (double)until) until = (int64_t)nx + 1;
        }
        if (wl_pump(until) < 0) return "the Wayland connection failed";
        LONG st = lx_vb_get_state();
        if (st == -1) return NULL;                     /* none (said in model_sample) */
        if (st != 2 || M.P <= 0) continue;
        now = mono_ns();
        int64_t tj = (int64_t)(M.base_t + floor(((double)now - M.base_t) / M.P) * M.P);      /* the newest vblank by the model */
        if (!t_pub) { if (tick(1, tj)) t_pub = tj; continue; }
        LONG64 steps = llround((double)(tj - t_pub) / M.P);
        if (steps >= 1 && tick(steps, tj)) t_pub = tj;
    }
}

/* ================================================================ X11: Present's vblank notifications
 * The libxcb / libxcb-present names used, declared here (stable ABI; no xcb headers at build time). */
typedef struct xcb_connection_t xcb_connection_t;
typedef struct { unsigned int sequence; } xcb_cookie_t;
typedef struct { uint8_t response_type, pad0; uint16_t sequence; uint32_t length; uint8_t present, major_opcode, first_event, first_error; } XcbExtReply;
typedef struct { uint8_t response_type, pad0; uint16_t sequence; uint32_t length; uint32_t major, minor; } XcbPresentVersion;
typedef struct __attribute__((packed)) {               /* xcb_present_complete_notify_event_t (full_sequence inserted by libxcb at byte 32) */
    uint8_t response_type, extension; uint16_t sequence; uint32_t length; uint16_t event_type; uint8_t kind, mode;
    uint32_t event, window, serial; uint64_t ust; uint32_t full_sequence; uint64_t msc;
} XcbCompleteNotify;
static struct {
    xcb_connection_t *(*connect)(const char *, int *);
    int (*has_error)(xcb_connection_t *);
    uint32_t (*generate_id)(xcb_connection_t *);
    int (*flush)(xcb_connection_t *);
    void *(*poll_for_event)(xcb_connection_t *);
    int (*get_fd)(xcb_connection_t *);
    const XcbExtReply *(*get_ext)(xcb_connection_t *, void *);
    void *(*request_check)(xcb_connection_t *, xcb_cookie_t);
    void *present_id;
    xcb_cookie_t (*version)(xcb_connection_t *, uint32_t, uint32_t);
    XcbPresentVersion *(*version_reply)(xcb_connection_t *, xcb_cookie_t, void **);
    xcb_cookie_t (*select_input)(xcb_connection_t *, uint32_t, uint32_t, uint32_t);
    xcb_cookie_t (*notify_msc)(xcb_connection_t *, uint32_t, uint32_t, uint64_t, uint64_t, uint64_t);
} X;
static const char *x11_source(void *w) {
    void *lx = dlopen("libxcb.so.1", RTLD_NOW), *lp = dlopen("libxcb-present.so.0", RTLD_NOW);
    if (!lx) return "libxcb.so.1 not found";
    if (!lp) return "libxcb-present.so.0 not found";
#define XSYM(l, f, n) (*(void **)&X.f = dlsym(l, n))
    XSYM(lx, connect, "xcb_connect"); XSYM(lx, has_error, "xcb_connection_has_error"); XSYM(lx, generate_id, "xcb_generate_id"); XSYM(lx, flush, "xcb_flush");
    XSYM(lx, poll_for_event, "xcb_poll_for_event"); XSYM(lx, get_fd, "xcb_get_file_descriptor"); XSYM(lx, get_ext, "xcb_get_extension_data");
    XSYM(lx, request_check, "xcb_request_check"); XSYM(lp, present_id, "xcb_present_id"); XSYM(lp, version, "xcb_present_query_version");
    XSYM(lp, version_reply, "xcb_present_query_version_reply"); XSYM(lp, select_input, "xcb_present_select_input_checked"); XSYM(lp, notify_msc, "xcb_present_notify_msc");
#undef XSYM
    if (!X.connect || !X.has_error || !X.generate_id || !X.flush || !X.poll_for_event || !X.get_fd || !X.get_ext || !X.request_check || !X.present_id ||
        !X.version || !X.version_reply || !X.select_input || !X.notify_msc)
        return "libxcb / libxcb-present lack a function this needs";
    uint32_t win = (uint32_t)SDL_GetNumberProperty(SDL_GetWindowProperties((SDL_Window *)w), SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
    if (!win) return "SDL gives no X11 window";
    xcb_connection_t *c = X.connect(NULL, NULL);     /* a connection of our own, to the display SDL uses ($DISPLAY) */
    if (!c || X.has_error(c)) return "no connection to the X server";
    const XcbExtReply *ext = X.get_ext(c, X.present_id);
    if (!ext || !ext->present) return "the X server has no Present extension";
    uint8_t opcode = ext->major_opcode;
    XcbPresentVersion *v = X.version_reply(c, X.version(c, 1, 2), NULL);
    if (!v) return "Present: no version answer";
    printf("display: vblank source: the X server's vblank notifications for the window (Present %u.%u); the refresh is measured from the first 24\n", v->major, v->minor);
    free(v);
    void *err = X.request_check(c, X.select_input(c, X.generate_id(c), win, 2 /* XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY */));
    if (err) { free(err); return "Present: the window's notifications were refused"; }
    uint32_t serial = 1;
    X.notify_msc(c, win, serial, 0, 0, 0);           /* target 0: at once, with the counter now */
    X.flush(c);
    lx_vb_state(1);
    int64_t first[24], prev_t = 0, last_ev = mono_ns(), t_start = last_ev, ask_at = 0, stuck_since = 0;
    uint64_t prev_msc = 0;
    int nfirst = 0, said_slow = 0, rounds = 0;
    double P = 0;
    for (;;) {
        void *ev = X.poll_for_event(c);
        if (!ev) {
            if (X.has_error(c)) return "the X connection of the vblank source failed";
            int64_t now = mono_ns();
            struct pollfd p = { X.get_fd(c), POLLIN, 0 };
            int ms = ask_at ? (int)((ask_at - now) / 1000000) + 1 : 100;
            if (poll(&p, 1, ms < 1 ? 1 : ms > 100 ? 100 : ms) > 0) continue;
            now = mono_ns();
            if (ask_at && now >= ask_at) {             /* the answer before had no new vblank: ask again now */
                ask_at = 0;
                X.notify_msc(c, win, ++serial, prev_msc + 1, 0, 0);
                X.flush(c);
            } else if (now - last_ev > 1000000000) {   /* no notification for a second (window unmapped, screen off): ask again, at once */
                X.notify_msc(c, win, ++serial, 0, 0, 0);
                X.flush(c);
                last_ev = now;
            }
            if (lx_vb_get_state() == 1 && !said_slow && now - t_start > 5000000000) {
                said_slow = 1;
                printf("display: the X server's vblank notifications are not regular after 5 s (%d of 24 intervals): no display lock yet\n", nfirst);
            }
            continue;
        }
        const XcbCompleteNotify *e = ev;
        if ((e->response_type & 0x7f) == 35 && e->extension == opcode && e->event_type == 1 /* CompleteNotify */ && e->kind == 1 /* NotifyMSC */ && e->window == win) {
            int64_t now = mono_ns(), t = e->ust ? (int64_t)e->ust * 1000 : now;
            uint64_t msc = e->msc;
            last_ev = now;
            if (g_log > 0) { g_log--; printf("display: X11 vblank counter %llu at %.3f ms (received %.3f ms later)\n", (unsigned long long)msc, (double)t / 1e6, (double)(now - t) / 1e6); }
            if (prev_msc && msc <= prev_msc) {         /* answered before the vblank asked for (seen with Xwayland): not a vblank */
                if (!stuck_since) stuck_since = now;
                if (lx_vb_get_state() == 1 && now - stuck_since > 3000000000) {
                    free(ev);
                    return "the X server answers every vblank request at once with the same counter (Xwayland with a window it does not present itself?)";
                }
                ask_at = now + 50000000;               /* never in a loop: ask again in 50 ms */
                free(ev);
                continue;
            }
            stuck_since = 0; ask_at = 0;
            int took = 1;
            if (prev_msc && msc > prev_msc) {
                int64_t dm = (int64_t)(msc - prev_msc), dt = t - prev_t;
                LONG st = lx_vb_get_state();
                if (st == 1) {                         /* the first 24 single intervals: their median is the refresh period */
                    if (dm == 1 && dt > 0 && dt < 50000000) first[nfirst++] = dt;
                    if (nfirst == 24) {
                        for (int i = 1; i < 24; i++) { int64_t x = first[i]; int k = i; while (k > 0 && first[k - 1] > x) { first[k] = first[k - 1]; k--; } first[k] = x; }
                        double med = (double)(first[11] + first[12]) / 2.0;
                        int near = 0;
                        for (int i = 0; i < 24; i++) near += fabs((double)first[i] - med) < med * 0.05;
                        if (near >= 20) {                      /* a display's refresh: (nearly) all intervals alike */
                            P = med;
                            printf("display: X11 screen %s: refresh measured %.3f Hz (median of 24 vblank intervals: %.3f ms, shortest %.3f, longest %.3f)\n", window_display_name(w), 1e9 / P,
                                   P / 1e6, (double)first[0] / 1e6, (double)first[23] / 1e6);
                            lx_vb_measured(P);
                        } else if (++rounds < 5) nfirst = 0;   /* not regular (Xwayland's own timing?): measure again */
                        else {
                            free(ev);
                            printf("display: X11 screen %s: the vblank intervals are not regular (%d of 24 within 5 %% of the median %.3f ms, 5 times): not a display's refresh\n",
                                   window_display_name(w), near, med / 1e6);
                            return "irregular vblank notifications";
                        }
                    }
                } else if (st == 2 && dt > 0) {       /* the slow average, as the Windows thread keeps it */
                    double r = (double)dt / P / (double)dm;
                    if (dm <= 4 && r > 0.9 && r < 1.1) { P += ((double)dt / (double)dm - P) * 0.01; lx_vb_period(P); }
                }
                took = tick(dm, t);
            }
            if (took || !prev_msc) { prev_msc = msc; prev_t = t; }
            X.notify_msc(c, win, ++serial, msc + 1, 0, 0);      /* the next vblank */
            X.flush(c);
        }
        free(ev);
    }
}

/* display.c's vblank thread on Linux */
DWORD lx_vblank_source(void *window) {
    const char *want = getenv("SSBU_VBLANK_SRC"), *drv = SDL_GetCurrentVideoDriver(), *why = NULL;
    tests_init();
    g_sdl_window = window;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);      /* best effort, as on Windows */
    if (!want) want = drv ? drv : "";
    if (!window) why = "no window";
    else if (!strcmp(want, "wayland")) why = wl_source(window);
    else if (!strcmp(want, "x11")) why = x11_source(window);
    else why = !strcmp(want, "none") ? "SSBU_VBLANK_SRC=none" : "SDL's video driver is neither Wayland nor X11";
    if (why) {                                          /* NULL: the source decided there is none and said why */
        printf("display: no vblank source (%s): the refresh clock %s our own clock, on-screen times are not measured\n", why, lx_vb_get_state() == 2 ? "goes back to" : "stays");
        lx_vb_state(-1);
    }
    return 0;
}

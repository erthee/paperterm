/*
 * paperterm — a terminal that behaves like a long sheet of paper.
 *
 * Two things differ from a normal terminal here:
 *
 *  1. The terminal (VTE) lives inside a GtkScrolledWindow with pixel scroll
 *     units, so GTK's built-in one-finger touch panning moves the sheet 1:1
 *     with the finger and glides to a stop (kinetic), instead of selecting
 *     text.
 *
 *  2. New lines do not teleport the view.  VTE's own "jump to bottom on
 *     output" is switched off and we drive the scroll adjustment ourselves on
 *     the frame clock, easing it toward the bottom.  VTE renders at sub-row
 *     pixel offsets (scroll_delta is a double, scroll_delta_pixel() rounds),
 *     so the sheet rolls up continuously — a press with rollers, not a pager.
 *
 * PAPERTERM_DEBUG=1 logs every animation frame to stderr.
 */
#include <gtk/gtk.h>
#include <vte/vte.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>

static const char *NORMAL[8] = {
  "#333333", "#ff5773", "#ddbd40", "#ff8a40",
  "#aa8aa6", "#dd57a6", "#aabd73", "#c6fced"
};
static const char *BRIGHT[8] = {
  "#666666", "#ff8aa6", "#fff073", "#ffbd73",
  "#ddbdd9", "#ff8ad9", "#ddf0a6", "#f9ffff"
};

/* how quickly the sheet catches up to new output: a backlog of ROLL_TAU
 * seconds' worth is consumed per second of rolling */
#define ROLL_TAU      0.080   /* default; PAPERTERM_TAU overrides */
/* belt speed limits, px/s: slow enough to read, fast enough to keep up */
#define ROLL_MIN_SPEED 200.0
#define ROLL_MAX_SPEED 3600.0
/* stop easing when this close (pixels) and land exactly on the bottom */
#define ROLL_SNAP_PX  0.35
/* how far the view may drift and still count as "pinned to the bottom" */
#define BOTTOM_SLOP   2.5
/* VTE re-pins the view to the bottom whenever long(scroll_delta) == insert_delta,
 * which would teleport it on every new line.  Resting this many pixels short of
 * the bottom keeps the last row in view while making VTE consider us "not at the
 * bottom", so the roll below is the only thing that moves the sheet. */
#define FOLLOW_BIAS   1.0

typedef struct {
    GtkAdjustment *adj;
    double our_value;    /* last value we wrote; anything else moved it */
    double last_target;  /* bottom (in px) seen on the previous frame */
    gboolean following;  /* are we pinned to the bottom? */
    gboolean debug;
    double last_frame_s;
    GtkWidget *term;     /* the VTE widget whose pixels we harvest */
    gboolean painted;    /* a frame was painted since the last harvest */
} RollState;

/* ---- ink and water -------------------------------------------------------
 * ghost: the previous frames, kept as a slowly decaying image and added back
 *        under the new one, so moving text leaves a faint trail (phosphor,
 *        wet ink).  noise: a tile of grain with a few short vertical dashes,
 *        drifting up with the sheet so the whole surface reads as falling
 *        water rather than a still screen. */
#define GHOST_GAIN    0.22   /* how strongly the trail is added back */
#define NOISE_DRIFT   0.35   /* grain moves this fraction of the sheet's speed */

typedef struct {
    cairo_surface_t *ghost;
    cairo_surface_t *tmp;
    cairo_pattern_t *noise;
    int w, h;
    double decay;        /* per-frame ghost decay; 0 disables ghosting */
    double gain;         /* how strongly the trail is added back */
    double noise_alpha;  /* grain opacity; 0 disables grain */
    double noise_off;    /* px the grain has drifted up */
    double last_s;       /* last paint, used to drop stale trails when idle */
} FxState;

static double roll_tau = ROLL_TAU;

static FxState fx = { .decay = 0.45, .gain = 0.10, .noise_alpha = 0.035 };

static void
apply_colors(VteTerminal *t)
{
    GdkRGBA fg, bg, cur, palette[16];
    gdk_rgba_parse(&fg,  "#c6fced");
    gdk_rgba_parse(&bg,  "#000000");
    gdk_rgba_parse(&cur, "#f78463");
    for (int i = 0; i < 8; i++) {
        gdk_rgba_parse(&palette[i],     NORMAL[i]);
        gdk_rgba_parse(&palette[i + 8], BRIGHT[i]);
    }
    vte_terminal_set_colors(t, &fg, &bg, palette, 16);
    vte_terminal_set_color_cursor(t, &cur);
}

static void
make_noise_tile(void)
{
    const int N = 256;
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, N, N);
    cairo_t *cr = cairo_create(s);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    guint32 seed = 0x9e3779b9u;
    for (int i = 0; i < 600; i++) {
        seed = seed * 1103515245u + 12345u; double x = (seed >> 16) % N;
        seed = seed * 1103515245u + 12345u; double y = (seed >> 16) % N;
        seed = seed * 1103515245u + 12345u; double a = 0.04 + ((seed >> 16) % 100) / 100.0 * 0.14;
        double len = ((seed >> 8) % 10 == 0) ? 2 + (seed >> 20) % 3 : 1; /* a few dashes: water, not TV static */
        cairo_set_source_rgba(cr, 0.78, 0.98, 0.95, a);
        cairo_rectangle(cr, x, y, 1, len);
        cairo_fill(cr);
    }
    cairo_destroy(cr);
    fx.noise = cairo_pattern_create_for_surface(s);
    cairo_pattern_set_extend(fx.noise, CAIRO_EXTEND_REPEAT);
    cairo_surface_destroy(s);
}

static void
fx_ensure(int w, int h)
{
    if (fx.ghost && w == fx.w && h == fx.h)
        return;
    if (fx.ghost) cairo_surface_destroy(fx.ghost);
    if (fx.tmp)   cairo_surface_destroy(fx.tmp);
    fx.ghost = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w > 0 ? w : 1, h > 0 ? h : 1);
    fx.tmp   = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w > 0 ? w : 1, h > 0 ? h : 1);
    fx.w = w; fx.h = h;
}

/* Grab the pixels VTE just painted and fold them into the history:
 * ghost = max(current, decay * ghost), per channel.  max() keeps old ink
 * glowing without ever accumulating past what was actually on screen. */
static void
update_ghost(GtkWidget *w, double decay)
{
    GdkWindow *gdkw = gtk_widget_get_window(w);
    if (!gdkw || !fx.ghost)
        return;

    GtkAllocation a;
    gtk_widget_get_allocation(w, &a);
    int ww = a.width, hh = a.height;
    if (ww < 4 || hh < 4)
        return;
    if (ww != fx.w || hh != fx.h)
        fx_ensure(ww, hh);

    GdkPixbuf *pb = gdk_pixbuf_get_from_window(gdkw, 0, 0, ww, hh);
    if (!pb)
        return;
    if (gdk_pixbuf_get_width(pb) < ww || gdk_pixbuf_get_height(pb) < hh) {
        g_object_unref(pb);
        return;
    }

    int sstride = gdk_pixbuf_get_rowstride(pb);
    int nch     = gdk_pixbuf_get_n_channels(pb);
    const guchar *sp = gdk_pixbuf_get_pixels(pb);
    int dstride = cairo_image_surface_get_stride(fx.ghost);
    guchar *dp   = cairo_image_surface_get_data(fx.ghost);

    for (int y = 0; y < hh; y++) {
        const guchar *s = sp + y * sstride;
        guint32 *d = (guint32 *)(dp + y * dstride);
        for (int x = 0; x < ww; x++) {
            guint32 dv = d[x];
            int sr = s[0], sg = s[1], sb = s[2];
            int dr = (int)(((dv >> 16) & 0xff) * decay);
            int dg = (int)(((dv >>  8) & 0xff) * decay);
            int db = (int)(( dv        & 0xff) * decay);
            if (dr < sr) dr = sr;
            if (dg < sg) dg = sg;
            if (db < sb) db = sb;
            d[x] = 0xff000000u | ((guint32)dr << 16) | ((guint32)dg << 8) | (guint32)db;
            s += nch;
        }
    }
    cairo_surface_mark_dirty(fx.ghost);
    g_object_unref(pb);
}

/* runs after VTE painted: add the trail, then the grain */
static gboolean
on_draw_end(GtkWidget *w, cairo_t *cr, gpointer data)
{
    RollState *st = data;
    if (fx.decay <= 0.0 && fx.noise_alpha <= 0.0)
        return FALSE;

    GtkAllocation a;
    gtk_widget_get_allocation(w, &a);
    fx_ensure(a.width, a.height);

    double now    = g_get_monotonic_time() / 1e6;
    gboolean idle = (now - fx.last_s) > 0.30;   /* nothing moved: no stale trail */
    fx.last_s = now;

    if (fx.decay > 0.0 && !idle) {
        /* ADD: old ink glows back through; the new frame is not dimmed */
        cairo_save(cr);
        cairo_set_operator(cr, CAIRO_OPERATOR_ADD);
        cairo_set_source_surface(cr, fx.ghost, 0, 0);
        cairo_paint_with_alpha(cr, fx.gain);
        cairo_restore(cr);
    }

    if (fx.noise_alpha > 0.0 && fx.noise) {
        cairo_save(cr);
        cairo_translate(cr, 0, fx.noise_off);
        cairo_set_source(cr, fx.noise);
        cairo_paint_with_alpha(cr, fx.noise_alpha);
        cairo_restore(cr);
    }

    st->painted = TRUE;   /* the frame clock picks the pixels up next tick */
    return FALSE;
}

/* The press: ease the sheet toward the bottom instead of jumping to it. */
static gboolean
on_frame(GtkWidget *w, GdkFrameClock *clock, gpointer data)
{
    RollState *st = data;
    (void)w;

    double now = gdk_frame_clock_get_frame_time(clock) / 1e6; /* seconds */
    double dt  = (st->last_frame_s > 0.0) ? now - st->last_frame_s : 1.0 / 60.0;
    st->last_frame_s = now;
    if (dt <= 0.0)
        dt = 1.0 / 60.0;
    if (dt > 0.25)
        dt = 0.25;

    /* keep the trail history fed: one harvest per painted frame */
    if (fx.decay > 0.0 && st->painted) {
        st->painted = FALSE;
        double wall = g_get_monotonic_time() / 1e6;
        double quiet = wall - fx.last_s;
        update_ghost(st->term, quiet > 0.30 ? 0.0 : fx.decay);
    }

    double cur    = gtk_adjustment_get_value(st->adj);
    double upper  = gtk_adjustment_get_upper(st->adj);
    double page   = gtk_adjustment_get_page_size(st->adj);
    double lower  = gtk_adjustment_get_lower(st->adj);
    double target = upper - page;
    if (target < lower)
        target = lower;

    /* Did something other than us move the view (finger drag, wheel, key)? */
    if (fabs(cur - st->our_value) > 0.5)
        st->following = (cur >= target - BOTTOM_SLOP);

    /* New rows landed.  If we were pinned before they arrived, keep pinned. */
    double grew = target - st->last_target;   /* px the buffer grew by */
    if (target > st->last_target + 0.001) {
        if (cur >= st->last_target - BOTTOM_SLOP)
            st->following = TRUE;
    }
    st->last_target = target;

    double rest = target - FOLLOW_BIAS;
    if (rest < lower)
        rest = lower;

    /* VTE pins the view to the bottom whenever the buffer grows and it thinks
     * we are already there.  Once the sheet can scroll that is harmless — we
     * rest a pixel short of the bottom, so VTE never considers us pinned and
     * leaves the roll alone.  But on a fresh terminal the first overflow has
     * value == lower == bottom, so the pin moves the whole screen up a full
     * row with no scroll range to roll through: the one jump this program
     * used to have.
     *
     * Undo the pin by exactly the distance the buffer grew and the row is
     * just a row again: the belt carries it in like any other line. */
    if (st->following && grew > 0.0 && cur > rest && cur - rest <= grew + 3.0) {
        double rewound = cur - grew;
        if (rewound < lower)
            rewound = lower;
        if (rewound < cur) {
            gtk_adjustment_set_value(st->adj, rewound);
            st->our_value = gtk_adjustment_get_value(st->adj);
            cur = st->our_value;
            if (st->debug)
                fprintf(stderr, "rewind grew=%.2f value=%.3f rest=%.3f\n",
                        grew, cur, rest);
        }
    } else if (st->following && cur > rest && cur - rest <= 3.0) {
        /* plain overshoot: settle onto the rest line */
        gtk_adjustment_set_value(st->adj, rest);
        st->our_value = gtk_adjustment_get_value(st->adj);
        cur = st->our_value;
    }

    if (st->following && cur < rest - ROLL_SNAP_PX) {
        double delta = rest - cur;
        double speed = delta / roll_tau;            /* px per second */
        if (speed < ROLL_MIN_SPEED) speed = ROLL_MIN_SPEED;
        if (speed > ROLL_MAX_SPEED) speed = ROLL_MAX_SPEED;
        double step = speed * dt;                   /* steady belt, not an ease */
        double nv = (step >= delta) ? rest : cur + step;
        gtk_adjustment_set_value(st->adj, nv);
        /* the grain rides the same belt, a little slower: parallax depth */
        fx.noise_off -= (nv - cur) * NOISE_DRIFT;
        if (fx.noise_off < -256.0) fx.noise_off += 256.0;
        if (fx.noise_off > 0.0)    fx.noise_off -= 256.0;
        st->our_value = gtk_adjustment_get_value(st->adj);
        if (st->debug)
            fprintf(stderr, "roll value=%.3f rest=%.3f step=%.3f dt=%.4f\n",
                      st->our_value, rest, st->our_value - cur, dt);
    } else {
        st->our_value = gtk_adjustment_get_value(st->adj);
    }
    return G_SOURCE_CONTINUE;
}

static gboolean
on_key_press(GtkWidget *w, GdkEventKey *ev, gpointer unused)
{
    (void)unused;
    gboolean ctrl  = (ev->state & GDK_CONTROL_MASK) != 0;
    gboolean shift = (ev->state & GDK_SHIFT_MASK) != 0;
    if (!(ctrl && shift))
        return FALSE;

    switch (ev->keyval) {
    case GDK_KEY_C:
        vte_terminal_copy_clipboard_format(VTE_TERMINAL(w), VTE_FORMAT_TEXT);
        return TRUE;
    case GDK_KEY_V:
        vte_terminal_paste_clipboard(VTE_TERMINAL(w));
        return TRUE;
    default:
        return FALSE;
    }
}

static void
on_child_exited(VteTerminal *t, gint status, gpointer win)
{
    (void)t; (void)status;
    gtk_widget_destroy(GTK_WIDGET(win));
}

int
main(int argc, char **argv)
{
    gtk_init(&argc, &argv);

    static RollState st;

    GtkWidget *win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gchar *title = g_strdup_printf("Paperterm@%s", g_get_host_name());
    gtk_window_set_title(GTK_WINDOW(win), title);
    g_free(title);
    gtk_window_set_default_size(GTK_WINDOW(win), 1000, 640);
    gtk_widget_set_visual(win,
        gdk_screen_get_rgba_visual(gdk_screen_get_default()));
    gtk_widget_set_app_paintable(win, TRUE);
    gtk_widget_set_opacity(win, 0.8);

    GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
    /* Vertical policy MUST be EXTERNAL, not NEVER: GtkScrolledWindow only
     * attaches its touch pan/kinetic gestures in GTK_PHASE_CAPTURE when
     * exactly one axis is scrollable (may_vscroll() == policy EXTERNAL or a
     * visible bar).  With NEVER on both axes the pan gesture sits at
     * GTK_PHASE_NONE, the touch is never claimed, VTE receives the emulated
     * pointer press and the drag selects text instead of moving the sheet.
     * EXTERNAL draws no scrollbar but keeps the axis scrollable. */
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
                                   GTK_POLICY_NEVER, GTK_POLICY_EXTERNAL);
    gtk_scrolled_window_set_overlay_scrolling(GTK_SCROLLED_WINDOW(sw), FALSE);
    gtk_scrolled_window_set_kinetic_scrolling(GTK_SCROLLED_WINDOW(sw), TRUE);
    gtk_widget_set_hexpand(sw, TRUE);
    gtk_widget_set_vexpand(sw, TRUE);

    GtkWidget *term = vte_terminal_new();
    /* pixel, not line, granularity — this is what makes motion continuous */
    vte_terminal_set_scroll_unit_is_pixels(VTE_TERMINAL(term), TRUE);
    /* let the scrolled window own scrolling so it can run kinetic scrolling */
    vte_terminal_set_enable_fallback_scrolling(VTE_TERMINAL(term), TRUE);
    vte_terminal_set_scrollback_lines(VTE_TERMINAL(term), 10000);
    vte_terminal_set_mouse_autohide(VTE_TERMINAL(term), TRUE);
    vte_terminal_set_cursor_shape(VTE_TERMINAL(term), VTE_CURSOR_SHAPE_UNDERLINE);
    vte_terminal_set_cursor_blink_mode(VTE_TERMINAL(term), VTE_CURSOR_BLINK_OFF);
    /* we roll the sheet ourselves; VTE must never teleport it */
    vte_terminal_set_scroll_on_output(VTE_TERMINAL(term), FALSE);
    vte_terminal_set_scroll_on_keystroke(VTE_TERMINAL(term), FALSE);

    PangoFontDescription *fd = pango_font_description_from_string("Geist Mono 16");
    vte_terminal_set_font(VTE_TERMINAL(term), fd);
    pango_font_description_free(fd);

    apply_colors(VTE_TERMINAL(term));
    g_signal_connect(term, "key-press-event", G_CALLBACK(on_key_press), NULL);
    g_signal_connect(term, "child-exited", G_CALLBACK(on_child_exited), win);

    /* ink and water: tunable without a rebuild */
    const char *e;
    if ((e = g_getenv("PAPERTERM_GHOST")) != NULL) fx.decay = g_ascii_strtod(e, NULL);
    if ((e = g_getenv("PAPERTERM_NOISE")) != NULL) fx.noise_alpha = g_ascii_strtod(e, NULL);
    if ((e = g_getenv("PAPERTERM_GHOST_GAIN")) != NULL) fx.gain = g_ascii_strtod(e, NULL);
    if ((e = g_getenv("PAPERTERM_TAU")) != NULL) {
        roll_tau = g_ascii_strtod(e, NULL);
        if (roll_tau < 0.01) roll_tau = 0.01;
        if (roll_tau > 0.50) roll_tau = 0.50;
    }
    if (fx.decay < 0.0) fx.decay = 0.0;
    if (fx.noise_alpha < 0.0) fx.noise_alpha = 0.0;
    if (fx.noise_alpha > 0.0) make_noise_tile();
    g_signal_connect_after(term, "draw", G_CALLBACK(on_draw_end), &st);

    gtk_container_add(GTK_CONTAINER(sw), term);
    gtk_container_add(GTK_CONTAINER(win), sw);

    st.term        = term;
    st.adj         = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(sw));
    st.our_value   = gtk_adjustment_get_value(st.adj);
    st.last_target = 0.0;
    st.following   = TRUE;
    st.debug       = g_getenv("PAPERTERM_DEBUG") != NULL;
    st.last_frame_s = 0.0;
    gtk_widget_add_tick_callback(sw, on_frame, &st, NULL);

    const char *shell = g_getenv("SHELL");
    if (!shell || !*shell)
        shell = "/bin/bash";

    /* "paperterm -e cmd args..." runs cmd instead of the login shell. */
    int cmd_start = -1;
    for (int i = 1; i < argc; i++) {
        if (g_strcmp0(argv[i], "-e") == 0 && i + 1 < argc) {
            cmd_start = i + 1;
            break;
        }
    }

    gchar **envv = g_get_environ();
    envv = g_environ_setenv(envv, "TERM", "xterm-256color", TRUE);
    envv = g_environ_setenv(envv, "COLORTERM", "truecolor", TRUE);

    char *default_argv[] = { (char *)shell, NULL };
    char **spawn_argv = (cmd_start > 0) ? &argv[cmd_start] : default_argv;

    vte_terminal_spawn_async(VTE_TERMINAL(term),
                             VTE_PTY_DEFAULT, NULL, spawn_argv, envv,
                             G_SPAWN_SEARCH_PATH, NULL, NULL, NULL,
                             -1, NULL, NULL, NULL);

    g_signal_connect(win, "destroy", G_CALLBACK(gtk_main_quit), NULL);
    gtk_widget_show_all(win);
    gtk_widget_grab_focus(term);
    gtk_main();
    return 0;
}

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
#define ROLL_TAU      0.080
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
} RollState;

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
    if (target > st->last_target + 0.001) {
        if (cur >= st->last_target - BOTTOM_SLOP)
            st->following = TRUE;
    }
    st->last_target = target;

    double rest = target - FOLLOW_BIAS;
    if (rest < lower)
        rest = lower;

    if (st->following && cur > rest && cur - rest <= 3.0) {
        /* VTE just re-pinned us, or we overshot: settle onto the rest line. */
        gtk_adjustment_set_value(st->adj, rest);
        st->our_value = gtk_adjustment_get_value(st->adj);
        cur = st->our_value;
    }

    if (st->following && cur < rest - ROLL_SNAP_PX) {
        double delta = rest - cur;
        double speed = delta / ROLL_TAU;            /* px per second */
        if (speed < ROLL_MIN_SPEED) speed = ROLL_MIN_SPEED;
        if (speed > ROLL_MAX_SPEED) speed = ROLL_MAX_SPEED;
        double step = speed * dt;                   /* steady belt, not an ease */
        double nv = (step >= delta) ? rest : cur + step;
        gtk_adjustment_set_value(st->adj, nv);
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

    gtk_container_add(GTK_CONTAINER(sw), term);
    gtk_container_add(GTK_CONTAINER(win), sw);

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

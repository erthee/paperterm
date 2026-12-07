/*
 * roll_sim.c — model paperterm's roll loop against VTE's pin behaviour.
 *
 * paperterm can't be compiled or run where GTK/VTE headers and a display are
 * unavailable, so this harness reproduces the two things that matter — the
 * adjustment arithmetic in on_frame, and VTE pinning the value to the bottom
 * when the buffer grows — in plain C, then measures how far the sheet moves
 * inside a single display frame.
 *
 * One tick = new rows land, VTE pins, then our frame callback runs.  Whatever
 * the sheet moves in that tick is what the eye sees as one step.  A step of a
 * whole row on a terminal that had nowhere to scroll is the jump.
 *
 * Build: gcc -O2 -o roll_sim roll_sim.c -lm
 *   ./roll_sim        # loop as patched (rewinds the pin)
 *   ./roll_sim old    # loop before the patch
 */
#include <stdio.h>
#include <math.h>
#include <string.h>

#define ROW_H          19.2
#define PAGE_ROWS      33
#define ROLL_TAU       0.080
#define ROLL_MIN_SPEED 200.0
#define ROLL_MAX_SPEED 3600.0
#define ROLL_SNAP_PX   0.35
#define BOTTOM_SLOP    2.5
#define FOLLOW_BIAS    1.0
#define DT             (1.0 / 60.0)

typedef struct { double upper, page, lower, value; } Adj;

typedef struct {
    Adj    adj;
    double our_value, last_target;
    int    following;
} Roll;

/* VTE: "the buffer grew and I was at the bottom before it did, so stay pinned."
 * The test is against the bottom *before* the growth — that is the whole
 * problem: on a fresh terminal value == lower == old bottom, so it always
 * passes, and the value jumps to the new bottom. */
static void pin_vte(Adj *a, double upper_old)
{
    double bottom_old = upper_old - a->page;
    if (bottom_old < a->lower) bottom_old = a->lower;
    if (a->value >= bottom_old - 0.5) {
        double bottom_new = a->upper - a->page;
        if (bottom_new < a->lower) bottom_new = a->lower;
        a->value = bottom_new;
    }
}

/* one on_frame() call; returns 1 while the belt is still rolling */
static int frame(Roll *st, int use_rewind)
{
    Adj *a = &st->adj;
    double cur    = a->value;
    double upper  = a->upper;
    double page   = a->page;
    double lower  = a->lower;
    double target = upper - page;
    if (target < lower) target = lower;

    if (fabs(cur - st->our_value) > 0.5)
        st->following = (cur >= target - BOTTOM_SLOP);

    double grew = target - st->last_target;
    if (target > st->last_target + 0.001) {
        if (cur >= st->last_target - BOTTOM_SLOP)
            st->following = 1;
    }
    st->last_target = target;

    double rest = target - FOLLOW_BIAS;
    if (rest < lower) rest = lower;

    if (use_rewind && st->following && grew > 0.0 && cur > rest && cur - rest <= grew + 3.0) {
        double rewound = cur - grew;
        if (rewound < lower) rewound = lower;
        if (rewound < cur) a->value = rewound;
    } else if (st->following && cur > rest && cur - rest <= 3.0) {
        a->value = rest;
    }
    st->our_value = a->value;
    cur = st->our_value;

    if (st->following && cur < rest - ROLL_SNAP_PX) {
        double delta = rest - cur;
        double speed = delta / ROLL_TAU;
        if (speed < ROLL_MIN_SPEED) speed = ROLL_MIN_SPEED;
        if (speed > ROLL_MAX_SPEED) speed = ROLL_MAX_SPEED;
        double step = speed * DT;
        double nv = (step >= delta) ? rest : cur + step;
        a->value = nv;
        st->our_value = a->value;
    }

    return a->value < rest - ROLL_SNAP_PX;
}

/* one display tick: rows arrive, VTE pins, we run */
static double tick(Roll *st, int use_rewind, int rows)
{
    double v0 = st->adj.value;
    if (rows > 0) {
        double upper_old = st->adj.upper;
        st->adj.upper += rows * ROW_H;
        pin_vte(&st->adj, upper_old);
    }
    frame(st, use_rewind);
    return fabs(st->adj.value - v0);
}

static void run(const char *label, int use_rewind, int rows)
{
    Roll st = {0};
    st.adj.upper = (double)PAGE_ROWS * ROW_H;
    st.adj.page  = (double)PAGE_ROWS * ROW_H;
    st.adj.lower = 0.0;
    st.following = 1;

    double worst = 0.0;

    /* fill the screen: nothing scrolls yet */
    for (int i = 0; i < PAGE_ROWS; i++) {
        double d = tick(&st, use_rewind, 0);
        if (d > worst) worst = d;
    }

    /* the output that doesn't fit */
    int left = rows;
    for (int f = 0; f < 600; f++) {
        double d = tick(&st, use_rewind, left > 0 ? left : 0);
        if (d > worst) worst = d;
        left = 0;
        if (!frame(&st, use_rewind)) break;
    }

    printf("%-44s worst single-frame move %6.2f px (%5.2f rows)%s\n",
           label, worst, worst / ROW_H,
           worst > ROLL_MAX_SPEED * DT + 0.01
               ? "   <-- faster than the belt can move" : "");
}

int main(int argc, char **argv)
{
    int old = (argc > 1 && strcmp(argv[1], "old") == 0);
    char label[128];

    printf("%s loop — %d visible rows, %.1f px rows, %.0f fps\n\n",
           old ? "old" : "patched", PAGE_ROWS, ROW_H, 1.0 / DT);

    snprintf(label, sizeof label, "%s: first overflow, one line", old ? "before" : "after ");
    run(label, !old, 1);

    snprintf(label, sizeof label, "%s: 40 lines at once", old ? "before" : "after ");
    run(label, !old, 40);
    return 0;
}

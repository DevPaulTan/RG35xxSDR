/* controls.h - "Settings > Controls" for our RG35XX apps (header-only), the same as in Audiobooks:
 * a list of the app's functions; pick one with A, then hold the new button or combo (up to 3
 * buttons) and let go. A combo another function already uses is swapped with it. Y = this one
 * back to default. Holding RIGHT + Y + B + A for 2 s anywhere puts every control back to default
 * (4 buttons: no binding can use it, bindings have up to 3). The page's "Reset all" row asks first.
 * Saved in the app's own folder: controls.cfg (key=select+start lines).
 *
 * The buttons are the logical ones of btnmap.h (BM_*), so the device layout (Plus / H) is
 * handled there. The volume keys always stay volume. Menus / lists keep their fixed buttons
 * (D-pad moves, A opens, B goes back): only the functions in the app's table can be moved.
 *
 * Use:
 *   static const ctl_fn fns[] = { { "exit", "Exit the app", CTL_BIT(BM_SELECT) | CTL_BIT(BM_START), 0, CTL_COMBO }, ... };
 *   ctl_init(fns, n, group_names, ngroups, app_dir, ctx_fn, toast_fn);
 *       group 0 = "Everywhere" (always active); ctx_fn(g) says if group g is in use right now
 *   on every logical button press:   int f = ctl_press(a, repeat);
 *       f >= 0: run function f    CTL_EAT: do nothing    CTL_PASS: the app's own handling (menus...)
 *   on every logical button release: int f = ctl_release(a);   (same meaning)
 *   Settings row:  ctl_open();  each frame, last thing: if (ctl_draw(fb, W, H, text, text_w)) ...closed
 *   ctl_str(f) = "SELECT + MENU" for hints and toasts.
 */
#ifndef CONTROLS_H
#define CONTROLS_H

#include "btnmap.h"

#define CTL_MAXF 64
#define CTL_REPEAT 1 /* holding the button(s) repeats it */
#define CTL_COMBO 2  /* must be a combo (exit, lock ...): a single press would be too easy to hit */
#define CTL_PASS (-1)
#define CTL_EAT (-2)
#define CTL_BIT(a) (1u << (a))
#define CTL_NBTN BM_VOLUP /* buttons that can be bound: LEFT .. MENU */
#define CTL_RESET (CTL_BIT(BM_RIGHT) | CTL_BIT(BM_Y) | CTL_BIT(BM_B) | CTL_BIT(BM_A))
#define CTL_RESET_MS 2000 /* how long the reset combo must be held */
#define CTL_CAP_MS 6000
/* Sticks (RG35XX H): eight extra buttons after the BM_* ones, bindable like any other.
 * Right stick first, then the left stick. */
#define CTL_RS_UP (BM_COUNT)
#define CTL_RS_DOWN (BM_COUNT + 1)
#define CTL_RS_LEFT (BM_COUNT + 2)
#define CTL_RS_RIGHT (BM_COUNT + 3)
#define CTL_LS_UP (BM_COUNT + 4)
#define CTL_LS_DOWN (BM_COUNT + 5)
#define CTL_LS_LEFT (BM_COUNT + 6)
#define CTL_LS_RIGHT (BM_COUNT + 7)
#define CTL_NALL (BM_COUNT + 8)
/* all stick bits: the eight directions + pressing a stick (L3 / R3, RG35XX H) */
#define CTL_STICKS ((((1u << 8) - 1) << BM_COUNT) | CTL_BIT(BM_L3) | CTL_BIT(BM_R3))

BM_FN int ctl_bindable(int a)
{
    return (a >= 0 && a < CTL_NBTN) || a == BM_L3 || a == BM_R3 || (a >= CTL_RS_UP && a < CTL_NALL);
}
BM_FN const char *ctl_bname(int a) /* controls.cfg name ("l3" / "r3" for the stick presses) */
{
    static const char *const st[] = { "rs_up", "rs_down", "rs_left", "rs_right", "ls_up", "ls_down", "ls_left", "ls_right" };
    return a >= CTL_RS_UP && a < CTL_NALL ? st[a - CTL_RS_UP] : bm_names[a];
}
BM_FN const char *ctl_blabel(int a) /* on screen */
{
    static const char *const st[] = { "R-STICK UP", "R-STICK DOWN", "R-STICK LEFT", "R-STICK RIGHT",
                                      "L-STICK UP", "L-STICK DOWN", "L-STICK LEFT", "L-STICK RIGHT" };
    if (a == BM_L3) return "L-STICK PRESS";
    if (a == BM_R3) return "R-STICK PRESS";
    return a >= CTL_RS_UP && a < CTL_NALL ? st[a - CTL_RS_UP] : bm_labels[a];
}

typedef struct {
    const char *key, *label; /* key in controls.cfg, label in the list */
    unsigned def;            /* default: CTL_BIT(BM_x) | ... */
    int group;               /* 0 = everywhere */
    int flags;               /* CTL_REPEAT, CTL_COMBO */
} ctl_fn;

typedef int (*ctl_text_fn)(int x, int y, int size, uint32_t c, const char *s);
typedef int (*ctl_textw_fn)(int size, const char *s);

BM_VAR struct {
    const ctl_fn *fn;
    int n;
    const char *const *groups;
    int ngroups;
    char path[700];
    int (*ctx)(int group);
    void (*toast)(const char *msg);
    unsigned bind[CTL_MAXF];
    unsigned held, used, defer, eat; /* eat = presses that belong to the Controls screen */
    int open, sel, top, nrows, closed_flag;
    int rows[CTL_MAXF + 16]; /* < 0: group header -1-g; CTL_MAXF = "reset all"; else a function */
    int cap, cap_f, cap_any;
    int no_sticks; /* device without sticks (RG35XX Plus): the stick rows are hidden */
    int ls_off, rs_off; /* "Left stick" / "Right stick" OFF on the Controls page: that stick does nothing */
    int stick_group;    /* the section the two stick on/off rows go in (set by the app; default 0) */
    Uint32 confirm_t;   /* "Reset all" row: first A pressed at (asks for a second A) */
    Uint32 reset_t;     /* reset combo held since (0 = not held) */
    unsigned cap_mask, cap_ignore;
    Uint32 cap_t0;
    char msg[140];
    Uint32 msg_t;
    /* optional (set by the app): draws text cut to maxw pixels; animate = scroll a long text
     * back and forth. Without it, long labels are drawn as they are. */
    int (*marquee)(int x, int y, int size, uint32_t c, const char *s, int maxw, int animate);
} ctl;

BM_FN int ctl_popcnt(unsigned m) { return __builtin_popcount(m); }

BM_FN void ctl_mask_str(unsigned m, char *dst, size_t n) /* "SELECT + X" */
{
    static const int order[] = { BM_SELECT, BM_MENU, BM_START, BM_L1, BM_R1, BM_L2, BM_R2, BM_UP, BM_DOWN,
                                 BM_LEFT, BM_RIGHT, BM_Y, BM_X, BM_B, BM_A,
                                 CTL_LS_UP, CTL_LS_DOWN, CTL_LS_LEFT, CTL_LS_RIGHT, BM_L3,
                                 CTL_RS_UP, CTL_RS_DOWN, CTL_RS_LEFT, CTL_RS_RIGHT, BM_R3 };
    dst[0] = 0;
    for (size_t i = 0; i < sizeof order / sizeof order[0]; i++)
        if (m & CTL_BIT(order[i])) {
            size_t l = strlen(dst);
            snprintf(dst + l, n - l, "%s%s", l ? " + " : "", ctl_blabel(order[i]));
        }
    if (!dst[0]) snprintf(dst, n, "not set");
}

/* "SELECT + MENU" for function f (a few rotating buffers: several in one printf are fine) */
BM_FN const char *ctl_str(int f)
{
    static char buf[8][64];
    static int k;
    char *b = buf[k++ % 8];
    if (f < 0 || f >= ctl.n) snprintf(b, 64, "?");
    else ctl_mask_str(ctl.bind[f], b, 64);
    return b;
}

BM_FN void ctl_defaults(void)
{
    for (int i = 0; i < ctl.n; i++) ctl.bind[i] = ctl.fn[i].def;
}

BM_FN void ctl_save(void)
{
    char tmp[720];
    snprintf(tmp, sizeof tmp, "%s.tmp", ctl.path);
    FILE *f = fopen(tmp, "w");
    if (!f) { fprintf(stderr, "controls: cannot write %s\n", tmp); return; }
    fprintf(f, "# Settings > Controls: up to 3 buttons joined with +. RIGHT + Y + B + A held 2 s resets all.\n");
    for (int i = 0; i < ctl.n; i++) {
        char v[96] = "";
        for (int a = 0; a < CTL_NALL; a++)
            if (ctl_bindable(a) && (ctl.bind[i] & CTL_BIT(a))) {
                size_t l = strlen(v);
                snprintf(v + l, sizeof v - l, "%s%s", l ? "+" : "", ctl_bname(a));
            }
        fprintf(f, "%s=%s\n", ctl.fn[i].key, v[0] ? v : "none");
    }
    fprintf(f, "left_stick=%s\nright_stick=%s\n", ctl.ls_off ? "off" : "on", ctl.rs_off ? "off" : "on");
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    rename(tmp, ctl.path);
}

BM_FN void ctl_init(const ctl_fn *fns, int n, const char *const *groups, int ngroups, const char *app_dir,
                    int (*ctx)(int group), void (*toast)(const char *msg))
{
    ctl.fn = fns;
    ctl.n = n > CTL_MAXF ? CTL_MAXF : n;
    ctl.groups = groups;
    ctl.ngroups = ngroups;
    ctl.ctx = ctx;
    ctl.toast = toast;
    snprintf(ctl.path, sizeof ctl.path, "%s/controls.cfg", app_dir && *app_dir ? app_dir : ".");
    ctl_defaults();
    FILE *f = fopen(ctl.path, "r");
    char line[200];
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq) continue;
        *eq++ = 0;
        if (!strcmp(line, "left_stick")) { ctl.ls_off = !strncasecmp(eq, "off", 3); continue; }
        if (!strcmp(line, "right_stick")) { ctl.rs_off = !strncasecmp(eq, "off", 3); continue; }
        unsigned m = 0;
        for (char *tok = strtok(eq, "+ "); tok; tok = strtok(NULL, "+ "))
            for (int a = 0; a < CTL_NALL; a++)
                if (ctl_bindable(a) && !strcasecmp(tok, ctl_bname(a))) m |= CTL_BIT(a);
        if (ctl_popcnt(m) > 3 || m == CTL_RESET) continue;
        for (int i = 0; i < ctl.n; i++)
            if (!strcmp(line, ctl.fn[i].key)) ctl.bind[i] = m;
    }
    if (f) fclose(f);
}

BM_FN int ctl_group_on(int g) { return g == 0 || (ctl.ctx && ctl.ctx(g)); }

/* the function bound to exactly these buttons right now, -1 = none */
BM_FN int ctl_find(unsigned m)
{
    if (!m) return -1;
    for (int f = 0; f < ctl.n; f++)
        if (ctl.fn[f].group == 0 && ctl.bind[f] == m) return f;
    for (int f = 0; f < ctl.n; f++)
        if (ctl.fn[f].group != 0 && ctl.bind[f] == m && ctl_group_on(ctl.fn[f].group)) return f;
    return -1;
}

/* A button with its own function that is also part of a combo acts when let go, so starting
 * the combo doesn't also run it. The D-pad always acts at once (tuning, scrolling). */
BM_FN int ctl_deferred(int a)
{
    if (a <= BM_DOWN || a >= CTL_RS_UP || ctl_find(CTL_BIT(a)) < 0) return 0; /* sticks too */
    for (int f = 0; f < ctl.n; f++)
        if (ctl_popcnt(ctl.bind[f]) > 1 && (ctl.bind[f] & CTL_BIT(a)) && ctl_group_on(ctl.fn[f].group)) return 1;
    return 0;
}

BM_FN void ctl_say(const char *s)
{
    snprintf(ctl.msg, sizeof ctl.msg, "%s", s);
    ctl.msg_t = SDL_GetTicks();
    if (!ctl.open && ctl.toast) ctl.toast(s);
}

/* a row only for a stick (its default is a stick direction) on a device without sticks */
#define CTL_LS_BITS (CTL_BIT(CTL_LS_UP) | CTL_BIT(CTL_LS_DOWN) | CTL_BIT(CTL_LS_LEFT) | CTL_BIT(CTL_LS_RIGHT) | CTL_BIT(BM_L3))
#define CTL_RS_BITS (CTL_BIT(CTL_RS_UP) | CTL_BIT(CTL_RS_DOWN) | CTL_BIT(CTL_RS_LEFT) | CTL_BIT(CTL_RS_RIGHT) | CTL_BIT(BM_R3))
#define CTL_ROW_LSTICK (CTL_MAXF + 1) /* the two on/off rows at the top of the page */
#define CTL_ROW_RSTICK (CTL_MAXF + 2)
BM_FN int ctl_row_hidden(int f)
{
    unsigned d = ctl.fn[f].def;
    return (ctl.no_sticks && (d & CTL_STICKS)) || (ctl.ls_off && (d & CTL_LS_BITS)) || (ctl.rs_off && (d & CTL_RS_BITS));
}

BM_FN void ctl_build_rows(void)
{
    ctl.nrows = 0;
    for (int g = 0; g < ctl.ngroups; g++) {
        int sticks = g == ctl.stick_group && !ctl.no_sticks; /* RG35XX H: the sticks' section */
        int any = sticks;
        for (int f = 0; f < ctl.n; f++) any |= ctl.fn[f].group == g && !ctl_row_hidden(f);
        if (!any) continue;
        ctl.rows[ctl.nrows++] = -1 - g;
        if (sticks) { /* each stick: its on/off row, then its own rows; then anything else */
            ctl.rows[ctl.nrows++] = CTL_ROW_LSTICK;
            for (int f = 0; f < ctl.n; f++)
                if (ctl.fn[f].group == g && (ctl.fn[f].def & CTL_LS_BITS) && !ctl_row_hidden(f)) ctl.rows[ctl.nrows++] = f;
            ctl.rows[ctl.nrows++] = CTL_ROW_RSTICK;
            for (int f = 0; f < ctl.n; f++)
                if (ctl.fn[f].group == g && (ctl.fn[f].def & CTL_RS_BITS) && !ctl_row_hidden(f)) ctl.rows[ctl.nrows++] = f;
        }
        for (int f = 0; f < ctl.n; f++)
            if (ctl.fn[f].group == g && !ctl_row_hidden(f) && !(sticks && (ctl.fn[f].def & CTL_STICKS)))
                ctl.rows[ctl.nrows++] = f;
    }
    ctl.rows[ctl.nrows++] = CTL_MAXF;
}

BM_FN void ctl_open(void)
{
    ctl_build_rows();
    ctl.open = 1;
    ctl.sel = 1; /* the first row under the first heading */
    ctl.top = 0;
    ctl.cap = 0;
    ctl.msg[0] = 0;
    ctl.confirm_t = 0;
    ctl.eat |= ctl.held; /* the A that opened it */
}

BM_FN int ctl_is_open(void) { return ctl.open; }

/* CTL_SUBGROUP_FROM: groups from this number on are active only together with group 1
 * (e.g. the radio screen's local-dongle extras), so they clash with group 1's buttons */
#ifndef CTL_SUBGROUP_FROM
#define CTL_SUBGROUP_FROM 1000
#endif
BM_FN int ctl_groups_overlap(int f, int g)
{
    int a = ctl.fn[f].group, b = ctl.fn[g].group;
    if (a >= CTL_SUBGROUP_FROM) a = 1;
    if (b >= CTL_SUBGROUP_FROM) b = 1;
    return a == b || !a || !b;
}

BM_FN void ctl_capture_finish(void)
{
    unsigned m = ctl.cap_mask;
    int f = ctl.cap_f;
    char s[160];
    ctl.cap_mask = 0;
    ctl.cap_any = 0;
    ctl.cap_t0 = SDL_GetTicks();
    if (ctl_popcnt(m) > 3) { ctl_say("Up to 3 buttons - try again"); return; }
    if ((ctl.fn[f].flags & CTL_COMBO) && ctl_popcnt(m) < 2) {
        ctl_say("This one needs a combo, e.g. SELECT + a button");
        return;
    }
    ctl.cap = 0;
    if (m == ctl.bind[f]) { ctl_say("Not changed"); return; }
    int swapped = -1;
    for (int g = 0; g < ctl.n; g++)
        if (g != f && ctl.bind[g] == m && ctl_groups_overlap(f, g)) { ctl.bind[g] = ctl.bind[f]; swapped = g; }
    ctl.bind[f] = m;
    ctl_save();
    if (swapped >= 0) snprintf(s, sizeof s, "Swapped: \"%s\" is now %s", ctl.fn[swapped].label, ctl_str(swapped));
    else snprintf(s, sizeof s, "%s: %s", ctl.fn[f].label, ctl_str(f));
    ctl_say(s);
}

/* the Controls screen's own buttons (fixed: D-pad, A, Y, B) */
BM_FN void ctl_screen_action(int a, int repeat)
{
    if (ctl.cap) return;
    int r;
    if (a >= CTL_LS_UP && a <= CTL_LS_RIGHT) /* the left stick moves through the list like the D-pad */
        a = a == CTL_LS_UP ? BM_UP : a == CTL_LS_DOWN ? BM_DOWN : a == CTL_LS_LEFT ? BM_LEFT : BM_RIGHT;
    if (!repeat && ctl.confirm_t && (a != BM_A || ctl.rows[ctl.sel] != CTL_MAXF)) { /* reset question cancelled */
        ctl.confirm_t = 0;
        ctl.msg[0] = 0;
    }
    switch (a) {
    case BM_UP:
    case BM_DOWN: {
        /* next function row (headers are skipped); wraps round, except while held */
        int d = a == BM_UP ? -1 : 1, s = ctl.sel;
        for (int k = 0; k < ctl.nrows; k++) {
            s += d;
            if (s < 0 || s >= ctl.nrows) {
                if (repeat) { s = ctl.sel; break; }
                s = (s + ctl.nrows) % ctl.nrows;
            }
            if (ctl.rows[s] >= 0) break;
        }
        if (ctl.rows[s] >= 0) ctl.sel = s;
        break;
    }
    case BM_LEFT: case BM_L1: /* a page up */
    case BM_RIGHT: case BM_R1:
        for (int i = 0; i < 8; i++) ctl_screen_action(a == BM_LEFT || a == BM_L1 ? BM_UP : BM_DOWN, 1);
        break;
    case BM_B:
        if (repeat) break;
        ctl.open = 0;
        ctl.closed_flag = 1;
        break;
    case BM_Y:
        r = ctl.rows[ctl.sel];
        if (!repeat && (r == CTL_ROW_LSTICK || r == CTL_ROW_RSTICK)) { /* default = ON */
            if (r == CTL_ROW_LSTICK) ctl.ls_off = 0; else ctl.rs_off = 0;
            ctl_build_rows();
            ctl_save();
            ctl_say(r == CTL_ROW_LSTICK ? "Left stick: ON" : "Right stick: ON");
            break;
        }
        if (repeat || r < 0 || r >= ctl.n) break;
        for (int g = 0; g < ctl.n; g++) /* whoever had our default gets our current one */
            if (g != r && ctl.bind[g] == ctl.fn[r].def && ctl_groups_overlap(r, g)) ctl.bind[g] = ctl.bind[r];
        ctl.bind[r] = ctl.fn[r].def;
        ctl_save();
        {
            char s[140];
            snprintf(s, sizeof s, "%s: back to %s", ctl.fn[r].label, ctl_str(r));
            ctl_say(s);
        }
        break;
    case BM_A:
        if (repeat) break;
        r = ctl.rows[ctl.sel];
        if (r == CTL_MAXF) {
            Uint32 now = SDL_GetTicks();
            if (!ctl.confirm_t || now - ctl.confirm_t >= 4000) { /* first A: ask */
                ctl.confirm_t = now ? now : 1;
                ctl_say("Sure? A again = reset ALL, other key = cancel");
                break;
            }
            ctl.confirm_t = 0;
            ctl_defaults();
            ctl.ls_off = ctl.rs_off = 0;
            ctl_build_rows();
            ctl_save();
            ctl_say("All controls back to default");
            break;
        }
        if (r == CTL_ROW_LSTICK || r == CTL_ROW_RSTICK) { /* A = on / off */
            int *o = r == CTL_ROW_LSTICK ? &ctl.ls_off : &ctl.rs_off;
            *o = !*o;
            ctl_build_rows(); /* its rows appear / go */
            ctl_save();
            ctl_say(r == CTL_ROW_LSTICK ? (*o ? "Left stick: OFF (does nothing)" : "Left stick: ON")
                                        : (*o ? "Right stick: OFF (does nothing)" : "Right stick: ON"));
            break;
        }
        if (r < 0) break;
        ctl.cap = 1;
        ctl.cap_f = r;
        ctl.cap_mask = 0;
        ctl.cap_any = 0;
        ctl.cap_ignore = ctl.held; /* the A that opened it */
        ctl.cap_t0 = SDL_GetTicks();
        ctl.msg[0] = 0;
        break;
    }
}

/* Call on every logical button press (a = BM_*), repeat = 1 for auto-repeats of a held button. */
BM_FN int ctl_press(int a, int repeat)
{
    if (!ctl_bindable(a)) return CTL_PASS; /* volume keys: always the app's */
    unsigned bit = CTL_BIT(a);
    if (!repeat) {
        if (!ctl.held) ctl.used = 0; /* a fresh press */
        ctl.held |= bit;
    }
    if (ctl.open) {
        if (!repeat) ctl.eat |= bit;
        if (ctl.cap) {
            if (!repeat) {
                ctl.cap_mask |= ctl.held & ~ctl.cap_ignore;
                if (ctl.cap_mask) ctl.cap_any = 1;
            }
        } else {
            ctl_screen_action(a, repeat);
        }
        return CTL_EAT;
    }
    if (ctl.eat & bit) return CTL_EAT;
    if (!repeat && ctl.held == CTL_RESET) { /* the way out of any mapping: held 2 s (ctl_poll) */
        ctl.reset_t = SDL_GetTicks();
        if (!ctl.reset_t) ctl.reset_t = 1;
        ctl.used |= ctl.held;
        ctl_say("Keep holding 2 s to reset ALL controls...");
        return CTL_EAT;
    }
    if (!repeat && ctl_popcnt(ctl.held) >= 2) {
        int f = ctl_find(ctl.held);
        ctl.used |= ctl.held & ~bit; /* the buttons held before were used as modifiers */
        if (f >= 0) {
            ctl.used |= ctl.held;
            return f;
        }
    }
    if (repeat) {
        if (ctl.used & bit) { /* part of a combo: repeat the combo if it repeats */
            int f = ctl_popcnt(ctl.held) >= 2 ? ctl_find(ctl.held) : -1;
            return f >= 0 && (ctl.fn[f].flags & CTL_REPEAT) ? f : CTL_EAT;
        }
        if (ctl.defer & bit) return CTL_EAT;
        int f = ctl_find(bit);
        if (f >= 0) return (ctl.fn[f].flags & CTL_REPEAT) ? f : CTL_EAT;
        return CTL_PASS;
    }
    if (ctl_deferred(a)) { ctl.defer |= bit; return CTL_EAT; }
    int f = ctl_find(bit);
    return f >= 0 ? f : CTL_PASS;
}

/* Call on every logical button release. */
BM_FN int ctl_release(int a)
{
    if (!ctl_bindable(a)) return CTL_PASS;
    unsigned bit = CTL_BIT(a);
    int was_def = !!(ctl.defer & bit), was_used = !!(ctl.used & bit), was_eat = !!(ctl.eat & bit);
    ctl.held &= ~bit;
    ctl.defer &= ~bit;
    ctl.used &= ~bit;
    ctl.eat &= ~bit;
    if (ctl.open && ctl.cap) {
        ctl.cap_ignore &= ~bit;
        if (ctl.cap_any && !ctl.held) ctl_capture_finish();
        return CTL_EAT;
    }
    if (was_eat || ctl.open) return CTL_EAT;
    if (was_def && !was_used) {
        int f = ctl_find(bit);
        return f >= 0 ? f : CTL_EAT;
    }
    if (was_used) return CTL_EAT;
    return CTL_PASS;
}

/* Is button a held right now (as the Controls code saw it)? */
BM_FN int ctl_held(int a) { return ctl_bindable(a) && (ctl.held & CTL_BIT(a)); }

/* Call every frame: finishes the reset combo once it has been held CTL_RESET_MS. */
BM_FN void ctl_poll(void)
{
    if (!ctl.reset_t) return;
    if (ctl.held != CTL_RESET) { ctl.reset_t = 0; return; } /* let go early: nothing happens */
    if (SDL_GetTicks() - ctl.reset_t < CTL_RESET_MS) return;
    ctl.reset_t = 0;
    ctl_defaults();
    ctl.ls_off = ctl.rs_off = 0;
    ctl_save();
    ctl_say("Controls reset to default");
}

/* After the app lost track of the buttons (screen change, focus...): forget every held one. */
BM_FN void ctl_reset_held(void) { ctl.held = ctl.used = ctl.defer = 0; }

BM_FN void ctl_rect(uint32_t *fb, int w, int h, int x, int y, int rw, int rh, uint32_t c)
{
    for (int j = y < 0 ? 0 : y; j < y + rh && j < h; j++)
        for (int i = x < 0 ? 0 : x; i < x + rw && i < w; i++) fb[j * w + i] = c;
}

/* Draws the Controls screen over the whole frame while it is open.
 * Returns 1 once, on the frame it closed (the app then redraws its Settings). */
BM_FN int ctl_draw(uint32_t *fb, int w, int h, ctl_text_fn text, ctl_textw_fn text_w)
{
    if (!ctl.open) {
        int c = ctl.closed_flag;
        ctl.closed_flag = 0;
        return c;
    }
    const uint32_t bg = 0xFF0B0F14u, panel = 0xFF131B24u, panel2 = 0xFF1A2430u, sel = 0xFF1F4460u,
                   fg = 0xFFE6EDF3u, dim = 0xFF7D8B99u, accent = 0xFF35C2FFu, warn = 0xFFFFB020u;
    Uint32 now = SDL_GetTicks();
    char s[160];
    if (ctl.cap && !ctl.cap_any && now - ctl.cap_t0 > CTL_CAP_MS) { ctl.cap = 0; ctl_say("Not changed"); }

    ctl_rect(fb, w, h, 0, 0, w, h, bg);
    ctl_rect(fb, w, h, 0, 0, w, 34, panel);
    text(12, 8, 18, fg, "CONTROLS");
    const char *sub = "Volume keys always change the volume";
    text(w - 12 - text_w(13, sub), 11, 13, dim, sub);

    int rh = 30, y0 = 40, vis = (h - 34 - y0 - 4) / rh;
    if (ctl.sel < ctl.top) ctl.top = ctl.sel > 0 && ctl.rows[ctl.sel - 1] < 0 ? ctl.sel - 1 : ctl.sel;
    if (ctl.sel >= ctl.top + vis) ctl.top = ctl.sel - vis + 1;
    for (int i = ctl.top; i < ctl.nrows && i < ctl.top + vis; i++) {
        int r = ctl.rows[i], y = y0 + (i - ctl.top) * rh;
        if (r < 0) {
            int g = -1 - r;
            text(16, y + 9, 14, accent, ctl.groups && g < ctl.ngroups ? ctl.groups[g] : "");
            continue;
        }
        if (i == ctl.sel) ctl_rect(fb, w, h, 8, y, w - 16, rh - 2, sel);
        if (r == CTL_MAXF) {
            text(24, y + 6, 16, warn, ctl.confirm_t && now - ctl.confirm_t < 4000
                                          ? "Press A again to reset ALL controls"
                                          : "Reset all  (or hold RIGHT + Y + B + A 2 s)");
            continue;
        }
        if (r == CTL_ROW_LSTICK || r == CTL_ROW_RSTICK) {
            int off = r == CTL_ROW_LSTICK ? ctl.ls_off : ctl.rs_off;
            text(24, y + 6, 16, fg, r == CTL_ROW_LSTICK ? "Left stick" : "Right stick");
            const char *v = off ? "OFF" : "ON";
            text(w - 24 - text_w(15, v), y + 7, 15, off ? 0xFFFF5A5Au : 0xFF4CD964u, v); /* red / green */
            continue;
        }
        const char *v = ctl_str(r);
        uint32_t vcol = ctl.bind[r] == ctl.fn[r].def ? dim : accent;
        int lw = text_w(16, ctl.fn[r].label), vw = text_w(15, v), room = w - 48 - 24; /* 24 = gap */
        if (!ctl.marquee || lw + vw <= room) {
            text(24, y + 6, 16, fg, ctl.fn[r].label);
            text(w - 24 - vw, y + 7, 15, vcol, v);
        } else { /* too long together: each keeps its share, cut at its edge; the selected row scrolls */
            int vmax = vw;
            if (vmax > room - lw) vmax = room - lw;
            if (vmax < room / 2) vmax = room / 2 < vw ? room / 2 : vw;
            int lmax = room - vmax;
            ctl.marquee(24, y + 6, 16, fg, ctl.fn[r].label, lmax, i == ctl.sel);
            ctl.marquee(w - 24 - vmax, y + 7, 15, vcol, v, vmax, i == ctl.sel);
        }
    }
    /* scroll marks */
    if (ctl.top > 0) text(w - 20, y0 - 6, 12, dim, "^");
    if (ctl.top + vis < ctl.nrows) text(w - 20, h - 50, 12, dim, "v");

    if (ctl.cap) {
        int bw = 480, bh = 176, x = (w - bw) / 2, y = 120;
        ctl_rect(fb, w, h, x - 2, y - 2, bw + 4, bh + 4, accent);
        ctl_rect(fb, w, h, x, y, bw, bh, panel2);
        snprintf(s, sizeof s, "New button for: %s", ctl.fn[ctl.cap_f].label);
        text(w / 2 - text_w(18, s) / 2, y + 16, 18, fg, s);
        const char *t = "Hold one button or a combo (up to 3), then let go";
        text(w / 2 - text_w(14, t) / 2, y + 48, 14, dim, t);
        char now_s[80];
        ctl_mask_str(ctl.cap_mask, now_s, sizeof now_s);
        const char *big = ctl.cap_any ? now_s : "...";
        text(w / 2 - text_w(22, big) / 2, y + 80, 22, accent, big);
        snprintf(s, sizeof s, "Now: %s", ctl_str(ctl.cap_f));
        text(w / 2 - text_w(14, s) / 2, y + 120, 14, dim, s);
        if (!ctl.cap_any) {
            snprintf(s, sizeof s, "Cancels in %d s if nothing is pressed", (int)(CTL_CAP_MS - (now - ctl.cap_t0) + 999) / 1000);
            text(w / 2 - text_w(13, s) / 2, y + 146, 13, dim, s);
        }
        if (ctl.msg[0] && now - ctl.msg_t < 2600) { /* "needs a combo" etc. */
            ctl_rect(fb, w, h, x, y + bh + 8, bw, 28, panel);
            text(w / 2 - text_w(14, ctl.msg) / 2, y + bh + 14, 14, warn, ctl.msg);
        }
    } else if (ctl.msg[0] && now - ctl.msg_t < 2600) {
        int tw = text_w(15, ctl.msg) + 32;
        ctl_rect(fb, w, h, (w - tw) / 2, h - 80, tw, 32, panel2);
        text((w - tw) / 2 + 16, h - 72, 15, accent, ctl.msg);
    }

    ctl_rect(fb, w, h, 0, h - 32, w, 32, panel);
    text(12, h - 24, 15, dim, ctl.cap ? "Hold the new button(s), then let go" : "A change    Y default    B back");
    return 0;
}

#endif

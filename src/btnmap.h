/* btnmap.h - shared joystick button layout for all our RG35XX apps (header-only).
 *
 * One file for ALL apps on a device: Roms/APPS/buttons.cfg (the folder above the
 * app's own folder). Layouts:
 *   auto   - picks RG35XX H when the joystick has analog sticks, else RG35XX Plus
 *   plus   - RG35XX Plus (stock firmware)
 *   h      - RG35XX H (stock firmware): L2/R2 = 10/11, Vol-/+ = 15/16, L3/R3 = 9/12,
 *            and Menu sends a stray button 13 when it is let go (ignored)
 *   custom - set by pressing each button (bm_setup_start)
 *
 * Use:
 *   bm_init(app_dir)                after SDL_Init(SDL_INIT_JOYSTICK)
 *   int a = bm_action(button)       BM_* for a joystick button number, -1 = none
 *   bm_layout_cycle(+1 / -1)        for a Settings row; saves at once
 *   bm_layout_label()               "Auto (RG35XX H)" ...
 *   bm_setup_start()                press-each-button setup (custom layout)
 *   if (bm_setup_active()) { bm_setup_event(&e); ... }  - it eats every input while open
 *   bm_setup_draw(fb, W, H, text_fn, text_w_fn)          - draw it over the app each frame
 *   bm_setup_done()                 1 once when it closed: reset the app's held buttons
 */
#ifndef BTNMAP_H
#define BTNMAP_H

#include <SDL2/SDL.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BM_FN static __attribute__((unused))
#define BM_VAR static __attribute__((unused))

enum { BM_LEFT, BM_RIGHT, BM_UP, BM_DOWN, BM_A, BM_B, BM_X, BM_Y, BM_L1, BM_R1, BM_L2, BM_R2,
       BM_SELECT, BM_START, BM_MENU, BM_VOLUP, BM_VOLDN, BM_L3, BM_R3, BM_COUNT };
enum { BM_AUTO, BM_PLUS, BM_H, BM_CUSTOM, BM_NLAYOUTS };

BM_VAR const char *const bm_names[BM_COUNT] = { "left", "right", "up", "down", "a", "b", "x", "y", "l1", "r1",
                                                "l2", "r2", "select", "start", "menu", "volup", "voldn", "l3", "r3" };
BM_VAR const char *const bm_labels[BM_COUNT] = { "LEFT", "RIGHT", "UP", "DOWN", "A", "B", "X", "Y", "L1", "R1",
                                                 "L2", "R2", "SELECT", "START", "MENU", "VOL +", "VOL -",
                                                 "L3 (press the left stick)", "R3 (press the right stick)" };
BM_VAR const char *const bm_layout_keys[BM_NLAYOUTS] = { "auto", "plus", "h", "custom" };
/* D-pad = the hat (-1), unless a device sends it as buttons */
BM_VAR const int bm_tab_plus[BM_COUNT] = { -1, -1, -1, -1, 0, 1, 3, 2, 4, 5, 9, 10, 6, 7, 8, 14, 13, -1, -1 };
BM_VAR const int bm_tab_h[BM_COUNT] = { -1, -1, -1, -1, 0, 1, 3, 2, 4, 5, 10, 11, 6, 7, 8, 16, 15, 9, 12 };

#define BM_MAXIGN 8
BM_VAR int bm_btn[BM_COUNT];          /* in use now */
BM_VAR int bm_custom[BM_COUNT];       /* the custom layout (from the file / the setup) */
BM_VAR int bm_ign[BM_MAXIGN], bm_nign; /* stray buttons to ignore (custom) */
BM_VAR int bm_layout = BM_AUTO, bm_detected = BM_PLUS, bm_have_custom;
BM_VAR char bm_path[700];

BM_FN void bm_apply(void)
{
    int l = bm_layout == BM_AUTO ? bm_detected : bm_layout;
    if (l == BM_CUSTOM && !bm_have_custom) l = bm_detected;
    memcpy(bm_btn, l == BM_H ? bm_tab_h : l == BM_CUSTOM ? bm_custom : bm_tab_plus, sizeof bm_btn);
}

BM_FN int bm_ignored(int b)
{
    int l = bm_layout == BM_AUTO ? bm_detected : bm_layout;
    if (l == BM_CUSTOM && bm_have_custom) {
        for (int i = 0; i < bm_nign; i++)
            if (bm_ign[i] == b) return 1;
        return 0;
    }
    return l == BM_H && b == 13;
}

/* BM_* for a joystick button number, -1 = not used / ignored */
BM_FN int bm_action(int button)
{
    if (bm_ignored(button)) return -1;
    for (int a = 0; a < BM_COUNT; a++)
        if (bm_btn[a] == button) return a;
    return -1;
}

BM_FN int bm_save(void)
{
    FILE *f = fopen(bm_path, "w");
    if (!f) { fprintf(stderr, "buttons: cannot write %s\n", bm_path); return 0; }
    fprintf(f, "# Button layout for ALL apps on this device (change it in any app: Settings > Buttons)\n");
    fprintf(f, "# layout = auto, plus (RG35XX Plus), h (RG35XX H) or custom (the numbers below)\n");
    fprintf(f, "layout=%s\n", bm_layout_keys[bm_layout]);
    if (bm_have_custom) {
        fprintf(f, "# custom: joystick button numbers, -1 = none (D-pad -1 = the hat)\n");
        for (int a = 0; a < BM_COUNT; a++) fprintf(f, "%s=%d\n", bm_names[a], bm_custom[a]);
        for (int i = 0; i < bm_nign; i++) fprintf(f, "ignore=%d\n", bm_ign[i]);
    }
    fclose(f);
    sync();
    return 1;
}

BM_FN void bm_init(const char *app_dir)
{
    /* the shared file sits in the folder above the app's own folder (Roms/APPS) */
    char dir[600];
    snprintf(dir, sizeof dir, "%s", app_dir && *app_dir ? app_dir : ".");
    char *real = realpath(dir, NULL);
    if (real) { snprintf(dir, sizeof dir, "%s", real); free(real); }
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/') dir[--n] = 0;
    char *sl = strrchr(dir, '/');
    if (sl && sl != dir) *sl = 0;
    snprintf(bm_path, sizeof bm_path, "%s/buttons.cfg", dir);

    /* detect: the RG35XX H has two analog sticks (4 axes), the Plus has none */
    int axes = -1;
    if (SDL_NumJoysticks() > 0) {
        SDL_Joystick *j = SDL_JoystickOpen(0);
        if (j) { axes = SDL_JoystickNumAxes(j); SDL_JoystickClose(j); }
    }
    bm_detected = axes >= 4 ? BM_H : BM_PLUS;
    memcpy(bm_custom, bm_detected == BM_H ? bm_tab_h : bm_tab_plus, sizeof bm_custom);

    FILE *f = fopen(bm_path, "r");
    char line[128];
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq) continue;
        *eq++ = 0;
        if (!strcmp(line, "layout")) {
            for (int l = 0; l < BM_NLAYOUTS; l++)
                if (!strcmp(eq, bm_layout_keys[l])) bm_layout = l;
        } else if (!strcmp(line, "ignore")) {
            if (bm_nign < BM_MAXIGN) bm_ign[bm_nign++] = atoi(eq);
            bm_have_custom = 1;
        } else {
            for (int a = 0; a < BM_COUNT; a++)
                if (!strcmp(line, bm_names[a])) { bm_custom[a] = atoi(eq); bm_have_custom = 1; }
        }
    }
    if (f) fclose(f);
    bm_apply();
    fprintf(stderr, "buttons: %s, layout %s, detected %s (axes %d)\n", bm_path, bm_layout_keys[bm_layout],
            bm_layout_keys[bm_detected], axes);
}

BM_FN const char *bm_layout_label(void)
{
    static char s[48];
    switch (bm_layout) {
    case BM_AUTO: snprintf(s, sizeof s, "Auto (RG35XX %s)", bm_detected == BM_H ? "H" : "Plus"); break;
    case BM_PLUS: snprintf(s, sizeof s, "RG35XX Plus"); break;
    case BM_H: snprintf(s, sizeof s, "RG35XX H"); break;
    default: snprintf(s, sizeof s, bm_have_custom ? "Custom" : "Custom (not set up)"); break;
    }
    return s;
}

/* Settings row: Left / Right. Custom only once it was set up (A on the row = setup). */
BM_FN void bm_layout_cycle(int d)
{
    int n = bm_have_custom ? BM_NLAYOUTS : BM_NLAYOUTS - 1;
    bm_layout = ((bm_layout + d) % n + n) % n;
    bm_apply();
    bm_save();
}

/* ------------------------------------------------ press-each-button setup */

BM_VAR const int bm_steps[] = { BM_UP, BM_DOWN, BM_LEFT, BM_RIGHT, BM_A, BM_B, BM_X, BM_Y, BM_L1, BM_R1, BM_L2,
                                BM_R2, BM_SELECT, BM_START, BM_MENU, BM_VOLUP, BM_VOLDN, BM_L3, BM_R3 };
#define BM_NSTEPS ((int)(sizeof bm_steps / sizeof bm_steps[0]))
#define BM_SKIP_MS 8000   /* no press for this long = this device has no such button */
#define BM_STRAY_MS 400   /* a press this soon after a let-go = a stray button (like H Menu -> 13) */

enum { BMS_OFF, BMS_STEP, BMS_RELEASE, BMS_DONE, BMS_CLOSE };
BM_VAR struct {
    int state, step, done_flag;
    int map[BM_COUNT];
    int ign[BM_MAXIGN], nign;
    int held;            /* the button just captured, waiting for its release (-2 = hat) */
    Uint32 t0, released; /* step start; when the captured button was let go */
    char msg[80];
    Uint32 msg_t;
    int close_btn;       /* button to wait for before closing */
} bms;

BM_FN int bm_setup_active(void) { return bms.state != BMS_OFF; }
BM_FN int bm_setup_done(void) { int d = bms.done_flag; bms.done_flag = 0; return d; }

BM_FN void bm_setup_start(void)
{
    memset(&bms, 0, sizeof bms);
    for (int a = 0; a < BM_COUNT; a++) bms.map[a] = -1;
    bms.state = BMS_STEP;
    bms.held = -1;
    bms.t0 = SDL_GetTicks() + 600; /* the press that opened it is still settling */
}

BM_FN void bm_setup_next(void)
{
    bms.step++;
    bms.t0 = SDL_GetTicks();
    bms.held = -1;
    bms.released = 0;
    bms.state = bms.step >= BM_NSTEPS ? BMS_DONE : BMS_STEP;
}

BM_FN int bm_setup_used_by(int b)
{
    for (int a = 0; a < BM_COUNT; a++)
        if (bms.map[a] == b && b >= 0) return a;
    return -1;
}

BM_FN void bm_setup_tick(void)
{
    Uint32 now = SDL_GetTicks();
    if (bms.state == BMS_STEP && (Sint32)(now - bms.t0) > BM_SKIP_MS) {
        int a = bm_steps[bms.step];
        snprintf(bms.msg, sizeof bms.msg, "%s skipped", bm_labels[a]);
        bms.msg_t = now;
        bm_setup_next();
    }
    if (bms.state == BMS_RELEASE && bms.held < 0 && bms.released && now - bms.released > BM_STRAY_MS) bm_setup_next();
}

/* Takes every input while the setup is open. */
BM_FN int bm_setup_event(const SDL_Event *e)
{
    if (bms.state == BMS_OFF) return 0;
    Uint32 now = SDL_GetTicks();
    bm_setup_tick();
    int is_down = e->type == SDL_JOYBUTTONDOWN, is_up = e->type == SDL_JOYBUTTONUP;
    int b = is_down || is_up ? e->jbutton.button : -1;
    int hat = e->type == SDL_JOYHATMOTION ? e->jhat.value : -1;

    if (bms.state == BMS_CLOSE) {
        if (is_up && b == bms.close_btn) { bms.state = BMS_OFF; bms.done_flag = 1; }
        return 1;
    }
    if (bms.state == BMS_DONE) {
        if (!is_down) return 1;
        /* A / B as just set up (if skipped: as before) */
        int ab = bms.map[BM_A] >= 0 ? bms.map[BM_A] : bm_btn[BM_A];
        int bb = bms.map[BM_B] >= 0 ? bms.map[BM_B] : bm_btn[BM_B];
        int a = b == ab ? BM_A : b == bb ? BM_B : -1;
        if (a == BM_A) { /* save as the custom layout */
            memcpy(bm_custom, bms.map, sizeof bm_custom); /* skipped = -1 (none; D-pad = the hat) */
            memcpy(bm_ign, bms.ign, sizeof bm_ign);
            bm_nign = bms.nign;
            bm_have_custom = 1;
            bm_layout = BM_CUSTOM;
            bm_apply();
            bm_save();
            bms.close_btn = b;
            bms.state = BMS_CLOSE;
        } else if (a == BM_B) {
            bms.close_btn = b;
            bm_setup_start();
            bms.state = BMS_STEP;
        }
        return 1;
    }
    if (bms.state == BMS_RELEASE) {
        if (is_up && b == bms.held) { bms.held = -1; bms.released = now; }
        else if (hat == 0 && bms.held == -2) { bms.held = -1; bms.released = now; }
        else if (is_down && bms.held < 0 && now - bms.released <= BM_STRAY_MS) {
            /* a button that fires by itself when another is let go: ignore it everywhere */
            if (bms.nign < BM_MAXIGN && bm_setup_used_by(b) < 0) bms.ign[bms.nign++] = b;
            snprintf(bms.msg, sizeof bms.msg, "Button %d fires by itself - it will be ignored", b);
            bms.msg_t = now;
        }
        bm_setup_tick();
        return 1;
    }
    /* BMS_STEP */
    if ((Sint32)(now - bms.t0) < 0) return 1; /* settling */
    int want = bm_steps[bms.step];
    int dpad = want <= BM_DOWN;
    if (is_down) {
        for (int i = 0; i < bms.nign; i++)
            if (bms.ign[i] == b) return 1;
        int u = bm_setup_used_by(b);
        if (u >= 0) {
            snprintf(bms.msg, sizeof bms.msg, "That is already %s", bm_labels[u]);
            bms.msg_t = now;
            return 1;
        }
        bms.map[want] = b;
        bms.held = b;
        bms.released = 0;
        bms.state = BMS_RELEASE;
    } else if (hat > 0 && dpad) {
        static const int hv[4] = { SDL_HAT_LEFT, SDL_HAT_RIGHT, SDL_HAT_UP, SDL_HAT_DOWN };
        if (hat == hv[want]) {
            bms.map[want] = -1; /* the hat: works without a button number */
            bms.held = -2;
            bms.released = 0;
            bms.state = BMS_RELEASE;
        }
    }
    return 1;
}

typedef int (*bm_text_fn)(int x, int y, int size, uint32_t c, const char *s);
typedef int (*bm_textw_fn)(int size, const char *s);

BM_FN void bm_fill(uint32_t *fb, int w, int h, int x, int y, int rw, int rh, uint32_t c)
{
    for (int j = y < 0 ? 0 : y; j < y + rh && j < h; j++)
        for (int i = x < 0 ? 0 : x; i < x + rw && i < w; i++) fb[j * w + i] = c;
}

/* Draws the setup over the whole screen ("pilot cockpit" style: orange = waiting, green = done). */
BM_FN void bm_setup_draw(uint32_t *fb, int w, int h, bm_text_fn text, bm_textw_fn text_w)
{
    if (bms.state == BMS_OFF) return;
    bm_setup_tick();
    const uint32_t bg = 0xFF0B0F14u, panel = 0xFF131B24u, line = 0xFF233140u, fg = 0xFFE6EDF3u,
                   dim = 0xFF7D8B99u, orange = 0xFFFFB020u, green = 0xFF4ADE80u;
    Uint32 now = SDL_GetTicks();
    char s[120];
    bm_fill(fb, w, h, 0, 0, w, h, bg);
    bm_fill(fb, w, h, 0, 0, w, 34, panel);
    text(12, 8, 18, fg, "BUTTON SETUP");
    text(w - 12 - text_w(14, "for all apps"), 10, 14, dim, "for all apps");

    if (bms.state == BMS_DONE || bms.state == BMS_CLOSE) {
        text(20, 46, 18, green, "All done. Check the list:");
        for (int k = 0; k < BM_NSTEPS; k++) {
            int a = bm_steps[k], col = k < 10 ? 0 : 1, row = k < 10 ? k : k - 10;
            int x = 24 + col * 300, y = 80 + row * 26;
            int v = bms.map[a];
            if (a <= BM_DOWN && v < 0) snprintf(s, sizeof s, "D-pad");
            else if (v < 0) snprintf(s, sizeof s, "none");
            else snprintf(s, sizeof s, "button %d", v);
            text(x, y, 16, dim, a == BM_L3 ? "L3" : a == BM_R3 ? "R3" : bm_labels[a]);
            text(x + 150, y, 16, v < 0 && a > BM_DOWN ? dim : fg, s);
        }
        if (bms.nign) {
            int l = snprintf(s, sizeof s, "Ignored (fire by themselves):");
            for (int i = 0; i < bms.nign && l < (int)sizeof s - 8; i++) l += snprintf(s + l, sizeof s - l, " %d", bms.ign[i]);
            text(24, 80 + 10 * 26 + 4, 15, dim, s);
        }
        bm_fill(fb, w, h, 0, h - 40, w, 40, panel);
        text(16, h - 30, 18, green, "A = SAVE");
        text(170, h - 30, 18, fg, "B = START AGAIN");
        return;
    }

    int a = bm_steps[bms.step < BM_NSTEPS ? bms.step : BM_NSTEPS - 1];
    snprintf(s, sizeof s, "%d / %d", bms.step + 1, BM_NSTEPS);
    text(20, 50, 16, dim, s);
    /* progress bar */
    bm_fill(fb, w, h, 20, 74, w - 40, 6, line);
    bm_fill(fb, w, h, 20, 74, (w - 40) * bms.step / BM_NSTEPS, 6, green);

    const char *p = "Press";
    text((w - text_w(22, p)) / 2, 120, 22, dim, p);
    const char *lab = a <= BM_DOWN ? (a == BM_UP ? "D-PAD UP" : a == BM_DOWN ? "D-PAD DOWN" : a == BM_LEFT ? "D-PAD LEFT" : "D-PAD RIGHT")
                                   : bm_labels[a];
    int big = strlen(lab) > 12 ? 30 : 56;
    uint32_t c = bms.state == BMS_RELEASE ? green : orange;
    text((w - text_w(big, lab)) / 2, 160, big, c, lab);

    if (bms.state == BMS_RELEASE) {
        const char *t = bms.held >= 0 || bms.held == -2 ? "Got it - let go" : "Got it";
        text((w - text_w(18, t)) / 2, 250, 18, green, t);
    } else if ((Sint32)(now - bms.t0) >= 0) {
        int left = (BM_SKIP_MS - (int)(now - bms.t0) + 999) / 1000;
        snprintf(s, sizeof s, "No such button? It is skipped in %d s", left < 0 ? 0 : left);
        text((w - text_w(16, s)) / 2, 250, 16, dim, s);
        int bw = (w - 200) * (int)(now - bms.t0) / BM_SKIP_MS;
        bm_fill(fb, w, h, 100, 280, w - 200, 4, line);
        bm_fill(fb, w, h, 100, 280, bw > w - 200 ? w - 200 : bw, 4, orange);
    }
    if (bms.msg[0] && now - bms.msg_t < 2500) text((w - text_w(16, bms.msg)) / 2, 320, 16, orange, bms.msg);

    bm_fill(fb, w, h, 0, h - 34, w, 34, panel);
    text(12, h - 26, 15, dim, "Press each button once when asked.");
}

#endif

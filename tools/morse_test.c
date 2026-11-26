/* Offline Morse decoder test: synthesises CW audio (with noise) at several
 * speeds and tones, feeds it to the decoder and prints what comes out.
 * Build: gcc -O2 -I src -o build/morse_test tools/morse_test.c src/morse.c -lm -lpthread */
#include "morse.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *code_of(char c)
{
    static const char *az[] = { ".-", "-...", "-.-.", "-..", ".", "..-.", "--.", "....", "..", ".---", "-.-",
                                ".-..", "--", "-.", "---", ".--.", "--.-", ".-.", "...", "-", "..-", "...-",
                                ".--", "-..-", "-.--", "--.." };
    static const char *dg[] = { "-----", ".----", "..---", "...--", "....-", ".....", "-....", "--...", "---..", "----." };
    if (c >= 'A' && c <= 'Z') return az[c - 'A'];
    if (c >= '0' && c <= '9') return dg[c - '0'];
    if (c == '/') return "-..-.";
    if (c == '?') return "..--..";
    if (c == '=') return "-...-";
    return NULL;
}

static double gauss(void)
{
    double u = (rand() + 1.0) / (RAND_MAX + 2.0), v = (rand() + 1.0) / (RAND_MAX + 2.0);
    return sqrt(-2 * log(u)) * cos(2 * M_PI * v);
}

/* appends `units` dot-lengths of tone (on) or silence to the decoder */
static void emit(morse *m, int on, double units, double wpm, double hz, double rate, double amp, double noise)
{
    static double ph;
    int n = (int)(units * 1.2 / wpm * rate);
    int16_t buf[256];
    int k = 0;
    for (int i = 0; i < n; i++) {
        double x = noise * gauss();
        if (on) {
            /* 4 ms raised-cosine edges like a real keyer */
            double t = i / rate, e = 0.004, env = 1;
            if (t < e) env = 0.5 - 0.5 * cos(M_PI * t / e);
            else if (t > n / rate - e) env = 0.5 - 0.5 * cos(M_PI * (n / rate - t) / e);
            x += amp * env * sin(ph);
        }
        ph += 2 * M_PI * hz / rate;
        double v = x * 32767;
        buf[k++] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        if (k == 256) { morse_feed(m, buf, k, rate); k = 0; }
    }
    if (k) morse_feed(m, buf, k, rate);
}

static int lev(const char *a, const char *b) /* edit distance */
{
    int la = (int)strlen(a), lb = (int)strlen(b);
    static int d[300][300];
    for (int i = 0; i <= la; i++) d[i][0] = i;
    for (int j = 0; j <= lb; j++) d[0][j] = j;
    for (int i = 1; i <= la; i++)
        for (int j = 1; j <= lb; j++) {
            int c = d[i - 1][j - 1] + (a[i - 1] != b[j - 1]);
            if (d[i - 1][j] + 1 < c) c = d[i - 1][j] + 1;
            if (d[i][j - 1] + 1 < c) c = d[i][j - 1] + 1;
            d[i][j] = c;
        }
    return d[la][lb];
}

static int run(const char *msg, double wpm, double hz, double noise)
{
    const double rate = 12000, amp = 0.3;
    morse *m = morse_create();
    emit(m, 0, 10, wpm, hz, rate, amp, noise);
    char twice[256];
    snprintf(twice, sizeof twice, "%s %s", msg, msg); /* first copy: settling in; second must be exact */
    for (const char *p = twice; *p; p++) {
        if (*p == ' ') { emit(m, 0, 4, wpm, hz, rate, amp, noise); continue; } /* + 3 after the char = 7 */
        const char *c = code_of(*p);
        for (const char *e = c; *e; e++) {
            emit(m, 1, *e == '-' ? 3 : 1, wpm, hz, rate, amp, noise);
            emit(m, 0, e[1] ? 1 : 3, wpm, hz, rate, amp, noise);
        }
    }
    emit(m, 0, 20, wpm, hz, rate, amp, noise);
    char out[1024];
    morse_get_text(m, out, sizeof out);
    morse_status st;
    morse_get_status(m, &st);
    /* compare without spaces at the ends */
    char *o = out;
    while (*o == ' ') o++;
    size_t l = strlen(o);
    while (l && o[l - 1] == ' ') o[--l] = 0;
    size_t ml = strlen(msg);
    int ok = l >= ml && !strcmp(o + l - ml, msg) && (l == ml || o[l - ml - 1] == ' ');
    /* character errors over both copies, as a share of the sent text */
    char sent[256];
    snprintf(sent, sizeof sent, "%s %s", msg, msg);
    fprintf(stderr, "CER %.4f\n", lev(o, sent) / (double)strlen(sent));
    printf("%s wpm=%4.0f tone=%4.0f noise=%.2f -> est %4.1f wpm %4.0f Hz  '%s'\n", ok ? "OK  " : "FAIL", wpm, hz, noise,
           st.wpm, st.pitch_hz, o);
    return ok;
}

int main(int argc, char **argv)
{
    const char *msg = "CQ CQ DE DU1ABC DU1ABC PSE K";
    if (argc == 3 && !strcmp(argv[1], "noise")) { /* static only, 60 s: should print (almost) nothing */
        morse *m = morse_create();
        srand(7);
        emit(m, 0, 1000, 20, 700, 12000, 0, atof(argv[2]));
        char out[1024];
        int l = morse_get_text(m, out, sizeof out);
        printf("noise only %.2f: %d chars '%s'\n", atof(argv[2]), l, out);
        return l > 3;
    }
    if (argc == 3 && !strcmp(argv[1], "voice")) { /* speech-like bursts over a weak floor, 60 s */
        morse *m = morse_create();
        srand(11);
        double lvl = atof(argv[2]);
        for (int k = 0; k < 300; k++) { /* syllables 80-300 ms, pauses 30-200 ms */
            double on = 0.08 + 0.22 * rand() / RAND_MAX, off = 0.03 + 0.17 * rand() / RAND_MAX;
            emit(m, 0, on * 20 / 1.2, 20, 700, 12000, 0, lvl);  /* units at 20 WPM = 60 ms */
            emit(m, 0, off * 20 / 1.2, 20, 700, 12000, 0, 0.02);
        }
        char out[1024];
        int l = morse_get_text(m, out, sizeof out);
        printf("voice-like %.2f: %d chars '%.80s'\n", lvl, l, out);
        return l > 10;
    }
    if (argc == 4 && !strcmp(argv[1], "file")) { /* real recording: s16 mono raw, rate */
        FILE *f = fopen(argv[2], "rb");
        if (!f) { perror(argv[2]); return 1; }
        morse *m = morse_create();
        double rate = atof(argv[3]);
        int16_t buf[512];
        size_t n;
        while ((n = fread(buf, 2, 512, f)) > 0) morse_feed(m, buf, (int)n, rate);
        fclose(f);
        static char out[8192];
        morse_get_text(m, out, sizeof out);
        morse_status st;
        morse_get_status(m, &st);
        printf("est %.1f wpm, tone %.0f Hz, snr %.0f dB\n%s\n", st.wpm, st.pitch_hz, st.snr_db, out);
        return 0;
    }
    if (argc == 5) { /* one case: wpm tone noise seed */
        srand((unsigned)atoi(argv[4]));
        return !run(msg, atof(argv[1]), atof(argv[2]), atof(argv[3]));
    }
    static const double wpms[] = { 8, 12, 18, 25, 32, 40 };
    static const double tones[] = { 500, 650, 800 };
    static const double noises[] = { 0.02, 0.10, 0.20 };
    int pass = 0, total = 0;
    for (unsigned a = 0; a < 6; a++)
        for (unsigned b = 0; b < 3; b++)
            for (unsigned c = 0; c < 3; c++) {
                srand(1234 + a * 10 + b * 3 + c);
                pass += run(msg, wpms[a], tones[b], noises[c]);
                total++;
            }
    printf("%d/%d passed\n", pass, total);
    return pass == total ? 0 : 1;
}

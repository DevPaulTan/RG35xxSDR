/* Local RTL-SDR source (see rtl.h). */
#define _GNU_SOURCE /* pthread_tryjoin_np */
#include "rtl.h"
#include "dsp.h"
#include "ws.h" /* net_connect (SpyServer) */
#include "atsfine.h"

#include <errno.h>
#include <poll.h>
#include <sys/socket.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WF_FFT 2048
#define OUT_BINS 1024
#define WF_LPS 25
#define SPY_FLOOR_DBM -120.0f /* where a SpyServer's noise floor is shown (no calibrated level) */

/* ---------------- the dongle, through the rtl_tcp program ----------------
 * The RTL-SDR driver (rtl-sdr-blog librtlsdr, GPL-2.0) is NOT loaded into this app: the
 * app starts the driver's own rtl_tcp program (rtlsdr/bin, shipped unchanged with its
 * licence) as a separate process and talks to it over a local socket - commands in, raw
 * 8-bit I/Q out. The
 * driver picks the right way for each dongle itself: RTL-SDR Blog V4 / V4 Lite = its HF
 * upconverter, V3 and other R820T dongles = direct sampling below 24 MHz, others plain. */

typedef void (*rtl_read_cb)(unsigned char *buf, uint32_t len, void *ctx);
static struct {
    void *h;
    int (*get_device_count)(void);
    const char *(*get_device_name)(uint32_t);
    int (*open)(void **dev, uint32_t index);
    int (*close)(void *dev);
    int (*set_center_freq)(void *dev, uint32_t f);
    int (*set_sample_rate)(void *dev, uint32_t r);
    int (*set_tuner_gain_mode)(void *dev, int manual);
    int (*set_tuner_gain)(void *dev, int g);
    int (*get_tuner_gains)(void *dev, int *g);
    int (*set_freq_correction)(void *dev, int ppm);
    int (*set_bias_tee)(void *dev, int on); /* optional (rtl-sdr-blog) */
    int (*reset_buffer)(void *dev);
    int (*read_async)(void *dev, rtl_read_cb cb, void *ctx, uint32_t num, uint32_t len);
    int (*cancel_async)(void *dev);
} L;
/* USB IDs of every RTL2832U dongle the driver knows (rtl-sdr-blog librtlsdr known_devices):
 * RTL-SDR Blog V3 / V4, NooElec, Terratec, generic DVB-T sticks ... */
static const unsigned short rtl_ids[][2] = {
    { 0x0bda, 0x2832 }, { 0x0bda, 0x2838 }, { 0x0413, 0x6680 }, { 0x0413, 0x6f0f }, { 0x0458, 0x707f },
    { 0x0ccd, 0x00a9 }, { 0x0ccd, 0x00b3 }, { 0x0ccd, 0x00b4 }, { 0x0ccd, 0x00b5 }, { 0x0ccd, 0x00b7 },
    { 0x0ccd, 0x00b8 }, { 0x0ccd, 0x00b9 }, { 0x0ccd, 0x00c0 }, { 0x0ccd, 0x00c6 }, { 0x0ccd, 0x00d3 },
    { 0x0ccd, 0x00d7 }, { 0x0ccd, 0x00e0 }, { 0x1554, 0x5020 }, { 0x15f4, 0x0131 }, { 0x15f4, 0x0133 },
    { 0x185b, 0x0620 }, { 0x185b, 0x0650 }, { 0x185b, 0x0680 }, { 0x1b80, 0xd393 }, { 0x1b80, 0xd394 },
    { 0x1b80, 0xd395 }, { 0x1b80, 0xd397 }, { 0x1b80, 0xd398 }, { 0x1b80, 0xd39d }, { 0x1b80, 0xd3a4 },
    { 0x1b80, 0xd3a8 }, { 0x1b80, 0xd3af }, { 0x1b80, 0xd3b0 }, { 0x1d19, 0x1101 }, { 0x1d19, 0x1102 },
    { 0x1d19, 0x1103 }, { 0x1d19, 0x1104 }, { 0x1f4d, 0xa803 }, { 0x1f4d, 0xb803 }, { 0x1f4d, 0xc803 },
    { 0x1f4d, 0xd286 }, { 0x1f4d, 0xd803 },
};

int rtl_usb_present(void)
{
    if (getenv("SDR_RTL_TCP") || getenv("SDR_RTL_FAKE")) return 1; /* dev aids (PC tests) */
    DIR *dd = opendir("/sys/bus/usb/devices");
    struct dirent *e;
    int found = 0;
    while (dd && (e = readdir(dd)) && !found) {
        char p[300], v[8] = "", pr[8] = "";
        snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/idVendor", e->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        if (!fgets(v, sizeof v, f)) v[0] = 0;
        fclose(f);
        snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/idProduct", e->d_name);
        if ((f = fopen(p, "r"))) { if (!fgets(pr, sizeof pr, f)) pr[0] = 0; fclose(f); }
        unsigned vi = (unsigned)strtoul(v, NULL, 16), pi = (unsigned)strtoul(pr, NULL, 16);
        for (unsigned i = 0; i < sizeof rtl_ids / sizeof rtl_ids[0] && !found; i++)
            found = vi == rtl_ids[i][0] && pi == rtl_ids[i][1];
    }
    if (dd) closedir(dd);
    return found;
}

/* tuner gains in tenths of dB, by tuner type (as the driver lists them) */
enum { TUNER_UNKNOWN, TUNER_E4000, TUNER_FC0012, TUNER_FC0013, TUNER_FC2580, TUNER_R820T, TUNER_R828D };
static const int e4k_gains[] = { -10, 15, 40, 65, 90, 115, 140, 165, 190, 215, 240, 290, 340, 420 };
static const int fc0012_gains[] = { -99, -40, 71, 179, 192 };
static const int fc0013_gains[] = { -99, -73, -65, -63, -60, -58, -54, 58, 61, 63, 65, 67, 68, 70, 71,
                                    179, 181, 182, 184, 186, 188, 191, 197 };
static const int r82xx_gains[] = { 0, 9, 14, 27, 37, 77, 87, 125, 144, 157, 166, 197, 207, 229, 254,
                                   280, 297, 328, 338, 364, 372, 386, 402, 421, 434, 439, 445, 480, 496 };
static const char *const tuner_names[] = { "unknown", "E4000", "FC0012", "FC0013", "FC2580", "R820T", "R828D" };

#define RTL_TCP_BIN "rtlsdr/bin/rtl_tcp"
#define RTL_TCP_PORT 17234 /* only on 127.0.0.1 */
static struct { pid_t pid; int fd, tuner; volatile int stop; } T = { -1, -1, 0, 0 };

static int tcp_count(void) { return getenv("SDR_RTL_TCP") || rtl_usb_present() ? 1 : 0; }
static const char *tcp_name(uint32_t i)
{
    static char n[80];
    snprintf(n, sizeof n, "RTL-SDR (rtl_tcp, tuner %s)", tuner_names[T.tuner >= 0 && T.tuner <= TUNER_R828D ? T.tuner : 0]);
    return n;
}
static int tcp_cmd(uint8_t c, uint32_t v)
{
    if (T.fd < 0) return -1;
    uint8_t b[5] = { c, (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    return send(T.fd, b, 5, MSG_NOSIGNAL) == 5 ? 0 : -1;
}
static void tcp_kill(void)
{
    if (T.fd >= 0) { close(T.fd); T.fd = -1; }
    if (T.pid > 0) {
        kill(T.pid, SIGTERM);
        for (int i = 0; i < 30; i++) { if (waitpid(T.pid, NULL, WNOHANG) == T.pid) { T.pid = -1; break; } usleep(50000); }
        if (T.pid > 0) { kill(T.pid, SIGKILL); waitpid(T.pid, NULL, 0); }
        T.pid = -1;
    }
}
/* an rtl_tcp left running by a crashed earlier run would hold the dongle: stop it */
static void tcp_kill_stale(void)
{
    char want[480], cwd[400];
    if (!getcwd(cwd, sizeof cwd)) return;
    snprintf(want, sizeof want, "%s/%s", cwd, RTL_TCP_BIN);
    DIR *dd = opendir("/proc");
    struct dirent *e;
    while (dd && (e = readdir(dd))) {
        int pid = atoi(e->d_name);
        if (pid <= 1 || pid == (int)getpid()) continue;
        char p[64], exe[480];
        snprintf(p, sizeof p, "/proc/%d/exe", pid);
        ssize_t n = readlink(p, exe, sizeof exe - 1);
        if (n <= 0) continue;
        exe[n] = 0;
        if (strcmp(exe, want)) continue;
        fprintf(stderr, "[rtl] stopping a leftover rtl_tcp (pid %d)\n", pid);
        kill(pid, SIGKILL);
        usleep(300000);
    }
    if (dd) closedir(dd);
}

static int tcp_open(void **d, uint32_t idx)
{
    tcp_kill();
    if (!getenv("SDR_RTL_TCP")) tcp_kill_stale();
    char host[64] = "127.0.0.1";
    int port = RTL_TCP_PORT;
    const char *ext = getenv("SDR_RTL_TCP"); /* dev aid: an rtl_tcp already running, "host:port" */
    if (ext) {
        snprintf(host, sizeof host, "%s", ext);
        char *c = strrchr(host, ':');
        if (c) { *c = 0; port = atoi(c + 1); }
    } else {
        char cwd[400], lib[480], ld[520], ps[16];
        if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, ".");
        snprintf(lib, sizeof lib, "%s/rtlsdr/lib", cwd);
        snprintf(ld, sizeof ld, "LD_LIBRARY_PATH=%s", lib);
        snprintf(ps, sizeof ps, "%d", port);
        /* -l: small USB transfers (32 KB = 5 ms at 3.2 MS/s, 64 ms at 0.25 MS/s) so the
         * samples come in a steady stream; stock rtl_tcp uses 256 KB (40 ms .. 1 s), which made
         * the sound choppy on the Plus. -l is our one-line addition (tools/rtl_tcp_buflen.patch).
         * -b 48: 1.5 MB of transfers queued on USB, so a busy moment loses nothing. */
        char *argv[] = { RTL_TCP_BIN, "-a", "127.0.0.1", "-p", ps, "-s", "2048000", "-l", "32768", "-b", "48", NULL };
        char *envp[] = { ld, "PATH=/usr/bin:/bin", NULL };
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0); /* ("set freq ..." per command) */
        int rc = posix_spawn(&T.pid, RTL_TCP_BIN, &fa, NULL, argv, envp); /* (its errors stay on stderr = log.txt) */
        posix_spawn_file_actions_destroy(&fa);
        if (rc) { fprintf(stderr, "[rtl] cannot start %s: %s\n", RTL_TCP_BIN, strerror(rc)); T.pid = -1; return -1; }
    }
    /* connect (rtl_tcp needs a moment to open the dongle) */
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, host, &a.sin_addr);
    for (int i = 0; i < 60 && T.fd < 0; i++) {
        if (T.pid > 0 && waitpid(T.pid, NULL, WNOHANG) == T.pid) { T.pid = -1; break; } /* it gave up (busy / gone) */
        int s = socket(AF_INET, SOCK_STREAM, 0);
        int rb = 256 * 1024; /* small: little stale I/Q queued after a retune */
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rb, sizeof rb);
        if (connect(s, (struct sockaddr *)&a, sizeof a) == 0) T.fd = s;
        else { close(s); usleep(100000); }
    }
    if (T.fd < 0) { fprintf(stderr, "[rtl] rtl_tcp did not answer\n"); tcp_kill(); return -1; }
    /* "RTL0", tuner type, gain count (big-endian) */
    uint8_t h[12];
    int got = 0;
    while (got < 12) {
        struct pollfd p = { T.fd, POLLIN, 0 };
        if (poll(&p, 1, 4000) <= 0) break;
        ssize_t n = recv(T.fd, h + got, 12 - got, 0);
        if (n <= 0) break;
        got += (int)n;
    }
    if (got < 12 || memcmp(h, "RTL0", 4)) { fprintf(stderr, "[rtl] no rtl_tcp header\n"); tcp_kill(); return -1; }
    T.tuner = (h[4] << 24) | (h[5] << 16) | (h[6] << 8) | h[7];
    fprintf(stderr, "[rtl] rtl_tcp running (pid %d), tuner %s\n", (int)T.pid, tuner_names[T.tuner >= 0 && T.tuner <= TUNER_R828D ? T.tuner : 0]);
    *d = &T;
    return 0;
}
static int tcp_close(void *d) { tcp_kill(); return 0; }
static int tcp_setf(void *d, uint32_t f) { return tcp_cmd(0x01, f); }
static int tcp_setr(void *d, uint32_t r) { return tcp_cmd(0x02, r); }
static int tcp_gmode(void *d, int manual) { return tcp_cmd(0x03, (uint32_t)manual); }
static int tcp_gain(void *d, int g) { return tcp_cmd(0x04, (uint32_t)g); }
static int tcp_ppm(void *d, int ppm) { return tcp_cmd(0x05, (uint32_t)ppm); }
static int tcp_bias(void *d, int on) { return tcp_cmd(0x0e, (uint32_t)on); }
static int tcp_gains(void *d, int *g)
{
    const int *t = r82xx_gains;
    int n = (int)(sizeof r82xx_gains / sizeof r82xx_gains[0]);
    if (T.tuner == TUNER_E4000) { t = e4k_gains; n = (int)(sizeof e4k_gains / sizeof e4k_gains[0]); }
    else if (T.tuner == TUNER_FC0012) { t = fc0012_gains; n = (int)(sizeof fc0012_gains / sizeof fc0012_gains[0]); }
    else if (T.tuner == TUNER_FC0013) { t = fc0013_gains; n = (int)(sizeof fc0013_gains / sizeof fc0013_gains[0]); }
    else if (T.tuner == TUNER_FC2580) { n = 0; }
    if (g) memcpy(g, t, sizeof(int) * (size_t)n);
    return n;
}
/* drop what is queued in the socket: the samples after this are from where the tuner is now */
static int tcp_reset(void *d)
{
    uint8_t junk[16384];
    for (int i = 0; i < 64; i++) {
        struct pollfd p = { T.fd, POLLIN, 0 };
        if (poll(&p, 1, 0) <= 0) break;
        ssize_t n = recv(T.fd, junk, sizeof junk & ~1u, MSG_DONTWAIT); /* (even: I/Q pairs stay aligned) */
        if (n <= 0) break;
        if (n & 1) { uint8_t one; recv(T.fd, &one, 1, 0); } /* keep I/Q pairs aligned */
    }
    return 0;
}
static int tcp_read(void *d, rtl_read_cb cb, void *ctx, uint32_t num, uint32_t len)
{
    T.stop = 0;
    uint8_t *b = malloc(len);
    if (!b) return -1;
    uint32_t have = 0;
    while (!T.stop) {
        struct pollfd p = { T.fd, POLLIN, 0 };
        int pr = poll(&p, 1, 100);
        if (pr < 0 && errno != EINTR) break;
        if (pr <= 0) continue;
        ssize_t n = recv(T.fd, b + have, len - have, 0);
        if (n == 0) break; /* rtl_tcp went away: the dongle was unplugged */
        if (n < 0) { if (errno == EINTR || errno == EAGAIN) continue; break; }
        have += (uint32_t)n;
        if (have == len) { cb(b, len, ctx); have = 0; }
    }
    free(b);
    return 0;
}
static int tcp_cancel(void *d) { T.stop = 1; return 0; }
static void tcp_install(void)
{
    L.h = &T;
    L.get_device_count = tcp_count;
    L.get_device_name = tcp_name;
    L.open = tcp_open;
    L.close = tcp_close;
    L.set_center_freq = tcp_setf;
    L.set_sample_rate = tcp_setr;
    L.set_tuner_gain_mode = tcp_gmode;
    L.set_tuner_gain = tcp_gain;
    L.get_tuner_gains = tcp_gains;
    L.set_freq_correction = tcp_ppm;
    L.set_bias_tee = tcp_bias;
    L.reset_buffer = tcp_reset;
    L.read_async = tcp_read;
    L.cancel_async = tcp_cancel;
}
static int lib_load(char *err, size_t en)
{
    if (!getenv("SDR_RTL_TCP") && access(RTL_TCP_BIN, X_OK) != 0) {
        snprintf(err, en, "RTL-SDR driver missing (rtlsdr/bin/rtl_tcp)");
        return 0;
    }
    tcp_install();
    return 1;
}

/* ---- dev aid: src "sim" = a pretend dongle (PC tests of tuning / the swept wide view).
 * Carriers every 400 kHz on FM (88.1..107.9 MHz) and every 36 kHz on MW, plus noise. ---- */
static double sim_center = 100e6;
static int sim_rate = 2048000;
static volatile int sim_stop;
static int sim_count(void) { return 1; }
static const char *sim_name(uint32_t i) { return "Simulated RTL-SDR"; }
static int sim_open(void **d, uint32_t i) { *d = (void *)&sim_center; return 0; }
static int sim_nop(void *d) { return 0; }
static int sim_setf(void *d, uint32_t f) { sim_center = f; return 0; }
static int sim_setr(void *d, uint32_t r) { sim_rate = (int)r; return 0; }
static int sim_int(void *d, int v) { return 0; }
static int sim_gains(void *d, int *g) { if (g) { g[0] = 0; g[1] = 297; g[2] = 496; } return 3; }
static int sim_cancel(void *d) { sim_stop = 1; return 0; }
static int sim_read(void *d, rtl_read_cb cb, void *ctx, uint32_t num, uint32_t len)
{
    sim_stop = 0;
    uint8_t *b = malloc(len);
    int pairs = (int)(len / 2);
    double ph[64] = { 0 };
    unsigned rs = 1;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    /* like a real dongle: the transfers already queued (num) still hold the old frequency */
    double c_now = sim_center, c_next = sim_center;
    unsigned lag = 0;
    while (!sim_stop) {
        if (sim_center != c_next) { c_next = sim_center; lag = num; }
        if (lag && !--lag) c_now = c_next;
        if (!lag) c_now = c_next;
        double c = c_now, sr = sim_rate, fs[64];
        int n = 0;
        for (double f = 88.1e6; f < 108e6 && n < 64; f += 400e3) if (fabs(f - c) < sr / 2) fs[n++] = f - c;
        for (double f = 558e3; f < 1602e3 && n < 64; f += 36e3) if (fabs(f - c) < sr / 2) fs[n++] = f - c;
        for (int k = 0; k < pairs; k++) {
            double i = 0, q = 0;
            for (int s = 0; s < n; s++) {
                ph[s] += 2 * M_PI * fs[s] / sr;
                i += 12 * cos(ph[s]);
                q += 12 * sin(ph[s]);
            }
            rs = rs * 1103515245u + 12345u;
            i += ((rs >> 16) & 7) - 3.5;
            rs = rs * 1103515245u + 12345u;
            q += ((rs >> 16) & 7) - 3.5;
            int vi = (int)lround(127.5 + i), vq = (int)lround(127.5 + q);
            b[2 * k] = vi < 0 ? 0 : vi > 255 ? 255 : vi;
            b[2 * k + 1] = vq < 0 ? 0 : vq > 255 ? 255 : vq;
        }
        for (int s = 0; s < 64; s++) ph[s] = fmod(ph[s], 2 * M_PI);
        if (!getenv("SDR_RTL_SIM_SILENT")) cb(b, len, ctx); /* dev aid: a dongle that opens but sends nothing */
        long ns = (long)(1e9 * pairs / sr);
        t.tv_nsec += ns;
        while (t.tv_nsec >= 1000000000L) { t.tv_nsec -= 1000000000L; t.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
    }
    free(b);
    return 0;
}
static void sim_install(void)
{
    L.get_device_count = sim_count;
    L.get_device_name = sim_name;
    L.open = sim_open;
    L.close = sim_nop;
    L.set_center_freq = sim_setf;
    L.set_sample_rate = sim_setr;
    L.set_tuner_gain_mode = sim_int;
    L.set_tuner_gain = sim_int;
    L.get_tuner_gains = sim_gains;
    L.set_freq_correction = sim_int;
    L.set_bias_tee = sim_int;
    L.reset_buffer = sim_nop;
    L.read_async = sim_read;
    L.cancel_async = sim_cancel;
}

int rtl_lib_ok(void)
{
    char e[96];
    return lib_load(e, sizeof e);
}

/* ---------------- the source ---------------- */

struct rtl {
    kiwi_callbacks cb;
    pthread_mutex_t lock;
    pthread_t th;
    int thread_on;
    volatile int stop;
    kiwi_state state;
    char msg[160];
    char src[480];

    /* wanted */
    double freq_hz;
    rd_mode mode;
    int lo, hi;
    int gain, rate, ppm, bias;
    /* live */
    double center_hz;
    int gen, cur_rate;
    int vzoom;
    double vcenter;
    int dirty_center, dirty_gain, dirty_ppm, dirty_bias, restart;
    volatile unsigned rx_n; /* USB transfers received (the no-data watchdog watches it) */
    double page_lo, page_hi; /* band page the tuner is centred on (rtl_center_band); 0 = none */
    /* Samples already in the USB buffers when the tuner moves were taken at the OLD centre
     * (~12 transfers, ~0.2 s). smp_center = the centre the arriving samples belong to: the
     * demodulator and the waterfall use it, and it becomes center_hz only once the
     * transfers queued before the move have come through (fence). Without this the
     * waterfall drew old samples at the new place and snapped back (rubber band). */
    double smp_center, fence_center;
    unsigned fence_n;
    int fence_on, wf_skip;
    volatile int stereo, pilot; /* FM stereo wanted / the station's pilot is locked */

    /* SpyServer source ("spy:host:port"): where the I/Q window may be centred
     * (ClientSync: the whole device range with control, else around the owner's setting) */
    int spy;
    double spy_cmin, spy_cmax;   /* allowed I/Q centre (Hz); 0/0 = unknown */
    double spy_fmin, spy_fmax;   /* the device's tuning range (Hz) */
    int spy_control;             /* this client may move the device */
    int spy_control_changes;     /* counts gains / losses of control during a session (rtl_spy_control) */
    /* SpyServer, the Kiwi / OpenWebRX way: the waterfall is the server's own FFT of its whole
     * band (center_hz / cur_rate = that window, as the dongle's), and the sound comes from a
     * narrow I/Q stream around the dial (spy_iq_center / spy_iq_rate) */
    double spy_iq_center;
    int spy_iq_rate;
    double spy_fft_min, spy_fft_max; /* allowed FFT centre (Hz); 0/0 = unknown */
    float spy_cal;               /* server FFT dB -> the I/Q stream's dBm scale (matched) */
    float spy_anchor;            /* server FFT dB -> what is shown: noise floor at SPY_FLOOR_DBM */
    int spy_cal_n;
    float spy_srv[4096];         /* the last server FFT line (dB) and its window */
    int spy_srv_n, spy_srv_lines;
    double spy_srv_c, spy_srv_span;
    int ngains, gains[64];
    int applied_gain;        /* gain in the tuner now (tenths; -1 = tuner AGC) */
    float level_dbm;
    /* signal report (rtl_get_signal) */
    int sig_ok;
    float sig_peak, sig_floor;
    long long sig_clip, sig_total;

    rdsp *dsp;
    void *dev;
    int16_t *aud;
    int aud_cap;
    float line[WF_FFT];

    /* swept wide view (vzoom < 0): the tuner hops across the span, no sound */
    int wide_now;            /* the stream is in sweep mode */
    int buf_num;             /* async transfers in flight / length (bytes) */
    uint32_t buf_len;
    pthread_cond_t sw_cond;
    int sw_skip, sw_have, sw_need; /* transfers still to drop after a hop; pairs captured / wanted */
    uint8_t *sw_buf;
};

rtl *rtl_create(const kiwi_callbacks *cb)
{
    rtl *r = calloc(1, sizeof *r);
    r->cb = *cb;
    pthread_mutex_init(&r->lock, NULL);
    pthread_cond_init(&r->sw_cond, NULL);
    r->state = KIWI_IDLE;
    r->freq_hz = 98.7e6;
    r->center_hz = 98.95e6;
    r->mode = RD_WFM;
    r->lo = -100000;
    r->hi = 100000;
    r->gain = RTL_GAIN_BY_BAND;
    r->applied_gain = -9999;
    r->rate = 2048000;
    r->level_dbm = -150;
    return r;
}

void rtl_destroy(rtl *r)
{
    if (!r) return;
    rtl_stop(r);
    pthread_mutex_destroy(&r->lock);
    pthread_cond_destroy(&r->sw_cond);
    free(r->sw_buf);
    free(r->aud);
    free(r);
}

static void set_state(rtl *r, kiwi_state s, const char *msg)
{
    pthread_mutex_lock(&r->lock);
    r->state = s;
    snprintf(r->msg, sizeof r->msg, "%s", msg ? msg : "");
    pthread_mutex_unlock(&r->lock);
    if (msg && msg[0]) fprintf(stderr, "[rtl] %s\n", msg);
}

kiwi_state rtl_status(rtl *r, char *msg, size_t n)
{
    pthread_mutex_lock(&r->lock);
    kiwi_state s = r->state;
    if (msg && n) snprintf(msg, n, "%s", r->msg);
    pthread_mutex_unlock(&r->lock);
    return s;
}

static rd_mode mode_of(const char *m)
{
    if (!m) return RD_AM;
    if (!strcmp(m, "wfm")) return RD_WFM;
    if (!strcmp(m, "nfm") || !strcmp(m, "nbfm")) return RD_NFM;
    if (!strcmp(m, "usb")) return RD_USB;
    if (!strcmp(m, "lsb")) return RD_LSB;
    if (!strcmp(m, "cw")) return RD_CW;
    if (!strcmp(m, "sam")) return RD_SAM;
    return RD_AM;
}

/* Moves the tuner if f is not comfortably inside the window. The channel is then put a
 * quarter of the span below the centre, away from the DC spot. Called with lock held. */
static void place_center(rtl *r, double f)
{
    double sr = r->cur_rate ? r->cur_rate : r->rate;
    double edge = sr * 0.06 + (r->mode == RD_WFM ? 100000 : 10000);
    double lo = r->center_hz - sr / 2 + edge, hi = r->center_hz + sr / 2 - edge;
    if (r->spy) {
        /* SpyServer sound window: the narrow I/Q stream stays put while the channel fits in it */
        double ir = r->spy_iq_rate, half = fmax(fabs((double)r->lo), fabs((double)r->hi)) + 1000;
        if (!ir || fabs(f - r->spy_iq_center) > ir / 2 - half) {
            double ic = round(f / 100) * 100;
            if (r->spy_cmax > 0) ic = ic < r->spy_cmin ? r->spy_cmin : ic > r->spy_cmax ? r->spy_cmax : ic;
            r->spy_iq_center = ic;
            r->dirty_center = 1;
        }
        if (!r->cur_rate) return; /* (the waterfall window: as the dongle's, below) */
    }
    if (r->spy) {
        if (f >= lo && f <= hi) return;
    } else if (f >= lo && f <= hi && fabs(f - r->center_hz) > 5000) return;
    /* the dial is on the band page the tuner was centred on (rtl_center_band already keeps
     * the DC spot off the dial): leave it - moving here fought the page centring and the
     * tuner jumped back and forth on every press (2.048 MS/s FM: 213 jumps in 205 presses) */
    if (!r->spy && r->page_hi > r->page_lo && f >= r->page_lo && f <= r->page_hi &&
        f > r->center_hz - sr / 2 && f < r->center_hz + sr / 2 && fabs(f - r->center_hz) > 5000) return;
    /* dongle: the channel a quarter of the span below the centre, off its DC spike; SpyServer:
     * centred on the dial, as KiwiSDR / OpenWebRX show it */
    double c = r->spy ? f : f + sr / 4;
    if (c < sr / 2) c = sr / 2; /* LW / MW: keep the window above 0 Hz */
    if (!r->spy && c + sr / 2 > RTL_MAX_HZ + sr / 4) c = RTL_MAX_HZ + sr / 4 - sr / 2;
    if (r->spy && r->spy_fft_max > 0) { /* SpyServer: only where the server lets this client go */
        if (c < r->spy_fft_min) c = r->spy_fft_min;
        if (c > r->spy_fft_max) c = r->spy_fft_max;
    }
    if (getenv("SDR_VIEW_DEBUG"))
        fprintf(stderr, "[rtl-centre] place_center: dial %.3f kHz -> tuner centre %.3f kHz (was %.3f)\n", f / 1e3,
                round(c / 1000), r->center_hz / 1e3);
    r->center_hz = round(c / 1000) * 1000;
    r->dirty_center = 1;
    r->gen++;
}

static void push_tune(rtl *r) /* lock held */
{
    if (r->dsp) rdsp_tune(r->dsp, r->freq_hz - (r->spy ? r->spy_iq_center : r->smp_center), r->mode, r->lo, r->hi);
}

/* the tuner is about to move to c: samples from the transfers already queued still
 * belong to the old centre (lock held) */
static void fence_set(rtl *r, double c)
{
    r->fence_center = c;
    r->fence_n = __atomic_load_n(&r->rx_n, __ATOMIC_RELAXED) + (unsigned)r->buf_num + 1;
    r->fence_on = 1;
}

/* stream (re)started with the tuner already at center_hz: nothing old in flight (lock held) */
static void fence_clear(rtl *r)
{
    r->fence_on = 0;
    r->smp_center = r->center_hz;
    push_tune(r);
}

void rtl_tune(rtl *r, double freq_khz, const char *mode, int lo, int hi)
{
    pthread_mutex_lock(&r->lock);
    double f = freq_khz * 1000.0;
    if (f < (r->spy ? 1000 : RTL_MIN_HZ)) f = r->spy ? 1000 : RTL_MIN_HZ;
    if (f > (r->spy ? 6e9 : RTL_MAX_HZ)) f = r->spy ? 6e9 : RTL_MAX_HZ;
    r->freq_hz = f;
    r->mode = mode_of(mode);
    r->lo = lo;
    r->hi = hi;
    if (strncmp(r->src, "file:", 5)) place_center(r, f); /* a recording can't be retuned */
    push_tune(r);
    pthread_mutex_unlock(&r->lock);
}

float rtl_smeter_dbm(rtl *r)
{
    pthread_mutex_lock(&r->lock);
    float v = r->level_dbm;
    pthread_mutex_unlock(&r->lock);
    return v;
}

void rtl_get_signal(rtl *r, rtl_sig *s)
{
    pthread_mutex_lock(&r->lock);
    s->ok = r->sig_ok && r->state == KIWI_CONNECTED;
    s->level_dbm = r->level_dbm;
    s->peak_dbm = r->sig_peak;
    s->floor_dbm = r->sig_floor;
    s->clip_pct = r->sig_total ? (float)(100.0 * r->sig_clip / r->sig_total) : 0;
    s->rate = r->cur_rate;
    r->sig_clip = r->sig_total = 0;
    pthread_mutex_unlock(&r->lock);
}

void rtl_get_info(rtl *r, owrx_info *out)
{
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&r->lock);
    out->gen = r->gen;
    if (r->state == KIWI_CONNECTED) {
        out->center_hz = r->center_hz;
        out->samp_rate = r->cur_rate;
    }
    out->start_hz = r->freq_hz;
    snprintf(out->start_mod, sizeof out->start_mod, "wfm");
    snprintf(out->receiver_name, sizeof out->receiver_name, "RTL-SDR");
    out->has_sam = 1;
    out->has_wfm = 1;
    pthread_mutex_unlock(&r->lock);
}

/* Swept wide view: span = tuner rate * 2^-vz around vc, kept inside the tuner's range. */
static void wide_window(double sr, int vz, double vc, double *startp, double *spanp)
{
    if (vz < -RTL_WIDE_LEVELS) vz = -RTL_WIDE_LEVELS;
    double span = sr * (double)(1 << -vz), start = vc - span / 2;
    if (start + span > RTL_MAX_HZ + sr / 2) start = RTL_MAX_HZ + sr / 2 - span;
    if (start < 0) start = 0;
    *startp = start;
    *spanp = span;
}

/* same windowing as owrx.c view_window */
static void view_window(int fs, double sr, double center, int vz, double vc, int *w0p, int *wnp, double *startp,
                        double *spanp)
{
    while (vz > 0 && (fs >> vz) < 64) vz--;
    int wn = fs >> vz, w0 = 0;
    double span = sr / (double)(1 << vz), start = center - sr / 2;
    if (vz > 0) {
        double lo = center - sr / 2 + span / 2, hi = center + sr / 2 - span / 2;
        if (vc < lo) vc = lo;
        if (vc > hi) vc = hi;
        w0 = (int)lround((vc - span / 2 - (center - sr / 2)) / sr * fs);
        if (w0 < 0) w0 = 0;
        if (w0 > fs - wn) w0 = fs - wn;
        start = center - sr / 2 + (double)w0 * sr / fs;
        span = (double)wn * sr / fs;
    }
    *w0p = w0;
    *wnp = wn;
    *startp = start;
    *spanp = span;
}

void rtl_set_view(rtl *r, int zoom, double center_hz)
{
    pthread_mutex_lock(&r->lock);
    r->vzoom = zoom < -RTL_WIDE_LEVELS ? -RTL_WIDE_LEVELS : zoom;
    r->vcenter = center_hz;
    pthread_mutex_unlock(&r->lock);
}

int rtl_view_predict(rtl *r, int zoom, double center_hz, double *start_khz, double *span_khz)
{
    pthread_mutex_lock(&r->lock);
    double center = r->center_hz, sr = r->cur_rate;
    int on = r->state == KIWI_CONNECTED;
    pthread_mutex_unlock(&r->lock);
    if (!on || sr <= 0) return 0;
    int w0, wn;
    double start, span;
    if (zoom < 0) wide_window(sr, zoom, center_hz, &start, &span);
    else view_window(WF_FFT, sr, center, zoom, center_hz, &w0, &wn, &start, &span);
    *start_khz = start / 1000.0;
    *span_khz = span / 1000.0;
    return 1;
}

/* The swept wide view (negative zoom) works but has no sound; the user prefers band pages
 * (main.c) with sound, so it is switched off: zoom stops at the whole tuner window. */
int rtl_min_zoom(rtl *r) { return 0; }

void rtl_center_band(rtl *r, double lo_hz, double hi_hz, double dial_hz)
{
    pthread_mutex_lock(&r->lock);
    double sr = r->cur_rate ? r->cur_rate : r->rate;
    r->page_lo = r->page_hi = 0;
    if (hi_hz > lo_hz && hi_hz - lo_hz <= sr * 0.88 && strncmp(r->src, "file:", 5)) {
        /* the middle of the band, nudged 2.5 kHz off any channel so no carrier sits on DC;
         * if the dial itself is that close to the middle, the centre steps 7.5 kHz aside
         * (was: place_center then threw the tuner a quarter span away, and the next
         * press pulled it back - the waterfall jumped to and fro) */
        double c = round((lo_hz + hi_hz) / 2 / 1000) * 1000 + 2500;
        double c0 = c;
        if (fabs(dial_hz - c) < 7500) c = dial_hz + (c >= dial_hz ? 7500 : -7500);
        /* already centred on this page (maybe nudged) and the dial is clear of DC: stay put */
        if (fabs(r->center_hz - c0) <= 10000 && fabs(dial_hz - r->center_hz) >= 5000) c = r->center_hz;
        r->page_lo = lo_hz;
        r->page_hi = hi_hz;
        if (c < sr / 2) c = sr / 2;
        if (r->spy && r->spy_cmax > 0) c = c < r->spy_cmin ? r->spy_cmin : c > r->spy_cmax ? r->spy_cmax : c;
        if (c != r->center_hz) {
            if (getenv("SDR_VIEW_DEBUG"))
                fprintf(stderr, "[rtl-centre] page %.3f-%.3f MHz -> tuner centre %.3f kHz (was %.3f)\n", lo_hz / 1e6,
                        hi_hz / 1e6, c / 1e3, r->center_hz / 1e3);
            r->center_hz = c;
            r->dirty_center = 1;
            r->gen++;
            push_tune(r);
        }
    }
    pthread_mutex_unlock(&r->lock);
}

int rtl_max_zoom(rtl *r)
{
    int z = 0;
    while (z < 8 && (WF_FFT >> (z + 1)) >= 128) z++;
    return z;
}

void rtl_set_gain(rtl *r, int g)
{
    pthread_mutex_lock(&r->lock);
    if (g != r->gain) { r->gain = g; r->dirty_gain = 1; }
    pthread_mutex_unlock(&r->lock);
}

/* above 2.4 MS/s the RTL2832U may drop samples (USB / chip limit): experimental */
const int rtl_rates[RTL_NRATES] = { 250000, 1024000, 1536000, 1792000, 1920000, 2048000, 2160000, 2400000,
                                    2560000, 2880000, 3200000 };

/* bytes per USB transfer: ~16 ms of samples, a multiple of 16 KB (librtlsdr wants 512s) */
static uint32_t listen_buf_len(int rate)
{
    uint32_t b = (uint32_t)((double)rate * 2 * 0.016 / 16384 + 0.5) * 16384;
    return b < 16384 ? 16384 : b;
}

void rtl_set_rate(rtl *r, int sps)
{
    int ok = 0;
    for (int i = 0; i < RTL_NRATES; i++) ok |= sps == rtl_rates[i];
    if (!ok) sps = 2048000;
    pthread_mutex_lock(&r->lock);
    if (sps != r->rate) { r->rate = sps; r->restart = 1; }
    pthread_mutex_unlock(&r->lock);
}

void rtl_set_stereo(rtl *r, int on) { r->stereo = on; }
int rtl_stereo_pilot(rtl *r) { return r->state == KIWI_CONNECTED && r->pilot; }

void rtl_set_ppm(rtl *r, int ppm)
{
    pthread_mutex_lock(&r->lock);
    if (ppm != r->ppm) { r->ppm = ppm; r->dirty_ppm = 1; }
    pthread_mutex_unlock(&r->lock);
}

void rtl_set_bias_tee(rtl *r, int on)
{
    pthread_mutex_lock(&r->lock);
    if (on != r->bias) { r->bias = on; r->dirty_bias = 1; }
    pthread_mutex_unlock(&r->lock);
}

int rtl_get_gains(rtl *r, int *g, int max)
{
    pthread_mutex_lock(&r->lock);
    int n = r->ngains < max ? r->ngains : max;
    memcpy(g, r->gains, sizeof(int) * n);
    pthread_mutex_unlock(&r->lock);
    return n;
}

int rtl_gain_now(rtl *r)
{
    pthread_mutex_lock(&r->lock);
    int g = r->applied_gain; /* what the tuner really has (AUTO resolved per band) */
    pthread_mutex_unlock(&r->lock);
    return g == -9999 ? -2 : g; /* -2 = not applied yet */
}

/* ---------------- streaming ---------------- */

/* dBFS -> rough dBm at the antenna: noise in 10 kHz with ~6 dB noise figure is about
 * -128 dBm; at 40 dB gain that read about -41 dBFS in the airband test recording. */
static float dbfs_to_dbm(rtl *r, float dbfs)
{
    int g = r->applied_gain < 0 ? 300 : r->applied_gain;
    return dbfs - g / 10.0f - 47.0f;
}

static int cmp_float(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}
static float median_of(float *v, int n)
{
    qsort(v, (size_t)n, sizeof *v, cmp_float);
    return n ? v[n / 2] : 0;
}

/* The server's FFT is in its own dB; the app shows dBm as for the dongle. The same stretch
 * of band is in both the server's FFT and this app's own FFT of the I/Q stream: the
 * difference of their medians (the noise floor) is the offset, averaged. */
static void spy_calibrate(rtl *r)
{
    if (r->spy_srv_n < 16 || r->spy_srv_span <= 0 || r->spy_iq_rate <= 0) return;
    static float a[WF_FFT], b[4096];
    int na = 0, nb = 0;
    for (int k = WF_FFT / 5; k < WF_FFT * 4 / 5; k++) a[na++] = dbfs_to_dbm(r, r->line[k]); /* middle 60% */
    double ir = r->spy_iq_rate, lo = r->spy_iq_center - ir * 0.3, hi = r->spy_iq_center + ir * 0.3;
    double s0 = r->spy_srv_c - r->spy_srv_span / 2, bw = r->spy_srv_span / r->spy_srv_n;
    for (int k = 0; k < r->spy_srv_n; k++) {
        double f = s0 + (k + 0.5) * bw;
        if (f >= lo && f <= hi) b[nb++] = r->spy_srv[k];
    }
    if (na < 16 || nb < 3) return;
    float d = median_of(a, na) - median_of(b, nb);
    r->spy_cal = r->spy_cal_n ? r->spy_cal + (d - r->spy_cal) * 0.05f : d;
    if (r->spy_cal_n < 1000000) r->spy_cal_n++;
}

static void on_samples(rtl *r, const uint8_t *buf, int pairs)
{
    if (r->fence_on && !r->spy) { /* the tuner moved: are these samples still from the old place? */
        pthread_mutex_lock(&r->lock);
        int drop = 0;
        if (r->fence_on) {
            if ((int)(__atomic_load_n(&r->rx_n, __ATOMIC_RELAXED) - r->fence_n) >= 0) {
                r->fence_on = 0;
                r->smp_center = r->fence_center;
                r->wf_skip = 1; /* the FFT line being built mixes both places */
                push_tune(r);
            } else if (fabs(r->freq_hz - r->smp_center) > r->cur_rate * 0.45) {
                drop = 1; /* the new dial isn't in the old window: nothing useful to play */
            }
        }
        pthread_mutex_unlock(&r->lock);
        if (drop) return;
    }
    /* room for stereo frames at the lowest input rate (0.25 MHz gives 4x the audio per
     * pair of 1 MHz: the old pairs * 32 / 1000 cut the sound short there) */
    int need = (int)((long long)pairs * RDSP_AUDIO_RATE * 2 / rdsp_in_rate(r->dsp)) + 4096;
    if (need > r->aud_cap) {
        int16_t *na_ = realloc(r->aud, sizeof(int16_t) * (size_t)need);
        if (!na_) return;
        r->aud = na_;
        r->aud_cap = need;
    }
    rdsp_set_stereo(r->dsp, r->stereo);
    int na = rdsp_process(r->dsp, buf, pairs, r->aud, r->aud_cap);
    r->pilot = rdsp_pilot(r->dsp);
    if (na > 0 && rdsp_out_lr(r->dsp) && r->cb.on_audio_lr)
        r->cb.on_audio_lr(r->cb.user, r->aud, na / 2, RDSP_AUDIO_RATE);
    else if (na > 0 && r->cb.on_audio) r->cb.on_audio(r->cb.user, r->aud, na, RDSP_AUDIO_RATE);

    /* ADC overload: samples at the ends of the 8-bit range */
    long long clip = 0;
    if (!r->spy)
        for (int k = 0; k < pairs * 2; k++) clip += buf[k] == 0 || buf[k] == 255;

    pthread_mutex_lock(&r->lock);
    r->level_dbm = dbfs_to_dbm(r, rdsp_level_db(r->dsp));
    if (r->spy && r->spy_cal_n) r->level_dbm += r->spy_anchor - r->spy_cal; /* (on the waterfall's scale) */
    r->sig_clip += clip;
    r->sig_total += pairs * 2;
    double center = r->spy ? r->center_hz : r->smp_center, sr = r->cur_rate, vc = r->vcenter;
    double fq = r->freq_hz, plo = r->lo, phi = r->hi;
    int vz = r->vzoom, gen = r->gen;
    int skip = r->wf_skip;
    pthread_mutex_unlock(&r->lock);

    static int last_gen = -1;
    if (r->spy) { /* SpyServer: the waterfall is the server's; this line only calibrates its levels */
        if (rdsp_wf_get(r->dsp, r->line, WF_FFT)) spy_calibrate(r);
        return;
    }
    if (rdsp_wf_get(r->dsp, r->line, WF_FFT) && r->cb.on_wf && vz >= 0) {
        if (skip) { r->wf_skip = 0; return; }
        if (getenv("SDR_RTL_ALIGN") && gen == last_gen) { /* dev aid (sim): FM stations sit on 88.1 + n*0.4 MHz */
            int bm = -1;
            for (int j = 0; j < WF_FFT; j++)
                if (abs(j - WF_FFT / 2) > 2 && (bm < 0 || r->line[j] > r->line[bm])) bm = j;
            double f = center - sr / 2 + (bm + 0.5) * sr / WF_FFT, d = fmod(f - 88.1e6, 400e3);
            if (d > 200e3) d -= 400e3;
            fprintf(stderr, "[align] %s line, peak %.1f kHz off the station grid\n", fabs(d) > 3 * sr / WF_FFT ? "BAD" : "ok",
                    d / 1e3);
        }
        if (gen == last_gen) { /* signal report: passband peak vs the window's noise floor */
            static float tmp[WF_FFT];
            int nt = 0;
            for (int k = WF_FFT / 10; k < WF_FFT * 9 / 10; k++) tmp[nt++] = r->line[k]; /* skip filter roll-off */
            float floor_db = median_of(tmp, nt);
            if (phi - plo < 10000) { double m = (plo + phi) / 2; plo = m - 5000; phi = m + 5000; }
            double bw = sr / WF_FFT, f0 = center - sr / 2;
            int k0 = (int)((fq + plo - f0) / bw), k1 = (int)((fq + phi - f0) / bw);
            if (k0 < 0) k0 = 0;
            if (k1 > WF_FFT - 1) k1 = WF_FFT - 1;
            float pk = -999;
            for (int k = k0; k <= k1; k++) if (r->line[k] > pk) pk = r->line[k];
            pthread_mutex_lock(&r->lock);
            if (k1 >= k0) {
                r->sig_peak = dbfs_to_dbm(r, pk);
                r->sig_floor = dbfs_to_dbm(r, floor_db);
                r->sig_ok = 1;
            }
            pthread_mutex_unlock(&r->lock);
        }
        if (gen != last_gen) { last_gen = gen; return; } /* first line after a retune may be stale */
        int w0, wn;
        double start, span;
        view_window(WF_FFT, sr, center, vz, vc, &w0, &wn, &start, &span);
        float out[OUT_BINS];
        int nb = wn < OUT_BINS ? wn : OUT_BINS;
        for (int x = 0; x < nb; x++) {
            int b0 = w0 + x * wn / nb, b1 = w0 + (x + 1) * wn / nb;
            float m = -200;
            for (int b = b0; b < b1; b++)
                if (r->line[b] > m) m = r->line[b];
            out[x] = dbfs_to_dbm(r, m);
        }
        r->cb.on_wf(r->cb.user, out, nb, start / 1000.0, span / 1000.0);
        ats_fine_feed(r->line + w0, wn, start / 1000.0, span / 1000.0, dbfs_to_dbm(r, 0)); /* ATS: every bin */
    }
}

/* sweep mode: drop the transfers that were in flight at the hop, then keep sw_need pairs */
static void sweep_cb(rtl *r, const uint8_t *buf, int pairs)
{
    pthread_mutex_lock(&r->lock);
    if (r->sw_skip > 0) r->sw_skip--;
    else if (r->sw_have < r->sw_need) {
        int k = r->sw_need - r->sw_have < pairs ? r->sw_need - r->sw_have : pairs;
        memcpy(r->sw_buf + 2 * (size_t)r->sw_have, buf, 2 * (size_t)k);
        r->sw_have += k;
        if (r->sw_have >= r->sw_need) pthread_cond_signal(&r->sw_cond);
    }
    pthread_mutex_unlock(&r->lock);
}

static void read_cb(unsigned char *buf, uint32_t len, void *ctx)
{
    rtl *r = ctx;
    __atomic_add_fetch(&r->rx_n, 1, __ATOMIC_RELAXED);
    if (r->stop || r->restart) return;
    if (r->wide_now) sweep_cb(r, buf, (int)(len / 2));
    else on_samples(r, buf, (int)(len / 2));
}

static void *reader_thread(void *arg)
{
    rtl *r = arg;
    L.read_async(r->dev, read_cb, r, r->buf_num, r->buf_len);
    return NULL;
}

/* center: also apply a pending tuner move (not while sweeping: the sweep owns the tuner) */
static void apply_ctl(rtl *r, int center)
{
    pthread_mutex_lock(&r->lock);
    int dc = center && r->dirty_center, dg = r->dirty_gain, dp = r->dirty_ppm, db = r->dirty_bias;
    double c = r->center_hz;
    int g = r->gain, ppm = r->ppm, bias = r->bias;
    /* by band: HF / MW / LW signals reach the dongle far weaker (short antenna, upconverter
     * path), so they get the tuner's top gain; VHF/UHF a moderate one (no overload) */
    if (g == RTL_GAIN_BY_BAND) g = c < 28.8e6 ? (r->ngains > 0 ? r->gains[r->ngains - 1] : 496) : 297;
    if (g != r->applied_gain) dg = 1;
    r->applied_gain = g;
    if (center) r->dirty_center = 0;
    if ((dc || dp) && center) fence_set(r, c);
    r->dirty_gain = r->dirty_ppm = r->dirty_bias = 0;
    pthread_mutex_unlock(&r->lock);
    if (dp) L.set_freq_correction(r->dev, ppm);
    if ((dc || dp) && center) L.set_center_freq(r->dev, (uint32_t)c);
    if (dg) {
        if (g < 0) L.set_tuner_gain_mode(r->dev, 0);
        else { L.set_tuner_gain_mode(r->dev, 1); L.set_tuner_gain(r->dev, g); }
    }
    if (db && L.set_bias_tee) L.set_bias_tee(r->dev, bias);
}

static void run_file(rtl *r, const char *spec)
{
    /* file:PATH:CENTRE:RATE */
    char path[400];
    snprintf(path, sizeof path, "%s", spec + 5);
    char *c2 = strrchr(path, ':');
    if (!c2) { set_state(r, KIWI_ERROR, "bad file source"); return; }
    *c2 = 0;
    int rate = atoi(c2 + 1);
    char *c1 = strrchr(path, ':');
    if (!c1) { set_state(r, KIWI_ERROR, "bad file source"); return; }
    *c1 = 0;
    double center = atof(c1 + 1);
    FILE *f = fopen(path, "rb");
    if (!f) { set_state(r, KIWI_ERROR, "recording not found"); return; }
    rdsp *d = rdsp_create(rate);
    if (!d) { fclose(f); set_state(r, KIWI_ERROR, "bad sample rate"); return; }
    rdsp_wf_config(d, WF_FFT, WF_LPS);
    pthread_mutex_lock(&r->lock);
    r->dsp = d;
    r->center_hz = r->smp_center = center;
    r->cur_rate = rate;
    r->gen++;
    if (fabs(r->freq_hz - center) > rate / 2) r->freq_hz = center - rate / 4.0;
    push_tune(r);
    pthread_mutex_unlock(&r->lock);
    set_state(r, KIWI_CONNECTED, "");
    int blk = rate / 64;
    uint8_t *buf = malloc(blk * 2);
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    while (!r->stop) {
        size_t got = fread(buf, 2, blk, f);
        if (got < (size_t)blk) { rewind(f); continue; }
        on_samples(r, buf, blk);
        t.tv_nsec += 1000000000L / 64;
        if (t.tv_nsec >= 1000000000L) { t.tv_nsec -= 1000000000L; t.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
    }
    free(buf);
    fclose(f);
}

/* One wide-view waterfall line: hop the tuner across the span, keep the middle 75 % of
 * each hop's spectrum (the edges roll off), stitch them together. */
static void sweep_line(rtl *r)
{
    pthread_mutex_lock(&r->lock);
    double sr = r->cur_rate, vc = r->vcenter;
    int vz = r->vzoom;
    pthread_mutex_unlock(&r->lock);
    if (vz >= 0 || sr <= 0) return;
    double start, span;
    wide_window(sr, vz, vc, &start, &span);
    double u = sr * 0.75;
    int nh = (int)ceil(span / u), need = WF_FFT * 4;
    if (!r->sw_buf) r->sw_buf = malloc(2 * (size_t)need);
    float out[OUT_BINS];
    for (int x = 0; x < OUT_BINS; x++) out[x] = -200;
    for (int k = 0; k < nh; k++) {
        if (r->stop || r->restart) return;
        pthread_mutex_lock(&r->lock);
        int still = r->vzoom == vz && r->vcenter == vc;
        pthread_mutex_unlock(&r->lock);
        if (!still) return; /* view changed: start a fresh line */
        apply_ctl(r, 0);
        double c = start + u * (k + 0.5);
        if (c < sr / 2) c = sr / 2;
        L.set_center_freq(r->dev, (uint32_t)c);
        pthread_mutex_lock(&r->lock);
        r->sw_skip = r->buf_num + 2;
        r->sw_have = 0;
        r->sw_need = need;
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        t.tv_nsec += 400000000L;
        if (t.tv_nsec >= 1000000000L) { t.tv_nsec -= 1000000000L; t.tv_sec++; }
        while (r->sw_have < r->sw_need && !r->stop)
            if (pthread_cond_timedwait(&r->sw_cond, &r->lock, &t)) break;
        int ok = r->sw_have >= r->sw_need;
        r->sw_need = 0;
        pthread_mutex_unlock(&r->lock);
        if (!ok) return;
        rdsp_spectrum(r->sw_buf, need, WF_FFT, r->line);
        for (int j = 0; j < WF_FFT; j++) {
            if (abs(j - WF_FFT / 2) <= 1) continue; /* DC */
            double f = c - sr / 2 + (j + 0.5) * sr / WF_FFT;
            if (fabs(f - c) > u / 2) continue;
            int x = (int)((f - start) / span * OUT_BINS);
            if (x < 0 || x >= OUT_BINS) continue;
            if (r->line[j] > out[x]) out[x] = r->line[j];
        }
    }
    for (int x = 0; x < OUT_BINS; x++) { /* fill any bin no hop reached (DC holes) from its neighbours */
        if (out[x] > -199) continue;
        float a = x > 0 ? out[x - 1] : -200, b = x + 1 < OUT_BINS ? out[x + 1] : -200;
        out[x] = a > b ? a : b;
    }
    for (int x = 0; x < OUT_BINS; x++) out[x] = out[x] > -199 ? dbfs_to_dbm(r, out[x]) : -150;
    if (r->cb.on_wf) r->cb.on_wf(r->cb.user, out, OUT_BINS, start / 1000.0, span / 1000.0);
}

static long long mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* before a (re)started stream: empty the dongle's buffer; the samples that follow are
 * all from where the tuner is now */
static void stream_reset(rtl *r)
{
    L.reset_buffer(r->dev);
    pthread_mutex_lock(&r->lock);
    fence_clear(r);
    pthread_mutex_unlock(&r->lock);
}

#define RTL_NODATA_MS 3000 /* no USB transfer for this long: restart the stream (twice), then give up */

/* rtl_tcp: the driver program stopped sending or quit (the dongle dropped off USB for a
 * moment: "cb transfer status: 5" in the log). Start it again with the same settings and
 * carry on. 0 = it could not be started (the dongle is really gone). */
static int dongle_reopen(rtl *r, int rate)
{
    L.close(r->dev);
    r->dev = NULL;
    for (int i = 0; i < 40 && !r->stop && !rtl_usb_present(); i++) usleep(100000); /* (it re-appears on USB) */
    if (r->stop || L.open(&r->dev, 0) < 0 || !r->dev) {
        r->dev = NULL;
        return 0;
    }
    L.set_sample_rate(r->dev, rate);
    pthread_mutex_lock(&r->lock);
    r->dirty_gain = r->dirty_ppm = r->dirty_center = 1;
    r->applied_gain = -9999;
    r->dirty_bias = r->bias;
    r->gen++;
    push_tune(r);
    pthread_mutex_unlock(&r->lock);
    apply_ctl(r, !r->wide_now);
    stream_reset(r);
    return 1;
}

static void run_dongle(rtl *r)
{
    char err[120];
    if (!strcmp(r->src, "sim")) sim_install();
    else if (!lib_load(err, sizeof err)) { set_state(r, KIWI_ERROR, err); return; }
    if (L.get_device_count() < 1) { set_state(r, KIWI_ERROR, "No RTL-SDR dongle found - plug it in"); return; }
    if (L.open(&r->dev, 0) < 0 || !r->dev) {
        r->dev = NULL;
        set_state(r, KIWI_ERROR, "RTL-SDR busy or no permission");
        return;
    }
    pthread_mutex_lock(&r->lock);
    int rate = r->rate;
    pthread_mutex_unlock(&r->lock);
    L.set_sample_rate(r->dev, rate);
    int gl[64], ng = L.get_tuner_gains(r->dev, NULL);
    if (ng > 64) ng = 64;
    if (ng > 0) L.get_tuner_gains(r->dev, gl);
    rdsp *d = rdsp_create(rate);
    if (!d) { L.close(r->dev); r->dev = NULL; set_state(r, KIWI_ERROR, "bad sample rate"); return; }
    rdsp_wf_config(d, WF_FFT, WF_LPS);
    pthread_mutex_lock(&r->lock);
    r->dsp = d;
    r->ngains = ng > 0 ? ng : 0;
    memcpy(r->gains, gl, sizeof(int) * r->ngains);
    r->cur_rate = rate;
    r->restart = 0;
    r->dirty_gain = r->dirty_ppm = r->dirty_center = 1;
    r->applied_gain = -9999;
    r->dirty_bias = r->bias; /* only touch the bias tee if it's wanted on */
    place_center(r, r->freq_hz);
    r->dirty_center = 1;
    r->gen++;
    push_tune(r);
    pthread_mutex_unlock(&r->lock);
    apply_ctl(r, 1);
    stream_reset(r);
    char m[96];
    snprintf(m, sizeof m, "%s", L.get_device_name(0));
    fprintf(stderr, "[rtl] opened %s at %d S/s\n", m, rate);
    set_state(r, KIWI_CONNECTED, "");
    r->wide_now = 0;
    r->buf_num = 12;
    r->buf_len = listen_buf_len(rate); /* ~16 ms a transfer */
    pthread_t rd;
    int rd_on = pthread_create(&rd, NULL, reader_thread, r) == 0;
    /* no-data watchdog: the dongle can open fine and then send nothing (RG35XX Plus,
     * 2026-12-12: no waterfall, no sound, nothing in the log). Say so in the log,
     * restart the stream, and if it stays silent tell the user instead of a dead screen. */
    unsigned wd_n = __atomic_load_n(&r->rx_n, __ATOMIC_RELAXED);
    long long t_open = mono_ms(), wd_t = t_open;
    int wd_kicks = 0, wd_seen = 0, nodata = 0, reopens = 0;
    int is_tcp = L.open == tcp_open;
    while (!r->stop && rd_on) {
        unsigned n_now = __atomic_load_n(&r->rx_n, __ATOMIC_RELAXED);
        long long tn = mono_ms();
        if (n_now != wd_n) {
            if (!wd_seen) fprintf(stderr, "[rtl] samples arriving (%lld ms after opening)\n", tn - t_open);
            wd_seen = 1;
            if (wd_kicks || reopens) fprintf(stderr, "[rtl] samples arriving again after the restart\n");
            wd_kicks = 0;
            if (tn - wd_t < 1000) reopens = 0; /* flowing again */
            wd_n = n_now;
            wd_t = tn;
        } else if (tn - wd_t > RTL_NODATA_MS && !r->restart) {
            if (wd_kicks >= 2) {
                fprintf(stderr, "[rtl] still no samples after 2 restarts - giving up (USB power / cable / port?)\n");
                nodata = 1;
                break;
            }
            wd_kicks++;
            fprintf(stderr, "[rtl] no samples from the dongle for %d s at %d S/s (%s) - restarting the stream (try %d)\n",
                    RTL_NODATA_MS / 1000, rate, r->wide_now ? "sweeping" : "listening", wd_kicks);
            L.cancel_async(r->dev);
            pthread_join(rd, NULL);
            if (is_tcp && !dongle_reopen(r, rate)) { rd_on = 0; break; } /* fresh driver program */
            else if (!is_tcp) stream_reset(r);
            rd_on = pthread_create(&rd, NULL, reader_thread, r) == 0;
            wd_t = mono_ms();
            if (!rd_on) break;
            continue;
        }
        if (r->restart) {
            wd_t = mono_ms() + 1000; /* (the rate change itself takes a moment) */
            /* new sample rate: changed on the open dongle (stop the stream, set, restart).
             * It used to close and reopen the USB device, and a reopen during quick rate
             * changes hung the whole RG35XX Plus (2026-12-07 log: no "opened" after it). */
            L.cancel_async(r->dev);
            pthread_join(rd, NULL);
            rd_on = 0;
            pthread_mutex_lock(&r->lock);
            int nr = r->rate;
            r->restart = 0;
            pthread_mutex_unlock(&r->lock);
            usleep(50000); /* let the USB transfers settle */
            rdsp *nd = nr != rate ? rdsp_create(nr) : NULL;
            if (nd) {
                rdsp_wf_config(nd, WF_FFT, WF_LPS);
                L.set_sample_rate(r->dev, nr);
                rate = nr;
                pthread_mutex_lock(&r->lock);
                rdsp *old = r->dsp;
                r->dsp = nd;
                r->cur_rate = rate;
                r->buf_len = r->wide_now ? 16384 : listen_buf_len(rate);
                r->dirty_gain = r->dirty_ppm = 1;
                r->applied_gain = -9999;
                place_center(r, r->freq_hz);
                r->dirty_center = 1;
                r->gen++;
                push_tune(r);
                pthread_mutex_unlock(&r->lock);
                rdsp_destroy(old);
                apply_ctl(r, !r->wide_now);
                fprintf(stderr, "[rtl] sample rate now %d S/s (dongle kept open)\n", rate);
            }
            stream_reset(r);
            rd_on = pthread_create(&rd, NULL, reader_thread, r) == 0;
            if (!rd_on) break;
            continue;
        }
        pthread_mutex_lock(&r->lock);
        int want_wide = r->vzoom < 0;
        pthread_mutex_unlock(&r->lock);
        if (want_wide != r->wide_now) {
            /* sweeping wants short transfers (fast hops); listening wants long ones (no drops) */
            L.cancel_async(r->dev);
            pthread_join(rd, NULL);
            pthread_mutex_lock(&r->lock);
            r->wide_now = want_wide;
            r->buf_num = want_wide ? 4 : 12;
            r->buf_len = want_wide ? 16384 : listen_buf_len(rate);
            if (!want_wide) r->dirty_center = 1; /* back to the listening window */
            else r->level_dbm = -150;
            r->gen++;
            pthread_mutex_unlock(&r->lock);
            apply_ctl(r, !want_wide);
            stream_reset(r);
            fprintf(stderr, "[rtl] %s\n", want_wide ? "wide view: sweeping (no sound)" : "listening");
            rd_on = pthread_create(&rd, NULL, reader_thread, r) == 0;
            wd_t = mono_ms();
            if (!rd_on) break;
        }
        if (r->wide_now) sweep_line(r);
        else {
            apply_ctl(r, 1);
            usleep(10000);
        }
        /* the reader ending on its own = the dongle went away. With rtl_tcp it is often only a
         * moment (USB drop): start the driver again, up to 3 times before saying "unplugged". */
        if (pthread_tryjoin_np(rd, NULL) == 0) {
            rd_on = 0;
            if (is_tcp && !r->stop && reopens < 3) {
                reopens++;
                fprintf(stderr, "[rtl] the driver stopped (dongle dropped off USB?) - starting it again (try %d)\n", reopens);
                if (dongle_reopen(r, rate)) {
                    rd_on = pthread_create(&rd, NULL, reader_thread, r) == 0;
                    wd_n = __atomic_load_n(&r->rx_n, __ATOMIC_RELAXED);
                    wd_t = mono_ms();
                    if (rd_on) continue;
                }
            }
            break;
        }
    }
    if (rd_on) {
        L.cancel_async(r->dev);
        pthread_join(rd, NULL);
    }
    int lost = !r->stop && !r->restart;
    if (r->bias && L.set_bias_tee) L.set_bias_tee(r->dev, 0);
    L.close(r->dev);
    r->dev = NULL;
    if (nodata) set_state(r, KIWI_ERROR, "No data - replug the dongle" /* (fits the status line) */);
    else if (lost) set_state(r, KIWI_ERROR, "RTL-SDR dongle unplugged");
}

/* ---------------- SpyServer (Airspy) network source: "spy:HOST:PORT" ----------------
 * Protocol 2.0 as SDR++ speaks it (spyserver_protocol.h): every field a little-endian
 * uint32. Client: HELLO (version + name), then SET_SETTING (setting, value) commands.
 * Server: DEVICE_INFO, CLIENT_SYNC, then I/Q messages (20-byte header + body). The
 * server sends raw I/Q, demodulated here exactly like the dongle's. */
#define SPY_VERSION ((2u << 24) | (0u << 16) | 1700u)
enum { SPY_CMD_HELLO = 0, SPY_CMD_SET = 2 };
enum { SPY_SET_STREAMING_MODE = 0, SPY_SET_STREAMING_ENABLED = 1, SPY_SET_IQ_FORMAT = 100,
       SPY_SET_IQ_FREQUENCY = 101, SPY_SET_IQ_DECIMATION = 102, SPY_SET_IQ_DIGITAL_GAIN = 103,
       SPY_SET_FFT_FORMAT = 200, SPY_SET_FFT_FREQUENCY = 201, SPY_SET_FFT_DECIMATION = 202,
       SPY_SET_FFT_DB_OFFSET = 203, SPY_SET_FFT_DB_RANGE = 204, SPY_SET_FFT_DISPLAY_PIXELS = 205 };
enum { SPY_MSG_DEVICE_INFO = 0, SPY_MSG_CLIENT_SYNC = 1, SPY_MSG_UINT8_IQ = 100, SPY_MSG_INT16_IQ = 101,
       SPY_MSG_UINT8_FFT = 301 };
#define SPY_MODE_FFT_IQ 5   /* streaming mode: the server's FFT (waterfall) + I/Q (sound) */
#define SPY_FFT_RANGE 127.0f /* dB the FFT bytes span (offset 0: -127..0 dB; measured 2026-12-07) */
enum { SPY_FMT_UINT8 = 1, SPY_FMT_INT16 = 2 };
#define SPY_MAX_BODY (1 << 20)
#define SPY_WFM_WANT 150000 /* sound stream for WFM: the narrowest at least this wide */
#define SPY_NARROW_WANT 48000 /* ... for AM / SSB / NFM / CW */
#define SPY_WFM_RATE 130000 /* the narrowest stream WFM still works on */
#define SPY_LOW_RATE 32000  /* the demodulator's lowest input rate (dsp.c): AM / SSB / NFM */

static int spy_send(int fd, uint32_t cmd, const void *body, uint32_t len)
{
    uint8_t b[8 + 64];
    if (len > 64) return -1;
    uint32_t h[2] = { cmd, len };
    memcpy(b, h, 8);
    if (len) memcpy(b + 8, body, len);
    size_t n = 8 + len, o = 0;
    while (o < n) {
        ssize_t w = send(fd, b + o, n - o, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        o += (size_t)w;
    }
    return 0;
}

static int spy_set(int fd, uint32_t setting, uint32_t value)
{
    uint32_t v[2] = { setting, value };
    return spy_send(fd, SPY_CMD_SET, v, 8);
}

/* Reads exactly n bytes: 0 ok, -1 closed / error / nothing for idle_ms, -2 stopped. */
static int spy_read(rtl *r, int fd, void *buf, size_t n, int idle_ms)
{
    size_t o = 0;
    int idle = 0;
    while (o < n) {
        if (r->stop) return -2;
        struct pollfd p = { fd, POLLIN, 0 };
        int k = poll(&p, 1, 200);
        if (k < 0 && errno == EINTR) continue;
        if (k < 0) return -1;
        if (k == 0) {
            idle += 200;
            if (idle >= idle_ms) return -1;
            continue;
        }
        ssize_t g = recv(fd, (uint8_t *)buf + o, n - o, 0);
        if (g < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (g <= 0) return -1;
        o += (size_t)g;
        idle = 0;
    }
    return 0;
}

/* ClientSync: may this client move the device, where may the I/Q (sound) and FFT (waterfall)
 * centres go. Keeps both windows inside them. */
static void spy_sync(rtl *r, const uint32_t *s)
{
    pthread_mutex_lock(&r->lock);
    int was = r->spy_control;
    r->spy_control = s[0] != 0;
    uint32_t fake[9];
    if (getenv("SDR_SPY_NOCTL") && s[2]) { /* (dev aid: act as a second listener - the window a server
                                            * gives then: its band around the device's centre) */
        memcpy(fake, s, sizeof fake);
        double half = (r->cur_rate - r->spy_iq_rate) / 2.0;
        if (half < 0) half = 0;
        fake[5] = (uint32_t)(s[2] - half);
        fake[6] = (uint32_t)(s[2] + half);
        fake[7] = fake[8] = s[2];
        s = fake;
        r->spy_control = 0;
    }
    if (r->dsp && was != r->spy_control) { /* mid-session: another listener took or gave back the device */
        r->spy_control_changes++;
        fprintf(stderr, "[spy] control %s: %s\n", r->spy_control ? "GAINED" : "LOST",
                r->spy_control ? "this client can tune the whole device now" : "another listener moves the device; tuning only inside its window");
    }
    double ir = r->spy_iq_rate, fr = r->cur_rate;
    if (s[6] > 0 && s[6] >= s[5]) { r->spy_cmin = s[5]; r->spy_cmax = s[6]; }
    else if (r->spy_fmax > 0) { r->spy_cmin = r->spy_fmin + ir / 2; r->spy_cmax = r->spy_fmax - ir / 2; }
    if (s[8] > 0 && s[8] >= s[7]) { r->spy_fft_min = s[7]; r->spy_fft_max = s[8]; }
    else if (r->spy_fmax > 0) { r->spy_fft_min = r->spy_fmin + fr / 2; r->spy_fft_max = r->spy_fmax - fr / 2; }
    if (r->spy_fft_max > 0 && (r->center_hz < r->spy_fft_min || r->center_hz > r->spy_fft_max)) {
        r->center_hz = r->center_hz < r->spy_fft_min ? r->spy_fft_min : r->spy_fft_max;
        r->gen++;
    }
    if (r->spy_cmax > 0 && (r->spy_iq_center < r->spy_cmin || r->spy_iq_center > r->spy_cmax))
        r->spy_iq_center = r->spy_iq_center < r->spy_cmin ? r->spy_cmin : r->spy_cmax;
    if (r->dsp) {
        place_center(r, r->freq_hz);
        push_tune(r);
    }
    pthread_mutex_unlock(&r->lock);
}

/* A SpyServer message can hold many demodulator blocks of samples: fed in pieces of half a
 * dongle transfer, so the level / calibration lines keep their pace. */
static void spy_feed(rtl *r, const uint8_t *buf, int pairs, int rate)
{
    int piece = rate / WF_LPS / 2;
    if (piece < 1024) piece = 1024;
    for (int o = 0; o < pairs; o += piece) on_samples(r, buf + 2 * o, pairs - o < piece ? pairs - o : piece);
}

/* The sound stream's decimation for a mode: the narrowest stream that is at least `want`
 * wide (WFM ~150 kHz, the rest ~48 kHz), within what the server allows. -1 = none fits. */
static int spy_pick_dec(uint32_t maxsr, uint32_t mindec, uint32_t stages, int wfm)
{
    int want = wfm ? SPY_WFM_WANT : SPY_NARROW_WANT, floor = wfm ? SPY_WFM_RATE : SPY_LOW_RATE;
    int dec = -1;
    for (uint32_t k = mindec; k <= stages && k < 31; k++)
        if ((int)(maxsr >> k) >= want) dec = (int)k;
    if (dec < 0 && (int)(maxsr >> mindec) >= floor) dec = (int)mindec; /* the owner allows only a narrow stream */
    return dec;
}

/* Changes the sound stream's width on the open connection (decimation ndec): a new
 * demodulator at the new rate, swapped in as the dongle's in-place rate change does.
 * The waterfall (the server's FFT) is not affected. 0 ok, -1 connection lost. */
static int spy_change_dec(rtl *r, int fd, int ndec, uint32_t maxsr, int dgain, int *dec, int *rate, const char *why)
{
    int nr = (int)(maxsr >> ndec);
    rdsp *nd = rdsp_create(nr);
    if (!nd) return 0;
    rdsp_wf_config(nd, WF_FFT, WF_LPS);
    if (spy_set(fd, SPY_SET_IQ_DECIMATION, (uint32_t)ndec) ||
        spy_set(fd, SPY_SET_IQ_DIGITAL_GAIN, (uint32_t)dgain)) { /* (the level control below keeps its gain) */
        rdsp_destroy(nd);
        return -1;
    }
    pthread_mutex_lock(&r->lock);
    rdsp *old = r->dsp;
    r->dsp = nd;
    r->spy_iq_rate = nr;
    r->spy_iq_center = -1e12; /* placed again for the new width */
    place_center(r, r->freq_hz);
    push_tune(r);
    pthread_mutex_unlock(&r->lock);
    rdsp_destroy(old);
    fprintf(stderr, "[spy] sound stream %d -> %d S/s (%s)\n", *rate, nr, why);
    *dec = ndec;
    *rate = nr;
    return 0;
}

static double mono_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* One server FFT line (bytes, dB = b * RANGE / 255 - RANGE - OFFSET with OFFSET 0) to the
 * waterfall: cropped to the view as the dongle's own lines are, in the app's dBm. */
static void spy_fft_line(rtl *r, const uint8_t *b, int n, double center, double span)
{
    if (n > 4096) n = 4096;
    for (int k = 0; k < n; k++) r->spy_srv[k] = b[k] * (SPY_FFT_RANGE / 255.0f) - SPY_FFT_RANGE;
    r->spy_srv_n = n;
    r->spy_srv_c = center;
    r->spy_srv_span = span;
    if (!r->cb.on_wf) return;
    pthread_mutex_lock(&r->lock);
    double vc = r->vcenter;
    int vz = r->vzoom < 0 ? 0 : r->vzoom;
    pthread_mutex_unlock(&r->lock);
    /* A SpyServer gives no calibrated level (KiwiSDR does): each server's numbers sit at their
     * own arbitrary place, so its noise floor (the line's median) is shown at SPY_FLOOR_DBM,
     * like a KiwiSDR / OpenWebRX floor. The S-meter is moved by the same amount. */
    {
        static float tmp[4096];
        memcpy(tmp, r->spy_srv, sizeof(float) * (size_t)n);
        float a = SPY_FLOOR_DBM - median_of(tmp, n);
        r->spy_anchor = r->spy_srv_lines++ ? r->spy_anchor + (a - r->spy_anchor) * 0.05f : a;
    }
    float cal = r->spy_anchor;
    int w0, wn;
    double start, sp;
    view_window(n, span, center, vz, vc, &w0, &wn, &start, &sp);
    float out[OUT_BINS];
    int nb = wn < OUT_BINS ? wn : OUT_BINS;
    for (int x = 0; x < nb; x++) {
        int b0 = w0 + x * wn / nb, b1 = w0 + (x + 1) * wn / nb;
        if (b1 <= b0) b1 = b0 + 1;
        float m = -200;
        for (int k = b0; k < b1 && k < n; k++)
            if (r->spy_srv[k] > m) m = r->spy_srv[k];
        out[x] = m + cal;
    }
    r->cb.on_wf(r->cb.user, out, nb, start / 1000.0, sp / 1000.0);
    if (w0 >= 0 && w0 + wn <= n) ats_fine_feed(r->spy_srv + w0, wn, start / 1000.0, sp / 1000.0, cal); /* ATS: every bin */
}

static void run_spy(rtl *r, const char *spec)
{
    char host[200], err[120] = "", m[160];
    int port = 5555;
    snprintf(host, sizeof host, "%s", spec + 4);
    char *hash = strchr(host, '#');
    int owner = hash && !strcmp(hash, "#owner"); /* first visit: start where the owner is tuned */
    if (hash) *hash = 0;
    char *c = strrchr(host, ':');
    if (c) { port = atoi(c + 1); *c = 0; }
    int fd = net_connect(host, port, err, sizeof err);
    if (fd < 0) { set_state(r, KIWI_ERROR, err[0] ? err : "connect failed"); return; }
    uint8_t *body = malloc(SPY_MAX_BODY), *conv = malloc(SPY_MAX_BODY / 2);
    rdsp *d = NULL;
    const char *fail = NULL;
    if (!body || !conv) { fail = "out of memory"; goto out; }

    static const char name[] = "RG35XX-SDR";
    uint8_t hello[4 + sizeof name];
    uint32_t ver = SPY_VERSION;
    memcpy(hello, &ver, 4);
    memcpy(hello + 4, name, sizeof name - 1);
    if (spy_send(fd, SPY_CMD_HELLO, hello, 4 + sizeof name - 1)) { fail = "SpyServer refused the connection"; goto out; }

    /* DEVICE_INFO, then CLIENT_SYNC (usually right after it; not waited for long) */
    uint32_t dev[12] = { 0 }, sync[9] = { 0 };
    int have_dev = 0, have_sync = 0;
    while (!have_sync) {
        if (have_dev) {
            struct pollfd p = { fd, POLLIN, 0 };
            if (poll(&p, 1, 3000) <= 0) break;
        }
        uint32_t h[5];
        int e = spy_read(r, fd, h, 20, 8000);
        if (e == -2) goto out;
        if (e) { fail = have_dev ? "SpyServer stopped answering" : "Not a SpyServer (no device info)"; goto out; }
        uint32_t type = h[1] & 0xFFFF, size = h[4];
        if (size > SPY_MAX_BODY) { fail = "SpyServer sent a bad message"; goto out; }
        if (size && spy_read(r, fd, body, size, 8000)) { fail = "SpyServer stopped answering"; goto out; }
        if (type == SPY_MSG_DEVICE_INFO) { memcpy(dev, body, size < 48 ? size : 48); have_dev = 1; }
        else if (type == SPY_MSG_CLIENT_SYNC) { memcpy(sync, body, size < 36 ? size : 36); have_sync = 1; }
    }
    if (!have_dev) { fail = "Not a SpyServer (no device info)"; goto out; }

    uint32_t maxsr = dev[2], stages = dev[4], mindec = dev[10];
    int wfm = r->mode == RD_WFM;
    int dec = spy_pick_dec(maxsr, mindec, stages, wfm);
    if (dec < 0 && wfm) dec = spy_pick_dec(maxsr, mindec, stages, 0); /* too narrow for WFM: other modes only */
    if (dec < 0) {
        snprintf(m, sizeof m, "SpyServer stream too narrow (%u kHz) for this app", (maxsr >> mindec) / 1000);
        fail = m;
        goto out;
    }
    int rate = (int)(maxsr >> dec);
    /* the waterfall: the server's FFT covers its usable bandwidth (MaximumBandwidth, e.g. 2.0 MHz
     * of an RTL-SDR's 2.4 MS/s), not the sample rate - measured 2026-12-07: taking the sample
     * rate put stations up to hundreds of kHz away from the needle */
    /* Always the whole band (FFT decimation 0): an owner's minimum decimation limits only the
     * sound (I/Q) stream - the Korean server limits sound to 187 kHz but sends a 4.8 MHz FFT
     * (measured 2026-12-07; taking its limit for the waterfall showed one FM station) */
    double fspan = (double)(dev[3] ? dev[3] : maxsr);
    if (rate > 3200000) { fail = "SpyServer stream too wide for this app"; goto out; }
    d = rdsp_create(rate);
    if (!d) { fail = "SpyServer sample rate not supported"; goto out; }
    rdsp_wf_config(d, WF_FFT, WF_LPS);
    int fmt = dev[11] == SPY_FMT_INT16 ? SPY_FMT_INT16 : SPY_FMT_UINT8; /* 8-bit unless the server insists */

    pthread_mutex_lock(&r->lock);
    r->spy_fmin = dev[7];
    r->spy_fmax = dev[8];
    r->spy_iq_rate = rate;
    r->cur_rate = (int)fspan;
    r->center_hz = have_sync && sync[4] ? sync[4] : have_sync ? sync[2] : 0;
    r->spy_iq_center = -1e12;
    r->spy_cal_n = 0;
    r->spy_srv_n = r->spy_srv_lines = 0;
    pthread_mutex_unlock(&r->lock);
    if (have_sync) spy_sync(r, sync);
    else spy_sync(r, (uint32_t[9]){ 1, 0, 0, 0, 0, 0, 0, 0, 0 });
    pthread_mutex_lock(&r->lock);
    /* a dial outside what this server can hear: start where its owner left it */
    if (owner || r->freq_hz < r->spy_cmin - rate / 2 || r->freq_hz > r->spy_cmax + rate / 2 || r->freq_hz < r->spy_fmin ||
        (r->spy_fmax > 0 && r->freq_hz > r->spy_fmax)) {
        double f0 = have_sync && sync[3] ? sync[3] : have_sync && sync[2] ? sync[2] : (r->spy_cmin + r->spy_cmax) / 2;
        fprintf(stderr, "[spy] %s: starting at %.0f (where the server is tuned)\n",
                owner ? "first visit" : "the dial is outside this server", f0);
        r->freq_hz = f0;
    }
    r->dsp = d;
    d = NULL;
    r->ngains = 0;
    r->applied_gain = 300; /* (S-meter scale only: the server's gain is unknown) */
    r->center_hz = -1e12;  /* both windows placed around the dial */
    place_center(r, r->freq_hz);
    r->dirty_center = 0;
    r->gen++;
    push_tune(r);
    double center = r->center_hz, iqc = r->spy_iq_center;
    int ctl = r->spy_control;
    pthread_mutex_unlock(&r->lock);

    /* waterfall: the server's FFT of its whole band, 2048 points, 0.5 dB steps;
     * sound: format, decimation, frequency, digital gain (as SDR++); then FFT + I/Q, start */
    float dg_extra = dev[0] == 1 && have_sync ? (float)dev[6] - (float)sync[1] : 0; /* Airspy One: its gain index */
    float dg = dec * 3.01f + dg_extra;
    /* Level control: the 8-bit sound stream needs the signal well above its last bit. The
     * starting gain (as SDR++) suits most servers, but an Airspy HF+ arrives ~60 dB lower and
     * rounds to zero (silence, blank waterfall - measured 2026-12-07). So once a second the
     * level is checked and the server's digital gain moved in 6 dB steps; the S-meter and
     * waterfall levels are corrected by the gain each message reports (applied_gain). */
    int dgain = (int)dg, dg0 = (int)dg;
    double agc_p = 0, agc_t = mono_now();
    long agc_n = 0, agc_clip = 0;
    if (spy_set(fd, SPY_SET_FFT_FORMAT, SPY_FMT_UINT8) || spy_set(fd, SPY_SET_FFT_DECIMATION, 0) ||
        spy_set(fd, SPY_SET_FFT_FREQUENCY, (uint32_t)center) || spy_set(fd, SPY_SET_FFT_DB_OFFSET, 0) ||
        spy_set(fd, SPY_SET_FFT_DB_RANGE, (uint32_t)SPY_FFT_RANGE) || spy_set(fd, SPY_SET_FFT_DISPLAY_PIXELS, 2048) ||
        spy_set(fd, SPY_SET_IQ_FORMAT, (uint32_t)fmt) || spy_set(fd, SPY_SET_IQ_DECIMATION, (uint32_t)dec) ||
        spy_set(fd, SPY_SET_IQ_FREQUENCY, (uint32_t)iqc) || spy_set(fd, SPY_SET_STREAMING_MODE, SPY_MODE_FFT_IQ) ||
        spy_set(fd, SPY_SET_IQ_DIGITAL_GAIN, (uint32_t)(int)dg) || spy_set(fd, SPY_SET_STREAMING_ENABLED, 1)) {
        fail = "SpyServer closed the connection";
        goto out;
    }
    fprintf(stderr, "[spy] %s:%d device %u, %u..%u Hz, waterfall %.0f Hz wide at %.0f, sound %d S/s (decimation %d, %s) at %.0f, %s\n",
            host, port, dev[0], dev[7], dev[8], fspan, center, rate, dec, fmt == SPY_FMT_UINT8 ? "8-bit" : "16-bit", iqc,
            ctl ? "can tune the device" : "tunes inside the owner's window");
    set_state(r, KIWI_CONNECTED, "");

    double sent_fft = center, sent_iq = iqc, fft_moved = 0, t0 = mono_now();
    long got_iq = 0, got_mark = 0, fft_lines = 0;
    int windows = 0, slow = 0; /* slow: halvings made because the server can't send faster */
    while (!r->stop) {
        /* the mode decides the sound stream's width: WFM wide, the rest narrow (less data) */
        int want_wfm = r->mode == RD_WFM;
        if (want_wfm != wfm) {
            wfm = want_wfm;
            int nd = spy_pick_dec(maxsr, mindec, stages, wfm);
            if (nd >= 0 && !wfm) /* (a slow server stays as narrow as it had to go) */
                while (slow > 0 && nd < (int)stages && (int)(maxsr >> (nd + 1)) >= SPY_LOW_RATE && nd < dec) nd++;
            if (nd >= 0 && nd != dec) {
                if (spy_change_dec(r, fd, nd, maxsr, dgain, &dec, &rate, wfm ? "WFM needs a wider stream" : "narrow mode")) {
                    fail = "SpyServer closed the connection";
                    break;
                }
                got_mark = got_iq;
                windows = 0;
                t0 = mono_now();
            }
        }
        { /* every 6 s: does the sound stream arrive in real time? If not (the server's internet
           * is too slow for it), halve its width: less data, steady sound */
            double tn = mono_now(), dt = tn - t0;
            if (dt >= 6) {
                double got = (got_iq - got_mark) / dt, pct = 100.0 * got / rate;
                fprintf(stderr, "[spy] receiving %.0f of %d samples/s (%.0f%%), waterfall %.1f lines/s\n", got, rate, pct,
                        fft_lines / dt);
                got_mark = got_iq;
                fft_lines = 0;
                t0 = tn;
                int floor = wfm ? SPY_WFM_RATE : SPY_LOW_RATE;
                /* (the first window holds the connection's start: not judged) */
                if (++windows >= 2 && pct < 80 && dec < (int)stages && (int)(maxsr >> (dec + 1)) >= floor) {
                    if (spy_change_dec(r, fd, dec + 1, maxsr, dgain, &dec, &rate, "the server can't send faster")) {
                        fail = "SpyServer closed the connection";
                        break;
                    }
                    slow++;
                    windows = 1; /* the next window judges the new width */
                }
            }
        }
        if (mono_now() - agc_t >= 1.0) { /* level control (see dgain) */
            agc_t = mono_now();
            if (agc_n > 500) {
                double pd = 10 * log10(agc_p / agc_n + 1e-9), clip = (double)agc_clip / agc_n;
                /* aim at ~24 dB (noise a few steps above zero, room for strong signals) in one
                 * jump of up to 30 dB; heavy clipping hides the true level: down 12 dB at least */
                int ng = dgain;
                if (clip > 0.002 || pd > 32 || pd < 16) {
                    int dlt = (int)lround((24 - pd) / 3) * 3;
                    if (agc_p <= 0) dlt = 30;
                    if (clip > 0.05 && dlt > -12) dlt = -12;
                    else if (clip > 0.002 && dlt > -3) dlt = -3;
                    if (dlt > 30) dlt = 30;
                    if (dlt < -30) dlt = -30;
                    ng += dlt;
                }
                if (ng < 0) ng = 0;
                if (ng > 120) ng = 120;
                if (ng != dgain) {
                    if (spy_set(fd, SPY_SET_IQ_DIGITAL_GAIN, (uint32_t)ng)) { fail = "SpyServer closed the connection"; break; }
                    if (getenv("SDR_SPY_DEBUG")) fprintf(stderr, "[spy] level %.1f dB clip %.4f: digital gain %d -> %d\n", pd, clip, dgain, ng);
                    dgain = ng;
                }
            }
            agc_p = 0;
            agc_n = agc_clip = 0;
        }
        pthread_mutex_lock(&r->lock);
        double cnow = r->center_hz, inow = r->spy_iq_center;
        r->dirty_center = 0;
        r->restart = 0; /* (no sample-rate setting on a SpyServer: the app picks the widths) */
        pthread_mutex_unlock(&r->lock);
        if (cnow != sent_fft) {
            if (spy_set(fd, SPY_SET_FFT_FREQUENCY, (uint32_t)cnow)) { fail = "SpyServer closed the connection"; break; }
            sent_fft = cnow;
            fft_moved = mono_now();
        }
        if (inow != sent_iq) {
            if (spy_set(fd, SPY_SET_IQ_FREQUENCY, (uint32_t)inow)) { fail = "SpyServer closed the connection"; break; }
            sent_iq = inow;
        }
        uint32_t h[5];
        int e = spy_read(r, fd, h, 20, 10000);
        if (e == -2) break;
        if (e) { fail = got_iq ? "SpyServer stopped sending (session time limit?)" : "SpyServer sent no audio data"; break; }
        uint32_t type = h[1] & 0xFFFF, size = h[4];
        if (size > SPY_MAX_BODY) { fail = "SpyServer sent a bad message"; break; }
        if (size && (e = spy_read(r, fd, body, size, 10000)) != 0) {
            if (e != -2) fail = "SpyServer stopped sending";
            break;
        }
        if (type == SPY_MSG_CLIENT_SYNC) {
            uint32_t s[9] = { 0 };
            memcpy(s, body, size < 36 ? size : 36);
            spy_sync(r, s);
        } else if (type == SPY_MSG_UINT8_FFT) {
            fft_lines++;
            /* lines still in flight from before a move of the window are dropped */
            if (mono_now() - fft_moved > 0.4 && size > 0) spy_fft_line(r, body, (int)size, sent_fft, fspan);
        } else if (type == SPY_MSG_UINT8_IQ) {
            got_iq += size / 2;
            r->applied_gain = 300 + ((int)(h[1] >> 16) - dg0) * 10; /* (the gain these samples carry) */
            for (uint32_t k = 0; k + 1 < size; k += 32) {
                int x = body[k] - 128, y = body[k + 1] - 128;
                agc_p += x * x + y * y;
                agc_n++;
                if (body[k] == 0 || body[k] == 255 || body[k + 1] == 0 || body[k + 1] == 255) agc_clip++;
            }
            spy_feed(r, body, (int)(size / 2), rate);
        } else if (type == SPY_MSG_INT16_IQ) { /* 16-bit (forced by the server): to 8-bit for the demodulator */
            const int16_t *s = (const int16_t *)body;
            uint32_t ns = size / 2;
            for (uint32_t k = 0; k < ns; k++) {
                int v = (s[k] >> 8) + 128;
                conv[k] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
            }
            got_iq += ns / 2;
            r->applied_gain = 300 + ((int)(h[1] >> 16) - dg0) * 10;
            for (uint32_t k = 0; k + 1 < ns; k += 32) {
                int x = conv[k] - 128, y = conv[k + 1] - 128;
                agc_p += x * x + y * y;
                agc_n++;
                if (conv[k] == 0 || conv[k] == 255 || conv[k + 1] == 0 || conv[k + 1] == 255) agc_clip++;
            }
            spy_feed(r, conv, (int)(ns / 2), rate);
        }
    }
out:
    pthread_mutex_lock(&r->lock);
    r->restart = 0; /* (no restart loop: the app's auto-reconnect handles a lost server) */
    pthread_mutex_unlock(&r->lock);
    if (fail) set_state(r, KIWI_ERROR, fail);
    if (fd >= 0) close(fd);
    rdsp_destroy(d);
    free(body);
    free(conv);
}

int rtl_spy_range(rtl *r, double *lo, double *hi)
{
    pthread_mutex_lock(&r->lock);
    int ok = r->spy && r->spy_cmax > 0 && r->spy_iq_rate > 0;
    if (ok) {
        double h = r->spy_iq_rate / 2.0 * 0.9;
        *lo = r->spy_cmin - h;
        *hi = r->spy_cmax + h;
        if (*lo < r->spy_fmin) *lo = r->spy_fmin;
        if (r->spy_fmax > 0 && *hi > r->spy_fmax) *hi = r->spy_fmax;
        if (*lo < 0) *lo = 0;
    }
    pthread_mutex_unlock(&r->lock);
    return ok;
}

/* 1 = this client may move the SpyServer's device, 0 = only inside the owner's window,
 * -1 = not a SpyServer / not connected yet. *changes (may be NULL) counts mid-session flips. */
int rtl_spy_control(rtl *r, int *changes)
{
    pthread_mutex_lock(&r->lock);
    if (getenv("SDR_SPY_NOCTL_FOR") && r->spy && r->spy_cmax > 0 && !r->spy_control) {
        /* dev aid with SDR_SPY_NOCTL: after N s "the other listener leaves" - control comes back */
        static time_t t0;
        if (!t0) t0 = time(NULL);
        if (time(NULL) - t0 > atoi(getenv("SDR_SPY_NOCTL_FOR"))) {
            r->spy_control = 1;
            r->spy_control_changes++;
            fprintf(stderr, "[spy] control GAINED (dev aid): the other listener left\n");
        }
    }
    if (getenv("SDR_SPY_FLIP_AT") && r->spy && r->spy_cmax > 0) {
        /* dev aid: replay H log 2026-12-22 - at N s another listener comes and goes at once
         * ("control LOST" + "control GAINED" back to back): two changes, control stays here */
        static time_t t1;
        static int done;
        if (!t1) t1 = time(NULL);
        if (!done && time(NULL) - t1 > atoi(getenv("SDR_SPY_FLIP_AT"))) {
            done = 1;
            r->spy_control_changes += 2;
            fprintf(stderr, "[spy] control LOST + GAINED (dev aid replay)\n");
        }
    }
    int v = r->spy && r->spy_cmax > 0 ? r->spy_control : -1;
    if (changes) *changes = r->spy_control_changes;
    pthread_mutex_unlock(&r->lock);
    return v;
}

static void *worker(void *arg)
{
    rtl *r = arg;
    for (;;) {
        set_state(r, KIWI_CONNECTING, "");
        if (!strncmp(r->src, "file:", 5)) run_file(r, r->src);
        else if (!strncmp(r->src, "spy:", 4)) run_spy(r, r->src);
        else run_dongle(r);
        pthread_mutex_lock(&r->lock);
        rdsp *d = r->dsp;
        r->dsp = NULL;
        pthread_mutex_unlock(&r->lock);
        rdsp_destroy(d);
        pthread_mutex_lock(&r->lock);
        int again = r->restart && !r->stop;
        r->restart = 0;
        pthread_mutex_unlock(&r->lock);
        if (!again) break;
    }
    return NULL;
}

void rtl_start(rtl *r, const char *src)
{
    rtl_stop(r);
    snprintf(r->src, sizeof r->src, "%s", src ? src : "");
    r->spy = !strncmp(r->src, "spy:", 4);
    r->spy_cmin = r->spy_cmax = r->spy_fmin = r->spy_fmax = 0;
    r->spy_control = 0;
    r->spy_control_changes = 0;
    r->stop = 0;
    r->restart = 0;
    set_state(r, KIWI_CONNECTING, "");
    r->thread_on = pthread_create(&r->th, NULL, worker, r) == 0;
}

void rtl_stop(rtl *r)
{
    if (!r->thread_on) return;
    r->stop = 1;
    pthread_join(r->th, NULL);
    r->thread_on = 0;
    pthread_mutex_lock(&r->lock);
    if (r->state != KIWI_ERROR) r->state = KIWI_IDLE;
    r->msg[0] = 0;
    pthread_mutex_unlock(&r->lock);
}

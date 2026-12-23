/* Remote access: SSH server (bundled dropbear) + live monitor web server.
 * See remote.h. Everything here runs only while switched on in Settings. */
#define _GNU_SOURCE
#include "remote.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static char app_dir[512];
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t frame_cv = PTHREAD_COND_INITIALIZER;

/* ------------------------------------------------------------------ helpers */

static int copy_file(const char *from, const char *to, mode_t mode)
{
    int in = open(from, O_RDONLY);
    if (in < 0) return -1;
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.tmp", to);
    int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out < 0) { close(in); return -1; }
    char buf[65536];
    ssize_t r;
    int ok = 1;
    while ((r = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)r) != r) { ok = 0; break; }
    if (r < 0) ok = 0;
    close(in);
    fchmod(out, mode);
    close(out);
    if (!ok || rename(tmp, to) != 0) { unlink(tmp); return -1; }
    return 0;
}

static pid_t spawn_args(char *const argv[])
{
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addclosefrom_np(&fa, 3); /* stdout/stderr stay = log.txt */
    posix_spawnattr_init(&at);
    sigset_t def;
    sigemptyset(&def);
    sigaddset(&def, SIGPIPE);
    sigaddset(&def, SIGCHLD);
    posix_spawnattr_setsigdefault(&at, &def);
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&at, &none);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSID);
    pid_t pid = -1;
    int r = posix_spawn(&pid, argv[0], &fa, &at, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    return r == 0 ? pid : -1;
}

static int run_wait(char *const argv[])
{
    pid_t p = spawn_args(argv);
    if (p < 0) return -1;
    int stt = 0;
    if (waitpid(p, &stt, 0) < 0) return -1;
    return WIFEXITED(stt) ? WEXITSTATUS(stt) : -1;
}

void remote_ip(char *out, int n)
{
    out[0] = 0;
    struct ifaddrs *ifa, *i;
    if (getifaddrs(&ifa) != 0) return;
    for (int pass = 0; pass < 2 && !out[0]; pass++) /* wlan0 first, then any non-loopback */
        for (i = ifa; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || (i->ifa_flags & IFF_LOOPBACK)) continue;
            if (pass == 0 && strncmp(i->ifa_name, "wlan", 4) != 0) continue;
            inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, out, (socklen_t)n);
            break;
        }
    freeifaddrs(ifa);
}

/* ------------------------------------------------------------------ SSH (dropbear) */

#define RUN_DIR "/run/sdr-ssh" /* root-owned, not group/world writable: dropbear checks the whole path */
static pid_t ssh_pid;
static char ssh_msg[160];
static int ssh_port = REMOTE_SSH_PORT;

const char *remote_ssh_msg(void) { return ssh_msg; }
int remote_ssh_port(void) { return ssh_port; }

/* can a server listen on this TCP port now? (the RG35XX H's own firmware runs OpenSSH on 22:
 * dropbear then died with "Address already in use" - H log 2026-12-22) */
static int port_free(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 1; /* (can't tell: let dropbear try) */
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    int ok = bind(fd, (struct sockaddr *)&a, sizeof a) == 0;
    close(fd);
    return ok;
}

/* the port SSH runs on, or would run on if switched on now (for the how-to text) */
int remote_ssh_port_guess(void)
{
    if (ssh_pid > 0) return ssh_port;
    return port_free(REMOTE_SSH_PORT) ? REMOTE_SSH_PORT : REMOTE_SSH_PORT_ALT;
}

int remote_ssh_keys(void)
{
    char p[600];
    snprintf(p, sizeof p, "%s/ssh/authorized_keys", app_dir);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    char line[4096];
    int n = 0;
    while (fgets(line, sizeof line, f))
        if (strstr(line, "ssh-") || strstr(line, "ecdsa-")) n++;
    fclose(f);
    return n;
}

int remote_ssh_running(void)
{
    if (ssh_pid <= 0) return 0;
    int stt;
    if (waitpid(ssh_pid, &stt, WNOHANG) == ssh_pid) {
        fprintf(stderr, "[remote] ssh server stopped by itself (status %d)\n", stt);
        snprintf(ssh_msg, sizeof ssh_msg, "SSH server stopped - see log");
        ssh_pid = 0;
        return 0;
    }
    return 1;
}

static void ssh_stop(void)
{
    if (ssh_pid > 0) {
        kill(ssh_pid, SIGTERM); /* the listener only: open sessions keep going */
        for (int i = 0; i < 20 && waitpid(ssh_pid, NULL, WNOHANG) == 0; i++) usleep(50000);
        if (waitpid(ssh_pid, NULL, WNOHANG) == 0) { kill(ssh_pid, SIGKILL); waitpid(ssh_pid, NULL, 0); }
        fprintf(stderr, "[remote] ssh server stopped\n");
    }
    ssh_pid = 0;
}

int remote_ssh_set(int on)
{
    if (!on) { ssh_stop(); ssh_msg[0] = 0; return 0; }
    if (remote_ssh_running()) return 0;
    char src[600], dst[600];
    { /* a server left over from a crashed run would keep the port busy */
        FILE *pf = fopen(RUN_DIR "/dropbear.pid", "r");
        int old = 0;
        if (pf) { if (fscanf(pf, "%d", &old) != 1) old = 0; fclose(pf); }
        char exe[64], link[256] = "";
        snprintf(exe, sizeof exe, "/proc/%d/exe", old);
        ssize_t l = old > 1 ? readlink(exe, link, sizeof link - 1) : -1;
        if (l > 0) { link[l] = 0; if (strstr(link, "dropbearmulti")) { kill(old, SIGTERM); usleep(200000); } }
    }
    mkdir(RUN_DIR, 0700);
    mkdir(RUN_DIR "/bin", 0755);
    chmod(RUN_DIR, 0700);
    /* tools: dropbear, dropbearkey, scp (one binary) + sftp-server; the card can't hold unix permissions */
    snprintf(src, sizeof src, "%s/ssh/dropbearmulti", app_dir);
    if (copy_file(src, RUN_DIR "/bin/dropbearmulti", 0755) != 0) {
        snprintf(ssh_msg, sizeof ssh_msg, "SSH files missing (ssh/dropbearmulti)");
        fprintf(stderr, "[remote] %s: %s\n", src, strerror(errno));
        return -1;
    }
    static const char *links[] = { "dropbear", "dropbearkey", "scp" };
    for (int i = 0; i < 3; i++) {
        snprintf(dst, sizeof dst, RUN_DIR "/bin/%s", links[i]);
        unlink(dst);
        if (symlink("dropbearmulti", dst) != 0) fprintf(stderr, "[remote] symlink %s: %s\n", dst, strerror(errno));
    }
    snprintf(src, sizeof src, "%s/ssh/sftp-server", app_dir);
    copy_file(src, RUN_DIR "/bin/sftp-server", 0755); /* optional (SFTP for WinSCP / FileZilla) */
    /* keys: ssh/authorized_keys on the card -> RUN_DIR (mode 600) */
    snprintf(src, sizeof src, "%s/ssh/authorized_keys", app_dir);
    unlink(RUN_DIR "/authorized_keys");
    if (copy_file(src, RUN_DIR "/authorized_keys", 0600) != 0 || remote_ssh_keys() == 0)
        fprintf(stderr, "[remote] no keys in ssh/authorized_keys - nobody can log in yet\n");
    /* host key: made once, kept on the card so the PC doesn't warn about a changed key */
    char card_key[600];
    snprintf(card_key, sizeof card_key, "%s/ssh/host_key_ed25519", app_dir);
    if (access(card_key, R_OK) != 0) {
        unlink(RUN_DIR "/host_key");
        char *a[] = { RUN_DIR "/bin/dropbearkey", "-t", "ed25519", "-f", RUN_DIR "/host_key", NULL };
        int rc = run_wait(a);
        if (rc != 0 || copy_file(RUN_DIR "/host_key", card_key, 0600) != 0)
            fprintf(stderr, "[remote] host key: dropbearkey rc %d\n", rc);
    } else copy_file(card_key, RUN_DIR "/host_key", 0600);
    /* port 22, or REMOTE_SSH_PORT_ALT when something else (the H's system OpenSSH) holds 22 */
    ssh_port = REMOTE_SSH_PORT;
    if (!port_free(REMOTE_SSH_PORT)) {
        if (port_free(REMOTE_SSH_PORT_ALT)) {
            fprintf(stderr, "[remote] port %d is taken (the system's own SSH server?): using port %d\n", REMOTE_SSH_PORT,
                    REMOTE_SSH_PORT_ALT);
            ssh_port = REMOTE_SSH_PORT_ALT;
        } else {
            snprintf(ssh_msg, sizeof ssh_msg, "SSH: ports %d and %d both busy", REMOTE_SSH_PORT, REMOTE_SSH_PORT_ALT);
            fprintf(stderr, "[remote] %s\n", ssh_msg);
            return -1;
        }
    }
    char port[16];
    snprintf(port, sizeof port, "%d", ssh_port);
    char *a[] = { RUN_DIR "/bin/dropbear", "-F", "-p", port, /* log goes to stderr (= log.txt); password login is not built in */ "-r", RUN_DIR "/host_key",
                  "-D", RUN_DIR, "-P", RUN_DIR "/dropbear.pid", NULL };
    ssh_pid = spawn_args(a);
    if (ssh_pid <= 0) {
        ssh_pid = 0;
        snprintf(ssh_msg, sizeof ssh_msg, "SSH server could not start");
        return -1;
    }
    usleep(300000);
    if (!remote_ssh_running()) {
        snprintf(ssh_msg, sizeof ssh_msg, "SSH server could not start (see log.txt)");
        return -1;
    }
    ssh_msg[0] = 0;
    fprintf(stderr, "[remote] ssh server running on port %d (pid %d, %d key(s))\n", ssh_port, (int)ssh_pid,
            remote_ssh_keys());
    return 0;
}

/* ------------------------------------------------------------------ PNG (stored deflate) */

static uint32_t crc_tab[256];
static void crc_init(void)
{
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_tab[n] = c;
    }
}
static uint32_t crc_upd(uint32_t c, const uint8_t *p, size_t n)
{
    while (n--) c = crc_tab[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c;
}
static void be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

/* returns malloc'd PNG */
static uint8_t *png_encode(const uint32_t *px, int w, int h, size_t *len)
{
    size_t raw = (size_t)h * (1 + (size_t)w * 3);
    size_t nblk = (raw + 65534) / 65535;
    size_t zlen = 2 + raw + nblk * 5 + 4;
    size_t total = 8 + 25 + 12 + zlen + 12;
    uint8_t *o = malloc(total), *p = o;
    if (!o) return NULL;
    static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    memcpy(p, sig, 8); p += 8;
    be32(p, 13); memcpy(p + 4, "IHDR", 4);
    be32(p + 8, (uint32_t)w); be32(p + 12, (uint32_t)h);
    p[16] = 8; p[17] = 2; p[18] = 0; p[19] = 0; p[20] = 0;
    be32(p + 21, crc_upd(0xFFFFFFFFu, p + 4, 17) ^ 0xFFFFFFFFu);
    p += 25;
    uint8_t *idat = p;
    be32(p, (uint32_t)zlen); memcpy(p + 4, "IDAT", 4); p += 8;
    uint8_t *z = p;
    *p++ = 0x78; *p++ = 0x01;
    uint32_t a = 1, b = 0;
    size_t left = raw, inblk = 0;
    for (int y = 0; y < h; y++)
        for (int x = -1; x < w; x++) {
            uint8_t v[3];
            int nv;
            if (x < 0) { v[0] = 0; nv = 1; }
            else {
                uint32_t c = px[(size_t)y * w + x];
                v[0] = c >> 16; v[1] = c >> 8; v[2] = c; nv = 3;
            }
            for (int i = 0; i < nv; i++) {
                if (inblk == 0) { /* new stored block */
                    size_t bl = left < 65535 ? left : 65535;
                    *p++ = left <= 65535 ? 1 : 0;
                    *p++ = bl & 0xFF; *p++ = bl >> 8;
                    *p++ = ~bl & 0xFF; *p++ = (~bl >> 8) & 0xFF;
                    inblk = bl;
                }
                *p++ = v[i];
                a = (a + v[i]) % 65521; b = (b + a) % 65521;
                inblk--; left--;
            }
        }
    be32(p, (b << 16) | a); p += 4;
    be32(p, crc_upd(0xFFFFFFFFu, idat + 4, (size_t)(p - z) + 4) ^ 0xFFFFFFFFu); p += 4;
    be32(p, 0); memcpy(p + 4, "IEND", 4); be32(p + 8, crc_upd(0xFFFFFFFFu, (const uint8_t *)"IEND", 4) ^ 0xFFFFFFFFu);
    p += 12;
    *len = (size_t)(p - o);
    return o;
}

/* ------------------------------------------------------------------ shared state with the main thread */

static uint32_t *frame;    /* last copied screen */
static int frame_w, frame_h;
static unsigned frame_seq, frame_want;
static char state_json[2048] = "{}";
static char press_q[16][64];
static int press_head, press_tail;
static volatile int restart_req;

void remote_frame(const uint32_t *argb, int w, int h)
{
    if (!frame_want) return;
    pthread_mutex_lock(&mu);
    if (!frame || frame_w != w || frame_h != h) {
        free(frame);
        frame = malloc((size_t)w * h * 4);
        frame_w = w; frame_h = h;
    }
    if (frame) memcpy(frame, argb, (size_t)w * h * 4);
    frame_want = 0;
    frame_seq++;
    pthread_cond_broadcast(&frame_cv);
    pthread_mutex_unlock(&mu);
}

int remote_take_press(char *out, int n)
{
    int got = 0;
    pthread_mutex_lock(&mu);
    if (press_head != press_tail) {
        snprintf(out, (size_t)n, "%s", press_q[press_tail]);
        press_tail = (press_tail + 1) % 16;
        got = 1;
    }
    pthread_mutex_unlock(&mu);
    return got;
}

void remote_set_state(const char *json)
{
    pthread_mutex_lock(&mu);
    snprintf(state_json, sizeof state_json, "%s", json);
    pthread_mutex_unlock(&mu);
}

int remote_restart_requested(void) { return restart_req; }

/* ------------------------------------------------------------------ live monitor sound
 * The radio sound as heard (before the device volume: the page has its own), copied by
 * the audio thread into a ring; each /audio listener streams it from its own position.
 * Stream format: repeated [uint32 rate][uint32 frames] + frames x (int16 L, int16 R), LE. */

#define AU_CAP (48000 * 2) /* frames: 2 s at 48 kHz */
static int16_t au_ring[AU_CAP * 2];
static uint64_t au_w;     /* frames written so far */
static int au_rate;
static pthread_mutex_t au_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t au_cv = PTHREAD_COND_INITIALIZER;
static volatile int au_listeners;

int remote_audio_listeners(void) { return au_listeners; }

void remote_audio_push(const int16_t *lr, int frames, int rate)
{
    if (!au_listeners || frames <= 0) return;
    pthread_mutex_lock(&au_mu);
    if (rate != au_rate) au_rate = rate;
    for (int i = 0; i < frames; i++) {
        size_t k = (size_t)((au_w + (uint64_t)i) % AU_CAP) * 2;
        au_ring[k] = lr[2 * i];
        au_ring[k + 1] = lr[2 * i + 1];
    }
    au_w += (uint64_t)frames;
    pthread_cond_broadcast(&au_cv);
    pthread_mutex_unlock(&au_mu);
}

static volatile int web_on;

static int send_all(int fd, const void *buf, size_t n);

/* one listener: streams until the page closes it or the monitor is switched off */
static void serve_audio(int fd)
{
    struct timeval tv = { 5, 0 }; /* a stalled browser must not hold the thread for ever */
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    static const char hdr[] = "HTTP/1.0 200 OK\r\nContent-Type: application/octet-stream\r\nCache-Control: no-store\r\n"
                              "Access-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n";
    if (send_all(fd, hdr, sizeof hdr - 1)) return;
    int n = __sync_add_and_fetch(&au_listeners, 1);
    fprintf(stderr, "[remote] sound listener connected (%d listening)\n", n);
    pthread_mutex_lock(&au_mu);
    uint64_t pos = au_w;
    pthread_mutex_unlock(&au_mu);
    static __thread int16_t out[4096 * 2 + 4];
    long sent = 0;
    while (web_on) {
        pthread_mutex_lock(&au_mu);
        if (au_w == pos) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 300000000;
            if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
            pthread_cond_timedwait(&au_cv, &au_mu, &ts);
        }
        uint64_t w = au_w;
        if (w - pos > (uint64_t)AU_CAP / 2) pos = w - (uint64_t)(au_rate > 0 ? au_rate / 5 : 2400); /* fell behind: catch up */
        int nf = (int)(w - pos);
        if (nf > 4096) nf = 4096;
        uint32_t rate = (uint32_t)au_rate;
        for (int i = 0; i < nf; i++) {
            size_t k = (size_t)((pos + (uint64_t)i) % AU_CAP) * 2;
            out[4 + 2 * i] = au_ring[k];
            out[4 + 2 * i + 1] = au_ring[k + 1];
        }
        pthread_mutex_unlock(&au_mu);
        if (nf <= 0) continue;
        pos += (uint64_t)nf;
        uint32_t h[2] = { rate, (uint32_t)nf };
        memcpy(out, h, 8);
        if (send_all(fd, out, 8 + (size_t)nf * 4)) break;
        sent += nf;
    }
    n = __sync_sub_and_fetch(&au_listeners, 1);
    fprintf(stderr, "[remote] sound listener left after %.0f s (%d listening)\n", au_rate > 0 ? (double)sent / au_rate : 0.0, n);
}

/* ------------------------------------------------------------------ web server */

static int web_fd = -1;
static pthread_t web_thr;
static char web_pin[16];
static volatile int web_clients;

int remote_web_running(void) { return web_on; }

static int send_all(int fd, const void *buf, size_t n)
{
    const char *p = buf;
    while (n) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}

static void reply(int fd, const char *status, const char *type, const void *body, size_t len, const char *extra)
{
    char h[512];
    int hl = snprintf(h, sizeof h,
                      "HTTP/1.0 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                      "Access-Control-Allow-Origin: *\r\nAccess-Control-Expose-Headers: X-Log-Size\r\n%sConnection: close\r\n\r\n",
                      status, type, len, extra ? extra : "");
    if (send_all(fd, h, (size_t)hl) == 0 && len) send_all(fd, body, len);
}

static void reply_text(int fd, const char *status, const char *s)
{
    reply(fd, status, "text/plain; charset=utf-8", s, strlen(s), NULL);
}

/* value of ?key= / &key= in q (URL-decoded) */
static int query_get(const char *q, const char *key, char *out, int n)
{
    size_t kl = strlen(key);
    for (const char *p = q; p && *p;) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            p += kl + 1;
            int i = 0;
            while (*p && *p != '&' && i < n - 1) {
                if (*p == '%' && p[1] && p[2]) {
                    char hx[3] = { p[1], p[2], 0 };
                    out[i++] = (char)strtol(hx, NULL, 16);
                    p += 3;
                } else { out[i++] = *p == '+' ? '+' : *p; p++; }
            }
            out[i] = 0;
            return 1;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return 0;
}

#include "monitor_page.h" /* the page: tools/monitor.html (make regenerates it) */

static void serve_log(int fd, const char *q)
{
    char from[24] = "0";
    query_get(q, "from", from, sizeof from);
    char path[600];
    snprintf(path, sizeof path, "%s/log.txt", app_dir);
    FILE *f = fopen(path, "rb");
    if (!f) { reply_text(fd, "404 Not Found", "no log.txt\n"); return; }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    long start = !strcmp(from, "tail") ? size - 16384 : atol(from);
    if (start < 0) start = 0;
    if (start > size) start = 0; /* log restarted */
    long n = size - start;
    if (n > 1 << 20) { start = size - (1 << 20); n = 1 << 20; }
    char *buf = malloc((size_t)n + 1);
    fseek(f, start, SEEK_SET);
    size_t got = buf ? fread(buf, 1, (size_t)n, f) : 0;
    fclose(f);
    char extra[64];
    snprintf(extra, sizeof extra, "X-Log-Size: %ld\r\n", start + (long)got);
    reply(fd, "200 OK", "text/plain; charset=utf-8", buf, got, extra);
    free(buf);
}

static void serve_screen(int fd)
{
    pthread_mutex_lock(&mu);
    unsigned seq = frame_seq;
    frame_want = 1;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 500000000;
    if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    while (frame_seq == seq)
        if (pthread_cond_timedwait(&frame_cv, &mu, &ts) != 0) break;
    uint8_t *png = NULL;
    size_t len = 0;
    if (frame) png = png_encode(frame, frame_w, frame_h, &len);
    pthread_mutex_unlock(&mu);
    if (!png) { reply_text(fd, "503 Service Unavailable", "no frame yet\n"); return; }
    reply(fd, "200 OK", "image/png", png, len, NULL);
    free(png);
}

static void *client_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char req[2048];
    int n = 0;
    struct pollfd pf = { fd, POLLIN, 0 };
    while (n < (int)sizeof req - 1 && poll(&pf, 1, 5000) > 0) {
        ssize_t r = recv(fd, req + n, sizeof req - 1 - (size_t)n, 0);
        if (r <= 0) break;
        n += (int)r;
        req[n] = 0;
        if (strstr(req, "\r\n\r\n") || strstr(req, "\n\n")) break;
    }
    req[n] = 0;
    char method[8] = "", target[1024] = "";
    if (sscanf(req, "%7s %1023s", method, target) == 2) {
        char *q = strchr(target, '?');
        if (q) *q++ = 0;
        else q = "";
        char pin[16] = "";
        query_get(q, "pin", pin, sizeof pin);
        if (strcmp(pin, web_pin) != 0) {
            reply_text(fd, "403 Forbidden", "Add ?pin=NNNN (the PIN shown in Settings > Remote access)\n");
        } else if (!strcmp(target, "/")) {
            reply(fd, "200 OK", "text/html; charset=utf-8", page_html, sizeof page_html - 1, NULL);
        } else if (!strcmp(target, "/screen.png")) {
            serve_screen(fd);
        } else if (!strcmp(target, "/audio")) {
            serve_audio(fd);
        } else if (!strcmp(target, "/state")) {
            char js[2048];
            pthread_mutex_lock(&mu);
            snprintf(js, sizeof js, "%s", state_json);
            pthread_mutex_unlock(&mu);
            reply(fd, "200 OK", "application/json", js, strlen(js), NULL);
        } else if (!strcmp(target, "/log")) {
            serve_log(fd, q);
        } else if (!strcmp(target, "/press")) {
            char b[256] = "";
            query_get(q, "b", b, sizeof b);
            /* "up,up,a" = several presses, one per frame-ish (queued) */
            int queued = 0;
            for (char *t = strtok(b, ", "); t; t = strtok(NULL, ", ")) {
                pthread_mutex_lock(&mu);
                int nh = (press_head + 1) % 16;
                if (nh != press_tail) { snprintf(press_q[press_head], 64, "%s", t); press_head = nh; queued++; }
                pthread_mutex_unlock(&mu);
            }
            char m[64];
            snprintf(m, sizeof m, "queued %d\n", queued);
            reply_text(fd, "200 OK", m);
        } else if (!strcmp(target, "/restart")) {
            reply_text(fd, "200 OK", "restarting\n");
            restart_req = 1;
        } else reply_text(fd, "404 Not Found", "not found\n");
    }
    close(fd);
    __sync_fetch_and_sub(&web_clients, 1);
    return NULL;
}

static void *web_thread(void *arg)
{
    (void)arg;
    while (web_on) {
        struct pollfd pf = { web_fd, POLLIN, 0 };
        if (poll(&pf, 1, 300) <= 0) continue;
        int c = accept(web_fd, NULL, NULL);
        if (c < 0) continue;
        if (web_clients >= 12) { close(c); continue; } /* (a sound listener holds one for as long as it plays) */
        int one = 1;
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        __sync_fetch_and_add(&web_clients, 1);
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &at, client_thread, (void *)(intptr_t)c) != 0) {
            close(c);
            __sync_fetch_and_sub(&web_clients, 1);
        }
        pthread_attr_destroy(&at);
    }
    return NULL;
}

int remote_web_set(int on, const char *pin)
{
    if (pin) snprintf(web_pin, sizeof web_pin, "%s", pin);
    if (!on) {
        if (web_on) {
            web_on = 0;
            pthread_join(web_thr, NULL);
            close(web_fd);
            web_fd = -1;
            fprintf(stderr, "[remote] live monitor stopped\n");
        }
        return 0;
    }
    if (web_on) return 0;
    web_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (web_fd < 0) return -1;
    int one = 1;
    setsockopt(web_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_port = htons(REMOTE_WEB_PORT);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(web_fd, (struct sockaddr *)&a, sizeof a) != 0 || listen(web_fd, 8) != 0) {
        fprintf(stderr, "[remote] live monitor: port %d: %s\n", REMOTE_WEB_PORT, strerror(errno));
        close(web_fd);
        web_fd = -1;
        return -1;
    }
    web_on = 1;
    if (pthread_create(&web_thr, NULL, web_thread, NULL) != 0) {
        web_on = 0;
        close(web_fd);
        web_fd = -1;
        return -1;
    }
    fprintf(stderr, "[remote] live monitor on port %d\n", REMOTE_WEB_PORT);
    return 0;
}

/* ------------------------------------------------------------------ init */

void remote_init(const char *dir)
{
    snprintf(app_dir, sizeof app_dir, "%s", dir);
    crc_init();
}

void remote_shutdown(void)
{
    remote_web_set(0, NULL);
    ssh_stop();
}

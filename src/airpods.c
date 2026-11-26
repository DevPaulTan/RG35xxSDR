/* AirPods extras over AAP (see airpods.h). */
#define _GNU_SOURCE
#include "airpods.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

/* Bluetooth socket definitions (as in <bluetooth/l2cap.h>, without needing the headers) */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_L2CAP 0
typedef struct { uint8_t b[6]; } __attribute__((packed)) bt_addr;
struct sockaddr_l2_ {
    sa_family_t l2_family;
    unsigned short l2_psm;
    bt_addr l2_bdaddr;
    unsigned short l2_cid;
    uint8_t l2_bdaddr_type;
};
#define AAP_PSM 0x1001

static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static ap_state S = { .left = -1, .right = -1, .box = -1, .ear1 = -1, .ear2 = -1 };
static pthread_t thr;
static volatile int stop_req;
static int want_mode;      /* mode to send (0 = none) */
static int want_ca = -1;   /* conversation awareness to send: 1 on, 0 off, -1 none */
static int fd_live = -1;

static void logf_(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[airpods] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static void set_status(const char *s)
{
    pthread_mutex_lock(&m);
    snprintf(S.status, sizeof S.status, "%s", s);
    pthread_mutex_unlock(&m);
}

const char *ap_mode_name(int mode)
{
    switch (mode) {
    case AP_MODE_OFF: return "OFF";
    case AP_MODE_ANC: return "NOISE CANCELLATION";
    case AP_MODE_TRANSPARENCY: return "TRANSPARENCY";
    case AP_MODE_ADAPTIVE: return "ADAPTIVE";
    }
    return "...";
}

static int send_hex(int fd, const uint8_t *p, size_t n, const char *what)
{
    ssize_t r = send(fd, p, n, 0);
    if (r != (ssize_t)n) {
        logf_("send %s failed: %s", what, strerror(errno));
        return 0;
    }
    return 1;
}

/* packets (from the documented layouts) */
static const uint8_t HANDSHAKE[16] = { 0x00, 0x00, 0x04, 0x00, 0x01, 0x00, 0x02, 0x00 };
static const uint8_t FEATURES[14] = { 0x04, 0x00, 0x04, 0x00, 0x4d, 0x00, 0xd7, 0x00 };
static const uint8_t NOTIFY[11] = { 0x04, 0x00, 0x04, 0x00, 0x0f, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff };
static const uint8_t ALLOW_OFF[11] = { 0x04, 0x00, 0x04, 0x00, 0x09, 0x00, 0x34, 0x01, 0x00, 0x00, 0x00 };

static int ear_val(uint8_t v) { return v <= 2 ? v : AP_EAR_UNKNOWN; }

static void parse(const uint8_t *p, size_t n, int fd, int *got_battery)
{
    static const uint8_t HDR[4] = { 0x04, 0x00, 0x04, 0x00 };
    if (n >= 4 && p[0] == 0x01 && p[1] == 0x00 && p[2] == 0x04 && p[3] == 0x00) { /* handshake ack */
        send_hex(fd, FEATURES, sizeof FEATURES, "features");
        return;
    }
    if (n < 6 || memcmp(p, HDR, 4) != 0) return;
    uint8_t op = p[4];
    if (op == 0x2b) { /* features ack */
        send_hex(fd, NOTIFY, sizeof NOTIFY, "notify");
        return;
    }
    if (op == 0x04 && n >= 7) { /* battery: count, then [type, 1, level, status, 1] */
        int cnt = p[6];
        pthread_mutex_lock(&m);
        for (int i = 0; i < cnt && 7 + 5 * i + 4 < (int)n; i++) {
            const uint8_t *e = p + 7 + 5 * i;
            int type = e[0], level = e[2], st = e[3];
            if (st == 0x04 || level > 100) continue; /* that part isn't connected */
            int chg = st == 0x01;
            if (type == 0x04) { S.left = level; S.left_chg = chg; }
            else if (type == 0x02) { S.right = level; S.right_chg = chg; }
            else if (type == 0x08) { S.box = level; S.box_chg = chg; }
            else if (type == 0x01) { S.left = S.right = level; S.left_chg = S.right_chg = chg; }
        }
        S.linked = 1;
        pthread_mutex_unlock(&m);
        *got_battery = 1;
        return;
    }
    if (op == 0x06 && n >= 8) { /* ear detection: primary, secondary */
        pthread_mutex_lock(&m);
        S.ear1 = ear_val(p[6]);
        S.ear2 = ear_val(p[7]);
        S.linked = 1;
        pthread_mutex_unlock(&m);
        return;
    }
    if (op == 0x09 && n >= 8 && p[6] == 0x0d) { /* listening mode report */
        pthread_mutex_lock(&m);
        if (p[7] >= 1 && p[7] <= 4) S.mode = p[7];
        S.linked = 1;
        pthread_mutex_unlock(&m);
        logf_("noise control is %s", ap_mode_name(p[7]));
        return;
    }
    if (op == 0x09 && n >= 8 && p[6] == 0x28) { /* conversation awareness: 1 on, 2 off */
        pthread_mutex_lock(&m);
        S.ca = p[7] == 0x01;
        S.linked = 1;
        pthread_mutex_unlock(&m);
        logf_("conversation awareness is %s", p[7] == 0x01 ? "on" : "off");
        return;
    }
    if (op == 0x1d && n > 6) { /* information: name\0 model\0 ... */
        const char *s = (const char *)p + 6;
        size_t l = strnlen(s, n - 6);
        if (6 + l + 1 < n) {
            const char *model = s + l + 1;
            pthread_mutex_lock(&m);
            snprintf(S.model, sizeof S.model, "%.*s", (int)strnlen(model, n - 6 - l - 1), model);
            pthread_mutex_unlock(&m);
            logf_("model %s", S.model);
        }
    }
}

static int parse_mac(const char *mac, bt_addr *a)
{
    unsigned v[6];
    if (sscanf(mac, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return 0;
    for (int i = 0; i < 6; i++) a->b[i] = (uint8_t)v[5 - i]; /* bdaddr_t is little-endian */
    return 1;
}

static int aap_connect(const char *mac)
{
    struct sockaddr_l2_ sa;
    memset(&sa, 0, sizeof sa);
    sa.l2_family = AF_BLUETOOTH;
    sa.l2_psm = AAP_PSM; /* little-endian host = Bluetooth byte order */
    if (!parse_mac(mac, &sa.l2_bdaddr)) return -1;
    int fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_CLOEXEC, BTPROTO_L2CAP);
    if (fd < 0) { logf_("socket: %s", strerror(errno)); return -1; }
    int fl = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int r = connect(fd, (struct sockaddr *)&sa, sizeof sa);
    if (r < 0 && errno != EINPROGRESS) { logf_("connect: %s", strerror(errno)); close(fd); return -1; }
    if (r < 0) {
        struct pollfd pf = { fd, POLLOUT, 0 };
        if (poll(&pf, 1, 10000) <= 0) { logf_("connect: timeout"); close(fd); return -1; }
        int err = 0;
        socklen_t el = sizeof err;
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el);
        if (err) { logf_("connect: %s", strerror(err)); close(fd); return -1; }
    }
    fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    return fd;
}

static long ms_now(void)
{
    struct timeval t;
    gettimeofday(&t, NULL);
    return t.tv_sec * 1000L + t.tv_usec / 1000;
}

static void *ap_thread(void *arg)
{
    (void)arg;
    char mac[18];
    pthread_mutex_lock(&m);
    snprintf(mac, sizeof mac, "%s", S.mac);
    pthread_mutex_unlock(&m);
    if (getenv("SDR_FAKE_NET") && atoi(getenv("SDR_FAKE_NET"))) { /* PC test: simulated AirPods Pro 2 */
        pthread_mutex_lock(&m);
        S.linked = 1;
        S.left = 80; S.right = 75; S.box = 60; S.box_chg = 1;
        S.ear1 = S.ear2 = AP_EAR_IN;
        S.mode = AP_MODE_ANC;
        S.ca = 1;
        snprintf(S.model, sizeof S.model, "A3048");
        pthread_mutex_unlock(&m);
        while (!stop_req) {
            pthread_mutex_lock(&m);
            if (want_mode) { logf_("set noise control %s (fake)", ap_mode_name(want_mode)); want_mode = 0; }
            pthread_mutex_unlock(&m);
            usleep(100000);
        }
        pthread_mutex_lock(&m);
        S.running = 0;
        pthread_mutex_unlock(&m);
        return NULL;
    }
    for (int attempt = 0; !stop_req && attempt < 30; attempt++) {
        set_status("Connecting to AirPods controls...");
        int fd = aap_connect(mac);
        if (fd < 0) {
            set_status("AirPods controls not answering - retrying");
            for (int i = 0; i < 50 && !stop_req; i++) usleep(100000);
            continue;
        }
        logf_("AAP channel open to %s", mac);
        pthread_mutex_lock(&m);
        fd_live = fd;
        pthread_mutex_unlock(&m);
        send_hex(fd, HANDSHAKE, sizeof HANDSHAKE, "handshake");
        set_status("");
        int got_battery = 0, allowed_off = 0;
        long t_open = ms_now(), t_notify = 0;
        while (!stop_req) {
            int wm, wc;
            pthread_mutex_lock(&m);
            wm = want_mode;
            want_mode = 0;
            wc = want_ca;
            want_ca = -1;
            pthread_mutex_unlock(&m);
            if (wc >= 0) {
                uint8_t cmd[11] = { 0x04, 0x00, 0x04, 0x00, 0x09, 0x00, 0x28, (uint8_t)(wc ? 0x01 : 0x02), 0x00, 0x00, 0x00 };
                send_hex(fd, cmd, sizeof cmd, "conversation awareness");
                logf_("set conversation awareness %s", wc ? "on" : "off");
            }
            if (wm) {
                if (wm == AP_MODE_OFF && !allowed_off) { /* newer firmware: Off must be allowed first */
                    send_hex(fd, ALLOW_OFF, sizeof ALLOW_OFF, "allow off");
                    allowed_off = 1;
                }
                uint8_t cmd[11] = { 0x04, 0x00, 0x04, 0x00, 0x09, 0x00, 0x0d, (uint8_t)wm, 0x00, 0x00, 0x00 };
                send_hex(fd, cmd, sizeof cmd, "mode");
                logf_("set noise control %s", ap_mode_name(wm));
            }
            if (!got_battery && ms_now() - t_open > 2500 && ms_now() - t_notify > 2500) { /* ask again */
                send_hex(fd, NOTIFY, sizeof NOTIFY, "notify (again)");
                t_notify = ms_now();
            }
            struct pollfd pf = { fd, POLLIN, 0 };
            int r = poll(&pf, 1, 200);
            if (r < 0 && errno != EINTR) break;
            if (r > 0) {
                if (pf.revents & (POLLHUP | POLLERR)) { logf_("channel closed"); break; }
                uint8_t buf[1024];
                ssize_t n = recv(fd, buf, sizeof buf, 0);
                if (n <= 0) { logf_("channel closed (%s)", n < 0 ? strerror(errno) : "eof"); break; }
                parse(buf, (size_t)n, fd, &got_battery);
            }
        }
        pthread_mutex_lock(&m);
        fd_live = -1;
        S.linked = 0;
        pthread_mutex_unlock(&m);
        close(fd);
        if (!stop_req) for (int i = 0; i < 30 && !stop_req; i++) usleep(100000);
    }
    pthread_mutex_lock(&m);
    S.running = 0;
    pthread_mutex_unlock(&m);
    return NULL;
}

/* Non-blocking: called every frame by the UI. If an old thread is still
 * winding down, nothing happens now and the next call starts the new one. */
void ap_start(const char *mac)
{
    pthread_mutex_lock(&m);
    if (S.running) {
        int same = !strcasecmp(S.mac, mac) && !stop_req;
        pthread_mutex_unlock(&m);
        if (!same) ap_stop();
        return;
    }
    memset(&S, 0, sizeof S);
    S.left = S.right = S.box = -1;
    S.ear1 = S.ear2 = AP_EAR_UNKNOWN;
    S.ca = -1;
    snprintf(S.mac, sizeof S.mac, "%s", mac);
    S.running = 1;
    stop_req = 0;
    want_mode = 0;
    want_ca = -1;
    pthread_mutex_unlock(&m);
    if (pthread_create(&thr, NULL, ap_thread, NULL) == 0) {
        pthread_detach(thr);
    } else {
        pthread_mutex_lock(&m);
        S.running = 0;
        pthread_mutex_unlock(&m);
    }
}

/* Non-blocking: asks the thread to finish (it clears S.running when done). */
void ap_stop(void)
{
    pthread_mutex_lock(&m);
    stop_req = 1;
    S.linked = 0;
    if (fd_live >= 0) shutdown(fd_live, SHUT_RDWR);
    pthread_mutex_unlock(&m);
}

void ap_get(ap_state *out)
{
    pthread_mutex_lock(&m);
    *out = S;
    pthread_mutex_unlock(&m);
}

void ap_set_mode(int mode)
{
    if (mode < AP_MODE_OFF || mode > AP_MODE_ADAPTIVE) return;
    pthread_mutex_lock(&m);
    want_mode = mode;
    S.mode = mode; /* shown at once; the AirPods confirm with a report */
    pthread_mutex_unlock(&m);
}

void ap_set_ca(int on)
{
    pthread_mutex_lock(&m);
    want_ca = on ? 1 : 0;
    S.ca = want_ca; /* shown at once; the AirPods confirm with a report */
    pthread_mutex_unlock(&m);
}

/* Wi-Fi / Bluetooth / clock control (see netctl.h). */
#define _GNU_SOURCE
#include "netctl.h"

#include <ctype.h>
#include <errno.h>
#include <glob.h>
#include <fcntl.h>
#include <math.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define POLICY_PATH "/etc/dbus-1/system.d/bluealsa.conf"

static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static nc_state S;
static char appdir[512];
static int fake; /* SDR_FAKE_NET=1: simulated data for testing the pages on a PC */
static pid_t pulse_pid;
static int quit_worker;
static pthread_t thr;
static int started;

#define QMAX 16
static struct { int what; char arg[64]; } q[QMAX];
static int qn;

static void logf_(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[netctl] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static void set_msg(const char *fmt, ...)
{
    char b[110];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&m);
    snprintf(S.msg, sizeof S.msg, "%s", b);
    S.msg_seq++;
    pthread_mutex_unlock(&m);
    logf_("msg: %s", b);
}

static void set_busy(const char *fmt, ...)
{
    pthread_mutex_lock(&m);
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(S.busy_msg, sizeof S.busy_msg, fmt, ap);
        va_end(ap);
        S.busy = 1;
    } else {
        S.busy = 0;
        S.busy_msg[0] = 0;
    }
    pthread_mutex_unlock(&m);
}

/* ---------------------------------------------------------------- running commands */

/* Starts argv with posix_spawn (vfork-style: the app's memory, including the
 * GPU / framebuffer mappings, is NOT copied, and the child never runs app code
 * between fork and exec). stdin = /dev/null, stdout+stderr = out_fd (or
 * inherited if -1), every other descriptor closed, SIGPIPE back to default,
 * LC_ALL=C, optional LD_LIBRARY_PATH and new session. Returns the pid or -1. */
/* extra: NULL-terminated "KEY=value" list replacing those variables (may be NULL) */
static pid_t spawn_env(char *const argv[], int out_fd, const char *ldpath, int new_session, const char *const *extra)
{
    extern char **environ;
    int n = 0, nx = 0;
    while (environ[n]) n++;
    while (extra && extra[nx]) nx++;
    char **envp = calloc((size_t)n + (size_t)nx + 3, sizeof *envp);
    if (!envp) return -1;
    char ld[700];
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (!strncmp(environ[i], "LC_ALL=", 7)) continue;
        if (ldpath && !strncmp(environ[i], "LD_LIBRARY_PATH=", 16)) continue;
        int skip = 0;
        for (int j = 0; j < nx && !skip; j++) {
            size_t kl = strcspn(extra[j], "=") + 1;
            if (!strncmp(environ[i], extra[j], kl)) skip = 1;
        }
        if (!skip) envp[k++] = environ[i];
    }
    envp[k++] = "LC_ALL=C";
    if (ldpath) {
        snprintf(ld, sizeof ld, "LD_LIBRARY_PATH=%s", ldpath);
        envp[k++] = ld;
    }
    for (int j = 0; j < nx; j++) envp[k++] = (char *)extra[j];
    envp[k] = NULL;

    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    if (out_fd >= 0) {
        posix_spawn_file_actions_adddup2(&fa, out_fd, 1);
        posix_spawn_file_actions_adddup2(&fa, out_fd, 2);
    }
    posix_spawn_file_actions_addclosefrom_np(&fa, 3); /* not the app's sockets / audio / GPU */
    posix_spawnattr_init(&at);
    sigset_t def;
    sigemptyset(&def);
    sigaddset(&def, SIGPIPE);
    posix_spawnattr_setsigdefault(&at, &def);
    short fl = POSIX_SPAWN_SETSIGDEF;
    if (new_session) fl |= POSIX_SPAWN_SETSID;
    posix_spawnattr_setflags(&at, fl);
    pid_t pid = -1;
    int r = posix_spawnp(&pid, argv[0], &fa, &at, argv, envp);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    free(envp);
    if (r != 0) {
        logf_("spawn %s: %s", argv[0], strerror(r));
        return -1;
    }
    return pid;
}

static pid_t spawn(char *const argv[], int out_fd, const char *ldpath, int new_session)
{
    return spawn_env(argv, out_fd, ldpath, new_session, NULL);
}

/* Runs argv (no shell), collects stdout+stderr into out, kills it after
 * timeout_s. Returns the exit status (or -1). */
static int run(char *const argv[], char *out, size_t cap, int timeout_s);
static int run_env(char *const argv[], char *out, size_t cap, int timeout_s, const char *const *extra);
static int run(char *const argv[], char *out, size_t cap, int timeout_s) { return run_env(argv, out, cap, timeout_s, NULL); }

/* Same, with extra "KEY=value" environment variables (may be NULL). */
static int run_env(char *const argv[], char *out, size_t cap, int timeout_s, const char *const *extra)
{
    int p[2];
    if (out && cap) out[0] = 0;
    if (pipe(p) != 0) return -1;
    logf_("run: %s %s %s", argv[0], argv[1] ? argv[1] : "", argv[1] && argv[2] ? argv[2] : "");
    pid_t pid = spawn_env(argv, p[1], NULL, 0, extra);
    close(p[1]);
    if (pid < 0) { close(p[0]); return -1; }
    size_t got = 0;
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    for (;;) {
        gettimeofday(&t1, NULL);
        long el = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000;
        long left = timeout_s * 1000L - el;
        if (left <= 0) { kill(pid, SIGKILL); break; }
        struct pollfd pf = { p[0], POLLIN, 0 };
        int r = poll(&pf, 1, (int)(left < 500 ? left : 500));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) continue;
        char buf[1024];
        ssize_t n = read(p[0], buf, sizeof buf);
        if (n <= 0) break;
        if (out && got + 1 < cap) {
            size_t c = (size_t)n < cap - 1 - got ? (size_t)n : cap - 1 - got;
            memcpy(out + got, buf, c);
            got += c;
            out[got] = 0;
        }
    }
    close(p[0]);
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

#define RUN(out, to, ...) run((char *const[]){ __VA_ARGS__, NULL }, out, sizeof out, to)

static int have_tool(const char *name)
{
    static const char *dirs[] = { "/usr/bin/", "/usr/sbin/", "/bin/", "/sbin/" };
    char p[128];
    for (unsigned i = 0; i < 4; i++) {
        snprintf(p, sizeof p, "%s%s", dirs[i], name);
        if (access(p, X_OK) == 0) return 1;
    }
    return 0;
}

static int valid_mac(const char *s)
{
    if (strlen(s) != 17) return 0;
    for (int i = 0; i < 17; i++) {
        if (i % 3 == 2) { if (s[i] != ':') return 0; }
        else if (!isxdigit((unsigned char)s[i])) return 0;
    }
    return 1;
}

/* Splits one line of `nmcli -t` output (fields separated by ':', literal ':' as "\:"). */
static int split_t(char *line, char **f, int max)
{
    int n = 0;
    char *w = line, *r = line;
    f[n++] = w;
    while (*r && n <= max) {
        if (r[0] == '\\' && r[1]) { *w++ = r[1]; r += 2; continue; }
        if (*r == ':') { *w++ = 0; r++; if (n < max) f[n++] = w; else break; continue; }
        *w++ = *r++;
    }
    *w = 0;
    return n;
}

/* ---------------------------------------------------------------- Wi-Fi */

static char ssid_cache_name[NC_MAX_WIFI][64], ssid_cache_val[NC_MAX_WIFI][64];
static int ssid_cache_n;
static int wifi_first_done;

static const char *ssid_of(const char *name)
{
    for (int i = 0; i < ssid_cache_n; i++)
        if (!strcmp(ssid_cache_name[i], name)) return ssid_cache_val[i];
    char out[256];
    RUN(out, 8, "nmcli", "-t", "-g", "802-11-wireless.ssid", "connection", "show", "id", (char *)name);
    char *nl = strchr(out, '\n');
    if (nl) *nl = 0;
    if (ssid_cache_n < NC_MAX_WIFI) {
        snprintf(ssid_cache_name[ssid_cache_n], 64, "%s", name);
        snprintf(ssid_cache_val[ssid_cache_n], 64, "%s", out[0] && !strstr(out, "Error") ? out : name);
        return ssid_cache_val[ssid_cache_n++];
    }
    return name;
}

static int cmp_wifi(const void *a, const void *b)
{
    const nc_wifi *x = a, *y = b;
    if (x->active != y->active) return y->active - x->active;
    if (x->signal != y->signal) return y->signal - x->signal;
    return strcasecmp(x->name, y->name);
}

static void wifi_refresh(int rescan)
{
    if (fake) return;
    char out[8192];
    nc_state t;
    pthread_mutex_lock(&m);
    t = S;
    pthread_mutex_unlock(&m);

    RUN(out, 8, "nmcli", "-t", "-f", "WIFI", "radio");
    t.wifi_on = strstr(out, "enabled") ? 1 : strstr(out, "disabled") ? 0 : -1;

    char *f[6];
    t.nwifi = 0;
    t.wifi_active[0] = 0;
    RUN(out, 8, "nmcli", "-t", "-f", "NAME,TYPE,DEVICE", "connection", "show");
    for (char *sv, *line = strtok_r(out, "\n", &sv); line && t.nwifi < NC_MAX_WIFI; line = strtok_r(NULL, "\n", &sv)) {
        if (split_t(line, f, 3) < 3) continue;
        if (strcmp(f[1], "802-11-wireless")) continue;
        nc_wifi *w = &t.wifi[t.nwifi++];
        memset(w, 0, sizeof *w);
        snprintf(w->name, sizeof w->name, "%s", f[0]);
        w->active = f[2][0] != 0;
        w->signal = -1;
        if (w->active) snprintf(t.wifi_active, sizeof t.wifi_active, "%s", w->name);
    }
    for (int i = 0; i < t.nwifi; i++) snprintf(t.wifi[i].ssid, 64, "%s", ssid_of(t.wifi[i].name));

    if (t.wifi_on == 1) {
        RUN(out, rescan ? 25 : 8, "nmcli", "-t", "-f", "SSID,SIGNAL", "device", "wifi", "list", "--rescan",
            rescan ? "yes" : "no");
        for (char *sv, *line = strtok_r(out, "\n", &sv); line; line = strtok_r(NULL, "\n", &sv)) {
            if (split_t(line, f, 2) < 2 || !f[0][0]) continue;
            int sig = atoi(f[1]);
            for (int i = 0; i < t.nwifi; i++)
                if (!strcmp(t.wifi[i].ssid, f[0]) && sig > t.wifi[i].signal) t.wifi[i].signal = sig;
        }
    }
    qsort(t.wifi, (size_t)t.nwifi, sizeof t.wifi[0], cmp_wifi);

    pthread_mutex_lock(&m);
    int was = S.wifi_active[0] != 0;
    S.wifi_on = t.wifi_on;
    S.nwifi = t.nwifi;
    memcpy(S.wifi, t.wifi, sizeof t.wifi);
    if (wifi_first_done && !was && t.wifi_active[0]) S.net_seq++; /* came back: reconnect the radio */
    snprintf(S.wifi_active, sizeof S.wifi_active, "%s", t.wifi_active);
    wifi_first_done = 1;
    pthread_mutex_unlock(&m);
}

static void wifi_power(int on)
{
    set_busy(on ? "Turning Wi-Fi on..." : "Turning Wi-Fi off...");
    if (fake) {
        sleep(1);
        pthread_mutex_lock(&m);
        S.wifi_on = on;
        if (!on) S.wifi_active[0] = 0;
        pthread_mutex_unlock(&m);
    } else {
        char out[512];
        RUN(out, 15, "nmcli", "radio", "wifi", on ? "on" : "off");
        if (on) { /* NetworkManager reconnects a saved network by itself */
            for (int i = 0; i < 10; i++) {
                sleep(2);
                wifi_refresh(0);
                pthread_mutex_lock(&m);
                int ok = S.wifi_active[0] != 0;
                pthread_mutex_unlock(&m);
                if (ok) break;
            }
        }
        wifi_refresh(0);
    }
    pthread_mutex_lock(&m);
    char act[64];
    snprintf(act, sizeof act, "%s", S.wifi_active);
    pthread_mutex_unlock(&m);
    if (on) set_msg(act[0] ? "Wi-Fi on - connected to %s" : "Wi-Fi on", act);
    else set_msg("Wi-Fi off");
}

static void wifi_connect(const char *name)
{
    set_busy("Connecting to %s...", name);
    int ok;
    if (fake) {
        sleep(2);
        pthread_mutex_lock(&m);
        for (int i = 0; i < S.nwifi; i++) S.wifi[i].active = !strcmp(S.wifi[i].name, name);
        snprintf(S.wifi_active, sizeof S.wifi_active, "%s", name);
        S.net_seq++;
        pthread_mutex_unlock(&m);
        ok = 1;
    } else {
        char out[1024];
        RUN(out, 45, "nmcli", "connection", "up", "id", (char *)name);
        ok = strstr(out, "successfully") != NULL;
        if (!ok) logf_("connect %s: %s", name, out);
        wifi_refresh(0);
        if (ok) {
            pthread_mutex_lock(&m);
            S.net_seq++;
            pthread_mutex_unlock(&m);
        }
    }
    if (ok) set_msg("Connected to %s", name);
    else set_msg("Could not connect to %s (out of range or wrong password?)", name);
}

/* ---------------------------------------------------------------- Bluetooth */

static int cmp_bt(const void *a, const void *b)
{
    const nc_bt *x = a, *y = b;
    if (x->connected != y->connected) return y->connected - x->connected;
    if (x->paired != y->paired) return y->paired - x->paired;
    if (x->audio != y->audio) return y->audio - x->audio;
    return strcasecmp(x->name, y->name);
}

/* Unnamed devices show their address (with '-') as the name. */
static int looks_unnamed(const char *name, const char *mac)
{
    if (!name[0]) return 1;
    char m2[18];
    snprintf(m2, sizeof m2, "%s", mac);
    for (char *p = m2; *p; p++) if (*p == ':') *p = '-';
    return !strcasecmp(name, m2);
}

static nc_bt *find_bt_locked(const char *mac);
static time_t coex_last;
static void bt_coex_report(const char *mac);

/* Returns 0 if bluetoothctl gave no usable answer (d is then left unchanged). */
static int bt_info(nc_bt *d)
{
    char out[4096];
    RUN(out, 6, "bluetoothctl", "info", d->mac);
    if (!strstr(out, "Paired: ")) return 0;
    d->paired = strstr(out, "Paired: yes") != NULL;
    d->connected = strstr(out, "Connected: yes") != NULL;
    d->audio = strstr(out, "Audio Sink") || strstr(out, "Icon: audio-headset") || strstr(out, "Icon: audio-headphones") ||
               strstr(out, "Icon: audio-card");
    d->airpods = strcasestr(out, "74ec2172-0bad-4d01-8f77-997b2be0722a") != NULL;
    /* "Battery Percentage: 0x50 (80)" - BlueZ Battery1, when the device reports it */
    d->battery = -1;
    char *bp = strstr(out, "Battery Percentage:");
    if (bp) {
        char *par = strchr(bp, '(');
        int v = par ? atoi(par + 1) : (int)strtol(bp + 19, NULL, 0);
        if (v >= 0 && v <= 100) d->battery = v;
    }
    char *n = strstr(out, "\n\tName: ");
    if (n) {
        n += 8;
        size_t l = strcspn(n, "\n");
        if (l >= sizeof d->name) l = sizeof d->name - 1;
        memcpy(d->name, n, l);
        d->name[l] = 0;
    }
    return 1;
}

static void update_audio_dev_locked(void)
{
    S.audio_mac[0] = S.audio_name[0] = 0;
    S.audio_airpods = 0;
    S.audio_battery = -1;
    if (!S.btaudio) return;
    for (int i = 0; i < S.nbt; i++)
        if (S.bt[i].connected && S.bt[i].audio) {
            snprintf(S.audio_mac, sizeof S.audio_mac, "%s", S.bt[i].mac);
            snprintf(S.audio_name, sizeof S.audio_name, "%s", S.bt[i].name);
            S.audio_airpods = S.bt[i].airpods;
            S.audio_battery = S.bt[i].battery;
            return;
        }
}

static void pulse_check(void);

static void bt_refresh(void)
{
    if (fake) {
        pthread_mutex_lock(&m);
        update_audio_dev_locked();
        pthread_mutex_unlock(&m);
        return;
    }
    pulse_check();
    char out[8192];
    nc_state t;
    pthread_mutex_lock(&m);
    t = S;
    pthread_mutex_unlock(&m);
    RUN(out, 6, "bluetoothctl", "show");
    t.bt_on = strstr(out, "Powered: yes") ? 1 : strstr(out, "Powered: no") ? 0 : -1;
    t.nbt = 0;
    RUN(out, 6, "bluetoothctl", "devices");
    for (char *sv, *line = strtok_r(out, "\n", &sv); line && t.nbt < NC_MAX_BT; line = strtok_r(NULL, "\n", &sv)) {
        if (strncmp(line, "Device ", 7)) continue;
        char mac[18];
        snprintf(mac, sizeof mac, "%.17s", line + 7);
        if (!valid_mac(mac)) continue;
        nc_bt *d = &t.bt[t.nbt];
        memset(d, 0, sizeof *d);
        snprintf(d->mac, sizeof d->mac, "%s", mac);
        snprintf(d->name, sizeof d->name, "%s", line + 7 + 17 + (line[24] == ' ' ? 1 : 0));
        t.nbt++;
    }
    /* info for each; the strtok above is finished, so out can be reused */
    int keep = 0;
    for (int i = 0; i < t.nbt; i++) {
        if (!bt_info(&t.bt[i])) { /* no answer this time: keep what we knew (don't drop the sound route) */
            pthread_mutex_lock(&m);
            nc_bt *old = find_bt_locked(t.bt[i].mac);
            if (old) t.bt[i] = *old;
            pthread_mutex_unlock(&m);
            logf_("info %s: no answer, keeping old state", t.bt[i].mac);
        }
        if (!t.bt[i].paired && looks_unnamed(t.bt[i].name, t.bt[i].mac)) continue; /* nameless strangers */
        t.bt[keep++] = t.bt[i];
    }
    t.nbt = keep;
    qsort(t.bt, (size_t)t.nbt, sizeof t.bt[0], cmp_bt);
    pthread_mutex_lock(&m);
    S.bt_on = t.bt_on;
    S.nbt = t.nbt;
    memcpy(S.bt, t.bt, sizeof t.bt);
    update_audio_dev_locked();
    char amac[18];
    snprintf(amac, sizeof amac, "%s", S.audio_mac);
    pthread_mutex_unlock(&m);
    /* keep the chip's coexistence informed while Bluetooth audio plays */
    if (amac[0] && time(NULL) - coex_last > 60) bt_coex_report(amac);
}

static void bt_power(int on)
{
    set_busy(on ? "Turning Bluetooth on..." : "Turning Bluetooth off...");
    if (fake) {
        sleep(1);
        pthread_mutex_lock(&m);
        S.bt_on = on;
        if (!on) for (int i = 0; i < S.nbt; i++) S.bt[i].connected = 0;
        update_audio_dev_locked();
        pthread_mutex_unlock(&m);
    } else {
        char out[512];
        if (on) RUN(out, 5, "rfkill", "unblock", "bluetooth");
        RUN(out, 10, "bluetoothctl", "power", on ? "on" : "off");
        sleep(1);
        bt_refresh();
    }
    set_msg(on ? "Bluetooth on" : "Bluetooth off");
}

static void bt_scan(void)
{
    pthread_mutex_lock(&m);
    S.scanning = 1;
    pthread_mutex_unlock(&m);
    set_busy("Scanning for Bluetooth devices (15 s)...");
    if (fake) {
        sleep(3);
        pthread_mutex_lock(&m);
        if (S.nbt < NC_MAX_BT && (S.nbt == 0 || !strstr(S.bt[S.nbt - 1].name, "AirPods"))) {
            nc_bt *d = &S.bt[S.nbt++];
            memset(d, 0, sizeof *d);
            snprintf(d->mac, sizeof d->mac, "AA:BB:CC:11:22:33");
            snprintf(d->name, sizeof d->name, "AirPods Pro");
            d->audio = 1;
            d->airpods = 1;
        }
        pthread_mutex_unlock(&m);
    } else {
        char out[4096];
        RUN(out, 5, "bluetoothctl", "power", "on");
        RUN(out, 22, "bluetoothctl", "--timeout", "15", "scan", "on");
        bt_refresh();
    }
    pthread_mutex_lock(&m);
    S.scanning = 0;
    int n = S.nbt;
    pthread_mutex_unlock(&m);
    set_msg("Scan finished - %d device%s", n, n == 1 ? "" : "s");
}

static int pulse_start(void);
static int pulse_bundle(void);

static nc_bt *find_bt_locked(const char *mac)
{
    for (int i = 0; i < S.nbt; i++)
        if (!strcasecmp(S.bt[i].mac, mac)) return &S.bt[i];
    return NULL;
}

/* ---- BlueZ over D-Bus (dbus-send). Pair / Connect report the exact error,
 * unlike commands piped into bluetoothctl. With no agent registered, BlueZ
 * pairs with the NoInputNoOutput capability ("just works"), which is what
 * headphones use. */

static void dev_path(const char *mac, char *out, size_t n)
{
    snprintf(out, n, "/org/bluez/hci0/dev_%s", mac);
    for (char *p = out; *p; p++) if (*p == ':') *p = '_';
}

/* Returns 1 on success; else 0 with the D-Bus error ("org.bluez.Error.X: text") in err. */
static int bluez_call(char *const argv[], int timeout_s, char *err, size_t errn)
{
    char out[2048];
    run(argv, out, sizeof out, timeout_s);
    char *e = strstr(out, "Error ");
    if (!e && strstr(out, "method return")) {
        if (err && errn) err[0] = 0;
        return 1;
    }
    if (err && errn) {
        snprintf(err, errn, "%s", e ? e + 6 : (out[0] ? out : "no answer"));
        char *nl = strchr(err, '\n');
        if (nl) *nl = 0;
    }
    logf_("bluez %s: %s", argv[6] ? argv[6] : "?", e ? e + 6 : out);
    return 0;
}

static int bluez_set_bool(const char *path, const char *iface, const char *prop, int v)
{
    char ifs[64], pr[64], val[32];
    snprintf(ifs, sizeof ifs, "string:%s", iface);
    snprintf(pr, sizeof pr, "string:%s", prop);
    snprintf(val, sizeof val, "variant:boolean:%s", v ? "true" : "false");
    return bluez_call((char *const[]){ "dbus-send", "--system", "--print-reply", "--reply-timeout=5000",
                                       "--dest=org.bluez", (char *)path, "org.freedesktop.DBus.Properties.Set",
                                       ifs, pr, val, NULL },
                      8, NULL, 0);
}

/* A short, useful reason for a failed Pair / Connect. */
static const char *bt_reason(const char *err)
{
    if (strstr(err, "Authentication")) return "it refused - hold the case button until the light flashes white, then try again";
    if (strstr(err, "Page Timeout") || strstr(err, "ConnectionAttemptFailed") || strstr(err, "Host is down") ||
        strstr(err, "NoReply") || strstr(err, "no answer"))
        return "no answer - open the case next to the device (light flashing white) and try again";
    if (strstr(err, "DoesNotExist") || strstr(err, "UnknownObject")) return "not found any more - scan again";
    if (strstr(err, "InProgress")) return "busy - wait a moment and try again";
    if (strstr(err, "profile-unavailable")) return "no audio service (Bluetooth audio not running)";
    return err;
}

#define SDR_PULSE_SERVER "unix:/tmp/sdr-pulse/native"

/* Firmwares without PulseAudio (RG35XX H: only the client libraries) use a bundled copy
 * (Ubuntu 22.04's, as the Spotify app has): the app's own pulse/ folder, else Spotify's.
 * Returns the bundle folder, or NULL when the system's /usr/bin/pulseaudio is used. */
static const char *pulse_own_dir(void)
{
    static char d[600];
    if (access("/usr/bin/pulseaudio", X_OK) == 0) return NULL;
    const char *cand[] = { "%s/pulse", "%s/../Spotify/pulse" };
    for (int i = 0; i < 2; i++) {
        char p[700];
        snprintf(d, sizeof d, cand[i], appdir);
        snprintf(p, sizeof p, "%s/bin/pulseaudio", d);
        if (access(p, F_OK) == 0) {
            chmod(p, 0755);
            snprintf(p, sizeof p, "%s/bin/pactl", d);
            chmod(p, 0755);
            snprintf(p, sizeof p, "%s/pactl", d);
            chmod(p, 0755);
            return d;
        }
    }
    return NULL;
}

/* pactl: the system's, or the bundle's wrapper script (sets its library path) */
static char *pactl_exe(void)
{
    static char p[700];
    if (access("/usr/bin/pactl", X_OK) == 0) return "pactl";
    const char *d = pulse_own_dir();
    if (!d) return "pactl";
    snprintf(p, sizeof p, "%s/pactl", d);
    return p;
}

static void bt_sink_name(const char *mac, char *out, size_t n)
{
    snprintf(out, n, "bluez_sink.%s.a2dp_sink", mac);
    for (char *p = out + 11; *p && p < out + 28; p++) if (*p == ':') *p = '_';
}

/* ---- one volume for speaker and headphones ----
 * On Bluetooth the app's VOL is the headphones' own volume: PulseAudio passes the
 * sink volume to AirPods & co. as AVRCP absolute volume, and a stem swipe on the
 * AirPods changes the sink volume, which "pactl subscribe" reports at once. The
 * app then shows and saves that as VOL, so the handheld and the headphones always
 * agree, whichever one you use to change it. */
static pthread_mutex_t hp_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hp_cv = PTHREAD_COND_INITIALIZER;
static char hp_sink[64];      /* sink of the current Bluetooth output ("" = speaker) */
static int hp_want = 100;     /* the app's volume (what the headphones should have) */
static int hp_vol = -1;       /* last volume read from the sink */
static int hp_from_hp = -1;   /* volume changed on the headphones, for the app (-1 none) */
static unsigned hp_from_seq;
static int hp_set_target = -1;
static int hp_set_val = -1;   /* last value we set ourselves, and when */
static struct timespec hp_set_ts;
static int hp_started;

static long hp_ms_since(const struct timespec *t)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - t->tv_sec) * 1000L + (now.tv_nsec - t->tv_nsec) / 1000000L;
}

static int hp_read(const char *sink)
{
    char out[1024];
    if (RUN(out, 5, pactl_exe(), "-s", SDR_PULSE_SERVER, "get-sink-volume", (char *)sink) != 0) return -1;
    char *pc = strchr(out, '%'); /* "Volume: front-left: 45875 /  70% / ..." */
    if (!pc) return -1;
    char *s = pc;
    while (s > out && s[-1] >= '0' && s[-1] <= '9') s--;
    return atoi(s);
}

static void hp_check(void)
{
    char sink[64];
    pthread_mutex_lock(&hp_m);
    snprintf(sink, sizeof sink, "%s", hp_sink);
    pthread_mutex_unlock(&hp_m);
    if (!sink[0]) return;
    int v = hp_read(sink);
    if (v < 0) return;
    int snap_to = -1;
    pthread_mutex_lock(&hp_m);
    if (strcmp(sink, hp_sink)) { pthread_mutex_unlock(&hp_m); return; }
    if (hp_vol < 0) {
        hp_vol = v;
    } else if (v != hp_vol) {
        int ours = hp_set_val >= 0 && hp_ms_since(&hp_set_ts) < 2500 && abs(v - hp_set_val) <= 2;
        if (!ours) {
            /* changed on the headphones: AirPods move 8/127 (~6.3 %) per stem swipe.
             * Count the swipes and move in the app's 5 % steps. */
            int d = v - hp_vol;
            int steps = (abs(d) * 10 + 31) / 63;
            if (steps < 1) steps = 1;
            int base = (hp_want + 2) / 5 * 5;
            snap_to = base + (d > 0 ? 5 : -5) * steps;
            if (snap_to < 0) snap_to = 0;
            if (snap_to > 100) snap_to = 100;
            logf_("headphone volume changed on the headphones %d%% -> %d%%: VOL %d", hp_vol, v, snap_to);
            hp_want = snap_to;
            hp_from_hp = snap_to;
            hp_from_seq++;
            if (snap_to != v) { /* the headphones follow the 5 % step */
                hp_set_target = snap_to;
                pthread_cond_signal(&hp_cv);
            }
        }
        hp_vol = v;
    }
    pthread_mutex_unlock(&hp_m);
}

static void *hp_watch_thread(void *u)
{
    (void)u;
    for (;;) {
        if (!nc_pulse_server()) { sleep(2); continue; }
        hp_check();
        int fd[2];
        if (pipe(fd)) { sleep(2); continue; }
        char *argv[] = { pactl_exe(), "-s", SDR_PULSE_SERVER, "subscribe", NULL };
        pid_t pid = spawn(argv, fd[1], NULL, 0);
        close(fd[1]);
        if (pid < 0) { close(fd[0]); sleep(2); continue; }
        FILE *f = fdopen(fd[0], "r");
        char l[256];
        while (f && fgets(l, sizeof l, f))
            if (strstr(l, "'change' on sink #") || strstr(l, "'new' on sink #")) hp_check();
        if (f) fclose(f); else close(fd[0]);
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
        sleep(1); /* PulseAudio went away / restarted */
    }
    return NULL;
}

/* applies the newest wanted volume (key repeat never blocks the UI) */
static void *hp_set_thread(void *u)
{
    (void)u;
    for (;;) {
        pthread_mutex_lock(&hp_m);
        while (hp_set_target < 0) pthread_cond_wait(&hp_cv, &hp_m);
        int v = hp_set_target;
        hp_set_target = -1;
        char sink[64];
        snprintf(sink, sizeof sink, "%s", hp_sink);
        hp_set_val = v;
        clock_gettime(CLOCK_MONOTONIC, &hp_set_ts);
        pthread_mutex_unlock(&hp_m);
        if (!sink[0]) continue;
        char pct[16], out[512];
        snprintf(pct, sizeof pct, "%d%%", v);
        RUN(out, 5, pactl_exe(), "-s", SDR_PULSE_SERVER, "set-sink-volume", sink, pct);
    }
    return NULL;
}

static void hp_threads(void)
{
    if (hp_started || fake) return;
    hp_started = 1;
    pthread_t t;
    if (pthread_create(&t, NULL, hp_watch_thread, NULL) == 0) pthread_detach(t);
    if (pthread_create(&t, NULL, hp_set_thread, NULL) == 0) pthread_detach(t);
}

void nc_hp_route(const char *mac)
{
    pthread_mutex_lock(&hp_m);
    char sink[64] = "";
    if (mac && mac[0]) bt_sink_name(mac, sink, sizeof sink);
    if (strcmp(sink, hp_sink)) {
        snprintf(hp_sink, sizeof hp_sink, "%s", sink);
        hp_vol = -1;
        if (sink[0]) { /* new headphones: they take the app's volume */
            hp_set_target = hp_want;
            pthread_cond_signal(&hp_cv);
        }
    }
    pthread_mutex_unlock(&hp_m);
    if (sink[0]) hp_threads();
}

void nc_hp_volume_set(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    pthread_mutex_lock(&hp_m);
    hp_want = pct;
    if (hp_sink[0]) {
        hp_set_target = pct;
        pthread_cond_signal(&hp_cv);
    }
    pthread_mutex_unlock(&hp_m);
}

int nc_hp_volume_changed(unsigned *seq)
{
    pthread_mutex_lock(&hp_m);
    int v = -1;
    if (hp_from_seq != *seq) { *seq = hp_from_seq; v = hp_from_hp; }
    pthread_mutex_unlock(&hp_m);
    return v;
}

/* The Bluetooth sink's own volume follows the headphones (often low right after
 * connecting): give it the app's volume. */
static void bt_volume_max(const char *mac)
{
    char sink[64], out[1024], pct[16];
    bt_sink_name(mac, sink, sizeof sink);
    pthread_mutex_lock(&hp_m);
    int v = hp_want;
    hp_set_val = v;
    clock_gettime(CLOCK_MONOTONIC, &hp_set_ts);
    pthread_mutex_unlock(&hp_m);
    snprintf(pct, sizeof pct, "%d%%", v);
    RUN(out, 5, pactl_exe(), "-s", SDR_PULSE_SERVER, "set-sink-volume", sink, pct);
    logf_("bt volume %s set to %d%% (app volume) %s", sink, v, out[0] ? out : "OK");
}

/* Realtek Wi-Fi/Bluetooth coexistence: the RTL8821CS shares one antenna, and its
 * Wi-Fi side only reserves airtime for Bluetooth audio if it knows A2DP is
 * streaming. Realtek's own Linux Bluetooth driver reports that (rtk_coex, vendor
 * command 0xfc19); the stock firmware's rtk_hciattach setup doesn't, so the chip
 * shows "Profiles = None" while audio plays. Report it ourselves: one connection,
 * its ACL handle, profile bitmap A2DP (bit 2), status A2DP busy (bit 2).
 * Verified on the device: the chip then shows "BT status busy, Profiles A2DP". */
static time_t coex_last;

static void bt_coex_report(const char *mac)
{
    char out[2048];
    RUN(out, 5, "hcitool", "con");
    int handle = -1;
    for (char *sv, *line = strtok_r(out, "\n", &sv); line; line = strtok_r(NULL, "\n", &sv))
        if (strcasestr(line, mac) && strstr(line, "ACL")) {
            char *h = strstr(line, "handle ");
            if (h) handle = atoi(h + 7);
        }
    if (handle < 0) { logf_("coex: no ACL handle for %s", mac); return; }
    char hl[8], hh[8], res[1024];
    snprintf(hl, sizeof hl, "%02x", handle & 255);
    snprintf(hh, sizeof hh, "%02x", (handle >> 8) & 255);
    RUN(res, 5, "hcitool", "cmd", "0x3f", "0x0019", "01", hl, hh, "04", "04");
    coex_last = time(NULL);
    /* what the Wi-Fi side thinks now (read directly, no shell) */
    char cx[600] = "";
    glob_t g;
    if (glob("/proc/net/rtl*/wlan0/btcoex", 0, NULL, &g) == 0 && g.gl_pathc) {
        FILE *f = fopen(g.gl_pathv[0], "r");
        char line[256];
        while (f && fgets(line, sizeof line, f))
            if (strstr(line, "BT status") || strstr(line, "Profiles") || strstr(line, "TDMA")) {
                char *nl = strchr(line, '\n');
                if (nl) *nl = 0;
                char *s = line;
                while (*s == ' ') s++;
                strncat(cx, s, sizeof cx - strlen(cx) - 3);
                strncat(cx, "; ", sizeof cx - strlen(cx) - 1);
            }
        if (f) fclose(f);
    }
    globfree(&g);
    logf_("coex: A2DP report for handle %d -> %s | %s", handle, strstr(res, "02 19 FC 00") ? "OK" : "no ack", cx);
}

/* Does our PulseAudio have an output (A2DP sink) for this device? It only exists
 * when the audio profile is connected *while that PulseAudio runs*. */
static int bt_sink_exists(const char *mac)
{
    char sink[64], out[4096];
    bt_sink_name(mac, sink, sizeof sink);
    RUN(out, 5, pactl_exe(), "-s", SDR_PULSE_SERVER, "list", "short", "sinks");
    return strstr(out, sink) != NULL;
}

static int wait_pcm(const char *mac, int secs)
{
    for (int i = 0; i < secs * 2; i++) {
        if (bt_sink_exists(mac)) return 1;
        usleep(500000);
    }
    return 0;
}

/* Makes sure a connected audio device has its audio (A2DP) part connected to
 * bluealsa. Headphones that reconnected by themselves before bluealsa started
 * (e.g. at boot) are connected without audio: then connect the A2DP profile,
 * and if that doesn't help, disconnect and connect again. */
static int bt_audio_ensure(const char *mac, const char *name)
{
    if (wait_pcm(mac, 2)) return 1;
    char path[64], err[160];
    dev_path(mac, path, sizeof path);
    set_busy("Connecting %s audio...", name);
    logf_("audio stream missing for %s: connecting the A2DP profile", mac);
    bluez_call((char *const[]){ "dbus-send", "--system", "--print-reply", "--reply-timeout=20000", "--dest=org.bluez",
                                path, "org.bluez.Device1.ConnectProfile",
                                "string:0000110b-0000-1000-8000-00805f9b34fb", NULL },
               25, err, sizeof err);
    if (wait_pcm(mac, 6)) { logf_("audio stream ready (profile connect)"); return 1; }
    logf_("still no audio stream: reconnecting %s", mac);
    set_busy("Reconnecting %s for audio...", name);
    bluez_call((char *const[]){ "dbus-send", "--system", "--print-reply", "--reply-timeout=15000", "--dest=org.bluez",
                                path, "org.bluez.Device1.Disconnect", NULL },
               20, err, sizeof err);
    sleep(3);
    bluez_call((char *const[]){ "dbus-send", "--system", "--print-reply", "--reply-timeout=30000", "--dest=org.bluez",
                                path, "org.bluez.Device1.Connect", NULL },
               35, err, sizeof err);
    int ok = wait_pcm(mac, 8);
    logf_("audio stream %s after reconnect", ok ? "ready" : "STILL MISSING");
    return ok;
}

/* Pairs a new device and trusts it. *why gets a reason on failure. */
static int bt_pair(const char *mac, const char *name, const char **why)
{
    static char errbuf[160];
    char path[64], out[4096];
    dev_path(mac, path, sizeof path);
    /* make sure it's freshly seen (it must still be in pairing mode) */
    set_busy("Looking for %s (8 s)...", name);
    RUN(out, 6, "bluetoothctl", "power", "on");
    RUN(out, 14, "bluetoothctl", "--timeout", "8", "scan", "on");
    bluez_set_bool("/org/bluez/hci0", "org.bluez.Adapter1", "Pairable", 1);
    set_busy("Pairing with %s...", name);
    int ok = bluez_call((char *const[]){ "dbus-send", "--system", "--print-reply", "--reply-timeout=45000",
                                         "--dest=org.bluez", path, "org.bluez.Device1.Pair", NULL },
                        50, errbuf, sizeof errbuf);
    if (!ok && strstr(errbuf, "AlreadyExists")) ok = 1; /* paired already */
    logf_("pair %s: %s", mac, ok ? "OK" : errbuf);
    if (!ok) {
        *why = bt_reason(errbuf);
        return 0;
    }
    bluez_set_bool(path, "org.bluez.Device1", "Trusted", 1); /* reconnects without asking */
    return 1;
}

static int bt_connect_dev(const char *mac, const char *name, int quiet, const char **why)
{
    static char errbuf[160];
    char path[64];
    dev_path(mac, path, sizeof path);
    if (!quiet) set_busy("Connecting to %s...", name);
    for (int attempt = 0; attempt < 2; attempt++) {
        if (bluez_call((char *const[]){ "dbus-send", "--system", "--print-reply", "--reply-timeout=30000",
                                        "--dest=org.bluez", path, "org.bluez.Device1.Connect", NULL },
                       35, errbuf, sizeof errbuf)) {
            logf_("connect %s: OK", mac);
            return 1;
        }
        logf_("connect %s (try %d): %s", mac, attempt + 1, errbuf);
        if (strstr(errbuf, "AlreadyConnected")) return 1;
        sleep(2);
    }
    if (why) *why = bt_reason(errbuf);
    nc_bt d;
    memset(&d, 0, sizeof d);
    snprintf(d.mac, sizeof d.mac, "%s", mac);
    bt_info(&d);
    return d.connected;
}

static void bt_tap(const char *mac)
{
    if (!valid_mac(mac)) return;
    nc_bt d;
    pthread_mutex_lock(&m);
    nc_bt *p = find_bt_locked(mac);
    if (p) d = *p;
    pthread_mutex_unlock(&m);
    if (!p) return;
    if (fake) {
        set_busy(d.connected ? "Disconnecting %s..." : d.paired ? "Connecting to %s..." : "Pairing with %s...", d.name);
        sleep(2);
        pthread_mutex_lock(&m);
        p = find_bt_locked(mac);
        if (p) {
            if (p->connected) p->connected = 0;
            else { p->paired = 1; p->connected = 1; S.btaudio = 1; }
        }
        update_audio_dev_locked();
        pthread_mutex_unlock(&m);
        set_msg(d.connected ? "%s disconnected" : "%s connected", d.name);
        return;
    }
    if (d.connected) {
        set_busy("Disconnecting %s...", d.name);
        char out[1024];
        RUN(out, 15, "bluetoothctl", "disconnect", (char *)mac);
        bt_refresh();
        set_msg("%s disconnected", d.name);
        return;
    }
    if (d.audio && !pulse_start()) return; /* message already shown */
    const char *why = "";
    if (!d.paired && !bt_pair(mac, d.name, &why)) {
        bt_refresh();
        set_msg("Pairing failed: %s", why);
        return;
    }
    int ok = bt_connect_dev(mac, d.name, 0, &why);
    int audio_ok = 1;
    if (ok && d.audio) {
        audio_ok = bt_audio_ensure(mac, d.name);
        if (audio_ok) { bt_volume_max(mac); bt_coex_report(mac); }
    }
    bt_refresh();
    if (ok && audio_ok) set_msg(d.audio ? "%.30s connected - radio sound goes there" : "%.30s connected", d.name);
    else if (ok) set_msg("%.30s connected, but its audio didn't start - try A again", d.name);
    else set_msg("Paired, but connecting failed: %s", why);
}

static void bt_remove(const char *mac)
{
    if (!valid_mac(mac)) return;
    char name[48] = "";
    pthread_mutex_lock(&m);
    nc_bt *p = find_bt_locked(mac);
    if (p) snprintf(name, sizeof name, "%s", p->name);
    pthread_mutex_unlock(&m);
    set_busy("Forgetting %s...", name);
    if (fake) {
        pthread_mutex_lock(&m);
        for (int i = 0; i < S.nbt; i++)
            if (!strcasecmp(S.bt[i].mac, mac)) { memmove(&S.bt[i], &S.bt[i + 1], sizeof S.bt[0] * (size_t)(S.nbt - i - 1)); S.nbt--; break; }
        update_audio_dev_locked();
        pthread_mutex_unlock(&m);
    } else {
        char out[1024];
        RUN(out, 10, "bluetoothctl", "remove", (char *)mac);
        bt_refresh();
    }
    set_msg("%s forgotten", name[0] ? name : mac);
}

static void bt_autoconnect(const char *mac)
{
    if (fake || !valid_mac(mac)) return;
    bt_refresh();
    pthread_mutex_lock(&m);
    int on = S.bt_on == 1;
    nc_bt *p = find_bt_locked(mac);
    nc_bt d;
    if (p) d = *p;
    pthread_mutex_unlock(&m);
    if (!on || !p || !d.paired) return;
    if (!pulse_start()) return;
    /* already connected (it reconnected by itself, before bluealsa ran) -> just fix its audio */
    if (d.connected || bt_connect_dev(mac, d.name, 1, NULL)) {
        if (!bt_audio_ensure(mac, d.name)) { logf_("autoconnect %s: no audio stream", mac); return; }
        bt_volume_max(mac);
        bt_coex_report(mac);
        bt_refresh();
        set_msg("%.30s connected - radio sound goes there", d.name);
    } else {
        logf_("autoconnect %s: not reachable", mac);
    }
}

/* A connected audio device without a working sound route: start bluealsa and
 * repair its audio stream (requested by the app, at most every 30 s). */
static void bt_audio_job(const char *mac)
{
    if (fake || !valid_mac(mac)) return;
    char name[48] = "headphones";
    pthread_mutex_lock(&m);
    nc_bt *p = find_bt_locked(mac);
    if (p) snprintf(name, sizeof name, "%s", p->name);
    pthread_mutex_unlock(&m);
    if (!pulse_start()) return;
    if (bt_audio_ensure(mac, name)) {
        bt_volume_max(mac);
        bt_coex_report(mac);
        bt_refresh();
        set_msg("%.30s - radio sound goes there", name);
    } else {
        bt_refresh();
        logf_("audio repair for %s failed", mac);
    }
}

/* ---------------------------------------------------------------- Bluetooth audio (PulseAudio)
 *
 * The stock firmware's PulseAudio has no Bluetooth module, so the app brings
 * one in pulse-bt/ (Ubuntu 22.04 pulseaudio-module-bluetooth + libsbc,
 * libbluetooth, gstreamer core). A private PulseAudio with only the Bluetooth
 * modules runs while the app runs (the speaker stays on SDL/ALSA as before);
 * the app plays to its "bluez_sink.<MAC>.a2dp_sink" through libpulse-simple.
 * (bluez-alsa, used before, streamed but stayed silent on the AirPods; this
 * path was verified on the device with the AirpodsTest app on 2026-11-15.) */

#define PULSE_DIR "/tmp/sdr-pulse"
#define PULSE_SOCK PULSE_DIR "/native"
#define PULSE_SERVER "unix:" PULSE_SOCK

static int pulse_bundle(void)
{
    char p[640];
    snprintf(p, sizeof p, "%s/pulse-bt/module-bluez5-discover.so", appdir);
    return access(p, R_OK) == 0;
}

static int pulse_running(void)
{
    if (pulse_pid <= 0) return 0;
    if (waitpid(pulse_pid, NULL, WNOHANG) == pulse_pid) { pulse_pid = 0; return 0; }
    return 1;
}

static void pulse_check(void)
{
    int alive = pulse_running() && access(PULSE_SOCK, F_OK) == 0;
    pthread_mutex_lock(&m);
    S.btaudio = alive;
    pthread_mutex_unlock(&m);
}

/* waits for the socket of our (starting) PulseAudio */
static int pulse_wait(int secs)
{
    for (int i = 0; i < secs * 10 && pulse_running(); i++) {
        if (access(PULSE_SOCK, F_OK) == 0) return 1;
        usleep(100000);
    }
    return 0;
}

static int pulse_start(void)
{
    pulse_check();
    if (S.btaudio) return 1;
    if (fake) return 1;
    if (pulse_running()) { /* still starting: never start a second one */
        set_busy("Starting Bluetooth audio...");
        if (pulse_wait(30)) { pulse_check(); return 1; }
        kill(pulse_pid, SIGKILL);
        waitpid(pulse_pid, NULL, 0);
        pulse_pid = 0;
    }
    if (!pulse_bundle()) {
        set_msg("Bluetooth audio files missing (pulse-bt folder) - sound stays on the speaker");
        return 0;
    }
    char exe[700] = "/usr/bin/pulseaudio";
    const char *own = pulse_own_dir(); /* no system PulseAudio (RG35XX H): the bundled one */
    if (own) snprintf(exe, sizeof exe, "%s/bin/pulseaudio", own);
    else if (access(exe, X_OK) != 0) {
        set_msg("PulseAudio is missing (no pulse folder) - sound stays on the speaker");
        return 0;
    }
    if (own) logf_("no system PulseAudio: using the bundled one in %s", own);
    set_busy("Starting Bluetooth audio...");
    mkdir("/tmp/sdr-home", 0700);
    mkdir(PULSE_DIR, 0700);
    unlink(PULSE_SOCK);
    char pa[600], logopt[700], dl[1400], sysmod[700] = "", ldp[2200];
    snprintf(pa, sizeof pa, "%s/sdr.pa", PULSE_DIR);
    FILE *f = fopen(pa, "w");
    if (!f) return 0;
    /* no speaker sink here: the speaker is played by the app itself (SDL) */
    fprintf(f, ".nofail\nload-module module-bluetooth-policy\nload-module module-bluetooth-discover\n.fail\n"
               "load-module module-native-protocol-unix auth-anonymous=1 socket=" PULSE_SOCK "\n"
               "load-module module-always-sink\n");
    fclose(f);
    if (own) snprintf(sysmod, sizeof sysmod, "%s/modules", own);
    else {
        glob_t g;
        if (glob("/usr/lib/pulse-*/modules/module-alsa-sink.so", 0, NULL, &g) == 0) {
            if (g.gl_pathc) snprintf(sysmod, sizeof sysmod, "%s", g.gl_pathv[0]);
            globfree(&g);
        }
        char *sl = strrchr(sysmod, '/');
        if (sl) *sl = 0;
    }
    snprintf(logopt, sizeof logopt, "--log-target=file:%s/pulse.log", appdir);
    snprintf(dl, sizeof dl, "--dl-search-path=%s/pulse-bt:%s", appdir, sysmod);
    if (own) snprintf(ldp, sizeof ldp, "%s/lib:%s/modules:%s/pulse-bt", own, own, appdir);
    else snprintf(ldp, sizeof ldp, "%s/pulse-bt", appdir);
    static const char *extra[] = { "HOME=/tmp/sdr-home", "XDG_RUNTIME_DIR=" PULSE_DIR,
                                   /* GStreamer is only for LDAC / aptX: skip its slow plugin scan */
                                   "GST_PLUGIN_SYSTEM_PATH_1_0=/tmp/sdr-home/none", "GST_PLUGIN_PATH_1_0=/tmp/sdr-home/none",
                                   "GST_REGISTRY_FORK=no", NULL };
    pid_t pid = spawn_env((char *const[]){ exe, "-n", "-F", pa, "--exit-idle-time=-1", "--daemonize=no",
                                           "--use-pid-file=no", "--log-level=info", logopt, dl, NULL },
                          -1, ldp, 1, extra);
    if (pid < 0) { set_msg("Could not start Bluetooth audio"); return 0; }
    pulse_pid = pid;
    logf_("PulseAudio (Bluetooth) starting, pid %d", (int)pid);
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    if (pulse_wait(30)) {
        gettimeofday(&t1, NULL);
        logf_("PulseAudio ready after %ld ms", (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000);
        pulse_check();
        sleep(1); /* let BlueZ register the audio endpoints */
        return 1;
    }
    if (pulse_pid > 0) { kill(pulse_pid, SIGKILL); waitpid(pulse_pid, NULL, 0); pulse_pid = 0; }
    pulse_check();
    set_msg("Bluetooth audio did not start (see pulse.log)");
    return 0;
}

static void pulse_stop(void)
{
    if (pulse_pid > 0) {
        kill(pulse_pid, SIGTERM);
        for (int i = 0; i < 20 && waitpid(pulse_pid, NULL, WNOHANG) == 0; i++) usleep(100000);
        kill(pulse_pid, SIGKILL);
        waitpid(pulse_pid, NULL, WNOHANG);
        pulse_pid = 0;
    }
    pthread_mutex_lock(&m);
    S.btaudio = 0;
    S.audio_mac[0] = S.audio_name[0] = 0;
    pthread_mutex_unlock(&m);
}

static void btaudio_remove(void)
{
    set_busy("Stopping Bluetooth audio...");
    pulse_stop();
    set_msg("Bluetooth audio stopped");
}

int nc_tz_offset(const char *tz, long *offset)
{
    if (!tz || !tz[0] || strlen(tz) > 60 || strstr(tz, "..")) return -1;
    for (const char *p = tz; *p; p++)
        if (!isalnum((unsigned char)*p) && !strchr("/_+-", *p)) return -1;
    char env[80], out[64];
    snprintf(env, sizeof env, "TZ=:%s", tz);
    const char *extra[] = { env, NULL };
    if (run_env((char *const[]){ "date", "+%z", NULL }, out, sizeof out, 3, extra) != 0) return -1;
    /* "+0100" / "-0500" / "+0545" */
    if ((out[0] != '+' && out[0] != '-') || !isdigit((unsigned char)out[1])) return -1;
    int v = atoi(out + 1);
    long s = (v / 100) * 3600L + (v % 100) * 60L;
    *offset = out[0] == '-' ? -s : s;
    return 0;
}

const char *nc_pulse_server(void)
{
    if (fake) return NULL;
    return pulse_running() && access(PULSE_SOCK, F_OK) == 0 ? PULSE_SERVER : NULL;
}

/* ---------------------------------------------------------------- clock */

int nc_set_clock(time_t utc)
{
    /* called on the UI thread: only the (instant) clock change, no hwclock here */
#ifndef RG35XX
    (void)utc;
    return -1; /* PC build: never change the PC's clock */
#endif
    struct timespec ts = { utc, 0 };
    logf_("setting device clock (fallback)");
    fsync(2);
    if (clock_settime(CLOCK_REALTIME, &ts) != 0) {
        logf_("clock_settime: %s", strerror(errno));
        return -1;
    }
    logf_("device clock set");
    return 0;
}

/* SNTP: returns 1 and the UTC time (with fraction) from one server. */
static int sntp(const char *host, double *out)
{
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host, "123", &hints, &res) != 0) return 0;
    int s = socket(res->ai_family, SOCK_DGRAM, 0);
    if (s < 0) { freeaddrinfo(res); return 0; }
    unsigned char pkt[48] = { 0x23 }; /* LI 0, version 4, mode 3 (client) */
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    int ok = 0;
    if (sendto(s, pkt, sizeof pkt, 0, res->ai_addr, res->ai_addrlen) == (ssize_t)sizeof pkt) {
        struct pollfd pf = { s, POLLIN, 0 };
        if (poll(&pf, 1, 3000) > 0 && recv(s, pkt, sizeof pkt, 0) == (ssize_t)sizeof pkt && (pkt[0] & 7) == 4) {
            gettimeofday(&t1, NULL);
            unsigned long sec = ((unsigned long)pkt[40] << 24) | (pkt[41] << 16) | (pkt[42] << 8) | pkt[43];
            unsigned long fr = ((unsigned long)pkt[44] << 24) | (pkt[45] << 16) | (pkt[46] << 8) | pkt[47];
            double rtt = (t1.tv_sec - t0.tv_sec) + (t1.tv_usec - t0.tv_usec) / 1e6;
            if (sec > 2208988800UL) {
                *out = (double)(sec - 2208988800UL) + fr / 4294967296.0 + rtt / 2;
                ok = 1;
            }
        }
    }
    close(s);
    freeaddrinfo(res);
    return ok;
}

/* Asks NTP for the time and records how far the device clock is off (the app's
 * clock shows NTP time from then on); set_clock = also correct the device clock. */
static void time_sync(int set_clock)
{
    static const char *servers[] = { "time.google.com", "time.cloudflare.com", "pool.ntp.org" };
    double t = 0;
    int ok = 0;
    unsigned used = 0;
    for (int attempt = 0; attempt < 3 && !ok; attempt++) { /* Wi-Fi may still be coming up */
        for (used = 0; used < 3 && !ok; used++) ok = sntp(servers[used], &t);
        if (!ok) sleep(3);
    }
    if (!ok) { logf_("time sync: no NTP answer"); return; }
    used--;
    struct timeval now;
    gettimeofday(&now, NULL);
    double diff = t - (now.tv_sec + now.tv_usec / 1e6);
    logf_("time sync: %s says the device clock is off by %+.2f s", servers[used], diff);
    pthread_mutex_lock(&m);
    S.ntp_ok = 1;
    S.ntp_offset = diff;
    snprintf(S.ntp_server, sizeof S.ntp_server, "%s", servers[used]);
    pthread_mutex_unlock(&m);
#ifndef RG35XX
    set_clock = 0; /* PC build: report only, never change the PC's clock */
#endif
    if (!set_clock) return;
    if (fabs(diff) > 0.5) {
        struct timespec ts;
        ts.tv_sec = (time_t)t;
        ts.tv_nsec = (long)((t - floor(t)) * 1e9);
        logf_("time sync: setting device clock");
        fsync(2);
        if (clock_settime(CLOCK_REALTIME, &ts) != 0) {
            logf_("time sync: clock_settime: %s", strerror(errno));
            return;
        }
        pthread_mutex_lock(&m);
        S.ntp_offset = 0; /* the device clock is NTP time now */
        pthread_mutex_unlock(&m);
        logf_("time sync: device clock set");
        fsync(2);
        if (access("/dev/rtc0", F_OK) == 0 && have_tool("hwclock")) {
            char out[256];
            RUN(out, 5, "hwclock", "--systohc", "--utc");
        }
        if (fabs(diff) > 60) set_msg("Device clock set to internet time");
    }
    pthread_mutex_lock(&m);
    S.time_synced = 1;
    pthread_mutex_unlock(&m);
}

/* Sets the device's time zone (what the stock menu's clock shows) if it differs. */
static void set_timezone(const char *tz)
{
#ifndef RG35XX
    logf_("time zone %s: not changed (PC build never touches the PC's settings)", tz);
    return;
#endif
    if (fake || !tz[0] || strlen(tz) > 60 || strstr(tz, "..")) return;
    for (const char *p = tz; *p; p++)
        if (!isalnum((unsigned char)*p) && !strchr("/_+-", *p)) return;
    char zf[128], cur[256];
    snprintf(zf, sizeof zf, "/usr/share/zoneinfo/%s", tz);
    if (access(zf, R_OK) != 0) { logf_("time zone %s: no zoneinfo file", tz); return; }
    ssize_t n = readlink("/etc/localtime", cur, sizeof cur - 1);
    cur[n > 0 ? n : 0] = 0;
    char want[80];
    snprintf(want, sizeof want, "zoneinfo/%s", tz);
    size_t cl = strlen(cur), wl = strlen(want);
    if (cl >= wl && !strcmp(cur + cl - wl, want)) {
        logf_("time zone already %s", tz);
        return;
    }
    char out[512];
    int ok = have_tool("timedatectl") && run((char *const[]){ "timedatectl", "set-timezone", (char *)tz, NULL },
                                             out, sizeof out, 10) == 0;
    if (!ok) { /* no systemd-timedated: link it by hand */
        unlink("/etc/localtime");
        ok = symlink(zf, "/etc/localtime") == 0;
        FILE *f = fopen("/etc/timezone", "w");
        if (f) { fprintf(f, "%s\n", tz); fclose(f); }
    }
    sync();
    logf_("time zone %s: %s (was %s)", tz, ok ? "set" : "FAILED", cur[0] ? cur : "?");
    if (ok) set_msg("Device time zone set to %s", tz);
}

/* ---------------------------------------------------------------- worker */

static void *worker(void *u)
{
    (void)u;
    /* nothing runs until asked (pages opened, clock sync requested by the app) */
    for (;;) {
        pthread_mutex_lock(&m);
        while (!qn && !quit_worker) pthread_cond_wait(&cv, &m);
        if (quit_worker) { pthread_mutex_unlock(&m); break; }
        int what = q[0].what;
        char arg[64];
        snprintf(arg, sizeof arg, "%s", q[0].arg);
        memmove(&q[0], &q[1], sizeof q[0] * (size_t)(qn - 1));
        qn--;
        pthread_mutex_unlock(&m);

        int wifi = what <= NC_WIFI_CONNECT;
        int btjob = !wifi && what != NC_TIME_SYNC && what != NC_SET_TZ && what != NC_BTAUDIO_REMOVE;
        if ((wifi && !S.has_wifi) || (btjob && !S.has_bt)) continue;
        switch (what) {
        case NC_WIFI_REFRESH: wifi_refresh(0); break;
        case NC_WIFI_RESCAN: set_busy("Scanning for networks..."); wifi_refresh(1); break;
        case NC_WIFI_ON: wifi_power(1); break;
        case NC_WIFI_OFF: wifi_power(0); break;
        case NC_WIFI_CONNECT: wifi_connect(arg); break;
        case NC_BT_REFRESH: bt_refresh(); break;
        case NC_BT_ON: bt_power(1); break;
        case NC_BT_OFF: bt_power(0); break;
        case NC_BT_SCAN: bt_scan(); break;
        case NC_BT_TAP: bt_tap(arg); break;
        case NC_BT_REMOVE: bt_remove(arg); break;
        case NC_BT_AUTOCONNECT: bt_autoconnect(arg); break;
        case NC_BTAUDIO_REMOVE: btaudio_remove(); break;
        case NC_TIME_SYNC: time_sync(1); break;
        case NC_SET_TZ: set_timezone(arg); break;
        case NC_BT_AUDIO: bt_audio_job(arg); break;
        case NC_BT_BATTERY: { /* one device's battery, without a full refresh */
            nc_bt d;
            memset(&d, 0, sizeof d);
            snprintf(d.mac, sizeof d.mac, "%s", arg);
            if (bt_info(&d)) {
                pthread_mutex_lock(&m);
                nc_bt *o = find_bt_locked(arg);
                if (o) o->battery = d.battery;
                update_audio_dev_locked();
                pthread_mutex_unlock(&m);
                logf_("battery %s: %d%%", arg, d.battery);
            }
            break;
        }
        }
        set_busy(NULL);
    }
    return NULL;
}

static void fake_fill(void)
{
    S.has_wifi = S.has_bt = 1;
    S.wifi_on = 1;
    static const char *nets[] = { "HomeWiFi_5G", "Neighbour-2G", "Cafe Guest", "Office_5G" };
    static const int sig[] = { 44, 17, -1, -1 };
    for (int i = 0; i < 4; i++) {
        snprintf(S.wifi[i].name, 64, "%s", nets[i]);
        snprintf(S.wifi[i].ssid, 64, "%s", nets[i]);
        S.wifi[i].signal = sig[i];
        S.wifi[i].active = i == 0;
    }
    S.nwifi = 4;
    snprintf(S.wifi_active, sizeof S.wifi_active, "HomeWiFi_5G");
    S.bt_on = 1;
    snprintf(S.bt[0].mac, 18, "00:11:22:33:44:55");
    snprintf(S.bt[0].name, 48, "BT Speaker");
    S.bt[0].paired = 1;
    S.bt[0].audio = 1;
    S.bt[0].battery = 72;
    S.nbt = 1;
    S.btaudio_files = 1;
}

void nc_init(const char *dir)
{
    snprintf(appdir, sizeof appdir, "%s", dir);
    fake = getenv("SDR_FAKE_NET") && atoi(getenv("SDR_FAKE_NET"));
    memset(&S, 0, sizeof S);
    S.wifi_on = S.bt_on = -1;
    if (fake) fake_fill();
    else {
        S.has_wifi = have_tool("nmcli");
        S.has_bt = have_tool("bluetoothctl");
        S.btaudio_files = pulse_bundle();
        S.btaudio_policy = 1; /* (bluez-alsa needed a D-Bus permission file; PulseAudio as root does not) */
    }
    logf_("wifi tools %d, bluetooth tools %d, bt audio files %d, permission file %d%s", S.has_wifi, S.has_bt,
          S.btaudio_files, S.btaudio_policy, fake ? " (FAKE)" : "");
    started = pthread_create(&thr, NULL, worker, NULL) == 0;
}

void nc_shutdown(void)
{
    if (!started) return;
    pthread_mutex_lock(&m);
    quit_worker = 1;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&m);
    /* the worker may be in the middle of a slow command; don't wait for it */
    pulse_stop();
}

void nc_get(nc_state *out)
{
    pthread_mutex_lock(&m);
    *out = S;
    pthread_mutex_unlock(&m);
}

static volatile int time_busy;

static void *time_thread(void *arg)
{
    time_sync((int)(intptr_t)arg);
    time_busy = 0;
    return NULL;
}

void nc_time_check(int set_clock)
{
    if (time_busy) return;
    time_busy = 1;
    pthread_t th;
    if (pthread_create(&th, NULL, time_thread, (void *)(intptr_t)set_clock) == 0) pthread_detach(th);
    else time_busy = 0;
}

void nc_request(int what, const char *arg)
{
    pthread_mutex_lock(&m);
    int dup = 0;
    for (int i = 0; i < qn; i++)
        if (q[i].what == what && !strcmp(q[i].arg, arg ? arg : "")) dup = 1;
    if (!dup && qn < QMAX) {
        q[qn].what = what;
        snprintf(q[qn].arg, sizeof q[qn].arg, "%s", arg ? arg : "");
        qn++;
        pthread_cond_signal(&cv);
    }
    pthread_mutex_unlock(&m);
}

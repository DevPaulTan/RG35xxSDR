#include "directory.h"
#include "country.h"
#include "json.h"
#include "textutil.h"
#include "ws.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define KIWI_LIST_HOST "rx.linkfanel.net"
#define KIWI_LIST_PATH "/kiwisdr_com.js"
#define KIWI_CACHE "kiwi_list.js"

/* ---------- small helpers ---------- */

static double dist_km(double la1, double lo1, double la2, double lo2)
{
    const double r = 6371.0, k = M_PI / 180.0;
    double dla = (la2 - la1) * k, dlo = (lo2 - lo1) * k;
    double a = sin(dla / 2) * sin(dla / 2) + cos(la1 * k) * cos(la2 * k) * sin(dlo / 2) * sin(dlo / 2);
    return 2 * r * atan2(sqrt(a), sqrt(1 - a));
}

/* Keeps printable ASCII only (the font has no other glyphs), collapses spaces and
 * trims decoration such as leading symbols or bars. */
static void clean_text(char *s)
{
    ascii_fold(s); /* ñ -> n, é -> e ... (the font is ASCII only) */
    char *o = s;
    int sp = 1;
    for (char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 32 || c > 126) c = ' ';
        if (c == ' ') {
            if (sp) continue;
            sp = 1;
        } else {
            sp = 0;
        }
        *o++ = (char)c;
    }
    *o = 0;
    while (o > s && o[-1] == ' ') *--o = 0;
    char *start = s;
    while (*start && !isalnum((unsigned char)*start)) start++;
    if (start != s) memmove(s, start, strlen(start) + 1);
}

/* some OpenWebRX owners put HTML in their receiver name ("<span style="color: #FFFF00;">De Tester</span>"):
 * keep the text, drop the tags (before the name is cut to fit, or only the tag would be left) */
static void strip_tags(const char *in, char *out, size_t n)
{
    size_t o = 0;
    for (const char *p = in; *p && o + 1 < n; p++) {
        if (*p == '<' && (isalpha((unsigned char)p[1]) || p[1] == '/')) {
            const char *gt = strchr(p, '>');
            if (!gt) break;
            p = gt;
            if (o && out[o - 1] != ' ') out[o++] = ' ';
            continue;
        }
        out[o++] = *p;
    }
    out[o] = 0;
}

static const char *skip_ws(const char *p)
{
    while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
    return p;
}

/* p at opening quote; copies the string (escapes simplified) and returns past it */
static const char *parse_str(const char *p, char *out, size_t n)
{
    size_t o = 0;
    p++;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            c = *p++;
            if (c == 'u') {
                for (int i = 0; i < 4 && *p; i++) p++;
                c = ' ';
            } else if (c == 'n' || c == 't' || c == 'r') {
                c = ' ';
            }
        }
        if (out && o + 1 < n) out[o++] = c;
    }
    if (out) out[o] = 0;
    if (*p == '"') p++;
    return p;
}

static const char *skip_value(const char *p)
{
    if (*p == '"') return parse_str(p, NULL, 0);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (*p) {
            if (*p == '"') { p = parse_str(p, NULL, 0); continue; }
            if (*p == '{' || *p == '[') depth++;
            if (*p == '}' || *p == ']') { depth--; if (depth == 0) return p + 1; }
            p++;
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']') p++;
    return p;
}

/* KiwiSDR: plain http only (proxies redirect within http). */
static int split_url(const char *url, char *host, size_t hn, int *port, char *path, size_t pn)
{
    int tls = 0;
    if (!url_split(url, host, hn, port, path, pn, &tls)) return 0;
    return !tls;
}

/* Distance from home, or -1 when home is unknown (NAN) or the receiver has no position. */
static double home_dist(double my_lat, double my_lon, const dir_entry *e)
{
    if (!e->has_pos || isnan(my_lat) || isnan(my_lon)) return -1;
    return dist_km(my_lat, my_lon, e->lat, e->lon);
}

/* Nearest first when distances are known; otherwise by country, then name.
 * Entries without a distance / country go last. */
static int cmp_dist(const void *a, const void *b)
{
    const dir_entry *x = a, *y = b;
    int kx = x->dist_km >= 0, ky = y->dist_km >= 0;
    if (kx != ky) return ky - kx;
    if (kx) return (x->dist_km > y->dist_km) - (x->dist_km < y->dist_km);
    int cx = x->country[0] != 0, cy = y->country[0] != 0;
    if (cx != cy) return cy - cx;
    int c = strcmp(x->country, y->country);
    return c ? c : strcasecmp(x->name, y->name);
}

/* ---------- KiwiSDR list (rx.linkfanel.net/kiwisdr_com.js) ---------- */

int dir_parse_kiwi(const char *text, dir_entry **out, double my_lat, double my_lon)
{
    int cap = 1024, n = 0;
    dir_entry *v = calloc((size_t)cap, sizeof *v);
    const char *p = strchr(text, '[');
    if (!p) { *out = v; return 0; }
    p++;
    for (;;) {
        p = skip_ws(p);
        if (*p != '{') break;
        p++;
        char key[48], val[400];
        char name[200] = "", loc[200] = "", ant[200] = "", url[300] = "", gps[64] = "";
        char status[32] = "", offline[16] = "", bands[64] = "";
        int users = -1, umax = -1, snr = -1;
        for (;;) {
            p = skip_ws(p);
            if (*p == '}') { p++; break; }
            if (*p != '"') { p = skip_value(p); if (!*p) break; continue; }
            p = parse_str(p, key, sizeof key);
            while (*p && *p != ':') p++;
            if (*p == ':') p++;
            while (*p && isspace((unsigned char)*p)) p++;
            if (*p == '"') {
                p = parse_str(p, val, sizeof val);
            } else {
                const char *e = skip_value(p);
                snprintf(val, sizeof val, "%.*s", (int)(e - p), p);
                p = e;
            }
            if (!strcmp(key, "name")) snprintf(name, sizeof name, "%s", val);
            else if (!strcmp(key, "loc")) snprintf(loc, sizeof loc, "%s", val);
            else if (!strcmp(key, "antenna")) snprintf(ant, sizeof ant, "%s", val);
            else if (!strcmp(key, "url")) snprintf(url, sizeof url, "%s", val);
            else if (!strcmp(key, "gps")) snprintf(gps, sizeof gps, "%s", val);
            else if (!strcmp(key, "status")) snprintf(status, sizeof status, "%s", val);
            else if (!strcmp(key, "offline")) snprintf(offline, sizeof offline, "%s", val);
            else if (!strcmp(key, "bands")) snprintf(bands, sizeof bands, "%s", val);
            else if (!strcmp(key, "users")) users = atoi(val);
            else if (!strcmp(key, "users_max")) umax = atoi(val);
            else if (!strcmp(key, "snr")) snr = atoi(val);
        }
        if (!*p) break;

        if (strcmp(status, "active") != 0 || strcmp(offline, "no") != 0) continue;
        dir_entry e;
        memset(&e, 0, sizeof e);
        e.type = NET_KIWI;
        if (!split_url(url, e.host, sizeof e.host, &e.port, e.path, sizeof e.path)) continue;
        snprintf(e.name, sizeof e.name, "%.79s", name);
        snprintf(e.loc, sizeof e.loc, "%.55s", loc);
        snprintf(e.ant, sizeof e.ant, "%.55s", ant);
        clean_text(e.name);
        clean_text(e.loc);
        clean_text(e.ant);
        if (!e.name[0]) snprintf(e.name, sizeof e.name, "%s", e.host);
        e.users = users;
        e.users_max = umax;
        e.snr = snr;
        double b0 = 0, b1 = 30e6;
        if (sscanf(bands, "%lf-%lf", &b0, &b1) == 2)
            snprintf(e.bands, sizeof e.bands, "%g-%g MHZ", b0 / 1e6, b1 / 1e6);
        if (sscanf(gps, " (%lf, %lf)", &e.lat, &e.lon) == 2 && !(e.lat == 0 && e.lon == 0)) {
            e.has_pos = 1;
            snprintf(e.country, sizeof e.country, "%s", country_at(e.lat, e.lon));
        }
        e.dist_km = home_dist(my_lat, my_lon, &e);
        if (n == cap) {
            cap *= 2;
            v = realloc(v, (size_t)cap * sizeof *v);
        }
        v[n++] = e;
    }
    qsort(v, (size_t)n, sizeof *v, cmp_dist);
    *out = v;
    return n;
}

/* ---------- OpenWebRX list (receiverbook.de map page, "var receivers = [...]") ---------- */

/* receiverbook.de lists several kinds; want = its "type" ("OpenWebRX", "KiwiSDR") */
static int parse_rb(const char *text, dir_entry **out, double my_lat, double my_lon, const char *want, net_type nt);

int dir_parse_owrx(const char *text, dir_entry **out, double my_lat, double my_lon)
{
    return parse_rb(text, out, my_lat, my_lon, "OpenWebRX", NET_OWRX);
}

static int parse_rb(const char *text, dir_entry **out, double my_lat, double my_lon, const char *want, net_type nt)
{
    int cap = 512, n = 0;
    dir_entry *v = calloc((size_t)cap, sizeof *v);
    *out = v;
    const char *p = strstr(text, "var receivers = ");
    p = p ? p + 16 : strchr(text, '[');
    if (!p) return 0;
    jnode *root = json_parse(p, NULL);
    if (!root || root->t != J_ARR) { json_free(root); return 0; }

    for (jnode *site = root->child; site; site = site->next) {
        const char *label = json_str(site, "label", "");
        jnode *coords = json_get(json_get(site, "location"), "coordinates");
        jnode *lon = json_at(coords, 0), *lat = json_at(coords, 1);
        for (jnode *r = json_get(site, "receivers") ? json_get(site, "receivers")->child : NULL; r; r = r->next) {
            if (strcmp(json_str(r, "type", ""), want) != 0) continue;
            dir_entry e;
            memset(&e, 0, sizeof e);
            e.type = nt;
            if (!url_split(json_str(r, "url", ""), e.host, sizeof e.host, &e.port, e.path, sizeof e.path, &e.tls))
                continue;
            if (nt == NET_KIWI && e.tls) continue; /* (the KiwiSDR client has no https) */
            char *frag = strchr(e.path, '#'); /* "/#freq=145550000,mod=nfm": a link to a tuning, not a receiver */
            if (frag) *frag = 0;
            const char *rl = json_str(r, "label", "");
            char nb[512], lb[512];
            strip_tags(*rl ? rl : label, nb, sizeof nb);
            strip_tags(label, lb, sizeof lb);
            snprintf(e.name, sizeof e.name, "%.79s", nb);
            snprintf(e.loc, sizeof e.loc, "%.55s", lb);
            snprintf(e.version, sizeof e.version, "%.15s", json_str(r, "version", ""));
            clean_text(e.name);
            clean_text(e.loc);
            if (!e.name[0]) snprintf(e.name, sizeof e.name, "%s", e.host);
            if (!strcmp(e.loc, e.name)) e.loc[0] = 0;
            e.users = e.users_max = e.snr = -1;
            if (lat && lon && lat->t == J_NUM && lon->t == J_NUM) {
                e.lat = lat->num;
                e.lon = lon->num;
                e.has_pos = 1;
                snprintf(e.country, sizeof e.country, "%s", country_at(e.lat, e.lon));
            }
            e.dist_km = home_dist(my_lat, my_lon, &e);
            if (n == cap) {
                cap *= 2;
                v = realloc(v, (size_t)cap * sizeof *v);
            }
            v[n++] = e;
        }
    }
    json_free(root);
    qsort(v, (size_t)n, sizeof *v, cmp_dist);
    *out = v;
    return n;
}

/* ---------- SpyServer list (airspy.com/directory/status.json: {"servers":[...]}) ---------- */

static int jbool(const jnode *o, const char *k)
{
    jnode *v = json_get(o, k);
    return v && (v->t == J_BOOL || v->t == J_NUM) && v->num != 0;
}

int dir_parse_spy(const char *text, dir_entry **out, double my_lat, double my_lon)
{
    int cap = 512, n = 0;
    dir_entry *v = calloc((size_t)cap, sizeof *v);
    *out = v;
    jnode *root = json_parse(text, NULL);
    jnode *arr = root ? json_get(root, "servers") : NULL;
    if (!arr || arr->t != J_ARR) { json_free(root); return 0; }
    for (jnode *s = arr->child; s; s = s->next) {
        if (!jbool(s, "online")) continue;
        const char *host = json_str(s, "streamingHost", "");
        int port = (int)json_num(s, "streamingPort", 0);
        if (!host[0] || port <= 0 || port > 65535) continue;
        dir_entry e;
        memset(&e, 0, sizeof e);
        e.type = NET_SPY;
        snprintf(e.host, sizeof e.host, "%.127s", host);
        e.port = port;
        snprintf(e.path, sizeof e.path, "/");
        const char *desc = json_str(s, "generalDescription", "");
        if (!strcasecmp(desc, "no description")) desc = ""; /* (the directory's placeholder) */
        const char *owner = json_str(s, "ownerName", "");
        if (!strcasecmp(owner, "anonymous") || !strncasecmp(owner, "John Doe", 8)) owner = ""; /* placeholders: "John Doe L8ZEE" is on 4 unrelated IPs */
        snprintf(e.name, sizeof e.name, "%.79s", desc[0] ? desc : owner[0] ? owner : host);
        snprintf(e.loc, sizeof e.loc, "%.55s", owner);
        snprintf(e.ant, sizeof e.ant, "%.55s", json_str(s, "antennaType", ""));
        snprintf(e.device, sizeof e.device, "%.15s", json_str(s, "deviceType", ""));
        snprintf(e.version, sizeof e.version, "%.15s", json_str(s, "serverVersion", ""));
        clean_text(e.name);
        clean_text(e.loc);
        clean_text(e.ant);
        if (!e.name[0]) snprintf(e.name, sizeof e.name, "%s", e.host);
        if (!strcmp(e.loc, e.name)) e.loc[0] = 0;
        e.users = (int)json_num(s, "currentClientCount", -1);
        e.users_max = (int)json_num(s, "maxClients", -1);
        e.snr = -1;
        e.fmin = (long long)json_num(s, "minimumFrequency", 0);
        e.fmax = (long long)json_num(s, "maximumFrequency", 0);
        e.full_control = jbool(s, "fullControlAllowed");
        if (e.fmax > 0) {
            if (e.fmax < 100e6) snprintf(e.bands, sizeof e.bands, "%g-%g MHZ", e.fmin / 1e6, e.fmax / 1e6);
            else snprintf(e.bands, sizeof e.bands, "%.0f-%.0f MHZ", e.fmin / 1e6, e.fmax / 1e6);
        }
        jnode *pos = json_get(s, "antennaLocation");
        double la = json_num(pos, "lat", 0), lo = json_num(pos, "long", 0);
        if (pos && !(la == 0 && lo == 0) && fabs(la) <= 90 && fabs(lo) <= 180) {
            e.lat = la;
            e.lon = lo;
            e.has_pos = 1;
            snprintf(e.country, sizeof e.country, "%s", country_at(e.lat, e.lon));
        }
        e.dist_km = home_dist(my_lat, my_lon, &e);
        if (n == cap) {
            cap *= 2;
            v = realloc(v, (size_t)cap * sizeof *v);
        }
        v[n++] = e;
    }
    json_free(root);
    qsort(v, (size_t)n, sizeof *v, cmp_dist);
    *out = v;
    return n;
}

/* ---------- download / cache ---------- */

static void set_msg(directory *d, dir_state s, const char *msg)
{
    pthread_mutex_lock(&d->m);
    d->state = s;
    snprintf(d->msg, sizeof d->msg, "%s", msg);
    pthread_mutex_unlock(&d->m);
}

/* KiwiSDR: kiwisdr.com's public list (rx.linkfanel.net mirror) + the KiwiSDRs receiverbook.de
 * has that it does not. Some KiwiSDRs are listed on receiverbook only (their owners have not
 * listed them on kiwisdr.com), so without this the app never showed them. */
#define KIWI_RB_CACHE "kiwi_rb_list.json"

static int is_proxy(const char *h) { return strstr(h, ".proxy") != NULL; } /* x.proxy[2].kiwisdr.com */

/* one KiwiSDR seen twice? (the two lists, and kiwisdr.com's own list, use different addresses)
 *  - two kiwisdr.com proxy addresses: the proxy name is the receiver, whatever the port
 *    (kiwisdr.com says thalheim-1.proxy.kiwisdr.com:80, receiverbook ...:8073 - one receiver);
 *    two different proxy names = two receivers (ja7kbr / ja7kbr2)
 *  - one host, two ports: two receivers (G8URE Chichester 8071-8079), unless the port is the same
 *  - otherwise (domain vs IP, proxy vs direct): the same name in the same place.
 * loose = the receiverbook merge: its labels can be cut shorter, so 24 letters, or the same
 * spot + 10 letters. */
static int same_kiwi(const dir_entry *a, const dir_entry *b, int loose)
{
    int pa = is_proxy(a->host), pb = is_proxy(b->host);
    if (pa && pb) { /* the id is the receiver: 21991.proxy and 21991.proxy2 answered with one uptime */
        const char *da = strchr(a->host, '.'), *db = strchr(b->host, '.');
        size_t la = da ? (size_t)(da - a->host) : strlen(a->host), lb = db ? (size_t)(db - b->host) : strlen(b->host);
        return la == lb && !strncasecmp(a->host, b->host, la);
    }
    if (!pa && !pb && !strcasecmp(a->host, b->host)) return a->port == b->port;
    int close = !a->has_pos || !b->has_pos || (fabs(a->lat - b->lat) < 0.02 && fabs(a->lon - b->lon) < 0.02);
    if (!loose) return close && !strcasecmp(a->name, b->name);
    return (close && !strncasecmp(a->name, b->name, 24)) ||
           (a->has_pos && b->has_pos && close && !strncasecmp(a->name, b->name, 10));
}

static int kiwi_merge_rb(dir_entry **pe, int n, double my_lat, double my_lon)
{
    struct stat sb;
    if (stat(KIWI_RB_CACHE, &sb) != 0) return n;
    FILE *f = fopen(KIWI_RB_CACHE, "rb");
    if (!f) return n;
    char *buf = malloc((size_t)sb.st_size + 1);
    size_t got = fread(buf, 1, (size_t)sb.st_size, f);
    buf[got] = 0;
    fclose(f);
    dir_entry *r = NULL;
    int nr = parse_rb(buf, &r, my_lat, my_lon, "KiwiSDR", NET_KIWI);
    free(buf);
    int added = 0;
    if (nr > 0) {
        dir_entry *e = realloc(*pe, (size_t)(n + nr) * sizeof *e);
        if (e) {
            *pe = e;
            for (int i = 0; i < nr; i++) {
                /* the same receiver is often under another address on each list (kiwisdr.com proxy
                 * name vs the owner's domain): also the same name, or the same spot + name start */
                int dup = 0;
                for (int j = 0; j < n && !dup; j++) dup = same_kiwi(&e[j], &r[i], 1);
                if (!dup) e[n + added++] = r[i];
            }
            n += added;
            qsort(e, (size_t)n, sizeof *e, cmp_dist);
        }
    }
    free(r);
    fprintf(stderr, "[dir] KiwiSDR: %d more from receiverbook.de (not on kiwisdr.com)\n", added);
    return n;
}

/* KiwiSDR list clean-up (user 2026-12-22 "do we have redundant or duplicated entries?" - a dump
 * of the 928 entries showed):
 *  1. the same address twice (in kiwisdr.com's own list: 79.238.108.122:8073, 21128.proxy...)
 *  2. one receiver under two addresses - owner's domain vs its IP, or a kiwisdr.com proxy vs the
 *     direct address (Elektron ddns/IP, F5NKP IP/freebox, W4KEL proxy/IP, Tauranga x3 ...):
 *     same name + same place + same port (or one of them is a proxy: proxies are all port 80).
 *     Two proxy ids, or two ports on one host, are kept: those are separate receivers.
 *  3. separate receivers with one name (G8URE Chichester: 7 on ports 8071-8079, VK3KHZ: 8 cards):
 *     kept, with the port (or proxy id) added so they can be told apart. */
/* OpenWebRX (receiverbook.de), checked 2026-12-22 by reading each suspect's /status.json - both
 * addresses gave the same receiver name and the same SDR + profile set:
 *  - one host on http and https (GOLEM :80/:443, RCC01 Danville, Strato :8073/:443, Gudynas)
 *  - two domains for one receiver (SDRPT2/3 sapo.pt + ddns.net, Hispalis, TA2OM, Maarssen, R2BQA
 *    name/IP, Zikerfy .com/.online, OE3XSA, EA7CL, Bremen dynv6/myfritz, ON4IPR x4)
 * so: the same name in the same place (both have a position) = one receiver, whatever the address.
 * Separate receivers at one site had their own names (Poitiers A/B, Thunder SDR/SDR2, M8YRT No.1/2).
 * The https one is kept: several http ports no longer answer (astroradio :80, nkpa :80). */
static int same_owrx(const dir_entry *a, const dir_entry *b)
{
    return a->has_pos && b->has_pos && fabs(a->lat - b->lat) < 0.02 && fabs(a->lon - b->lon) < 0.02 &&
           !strcasecmp(a->name, b->name);
}

/* SpyServer (airspy.com list): one host:port is one server; a host's other ports are other dongles
 * (176.20.129.192: Es'hail-2 / Inmarsat / UHF Satcom). Only the exact address twice is dropped. */
static int list_dedupe(dir_entry *e, int n, net_type nt)
{
    int same_addr = 0, two_addr = 0, labelled = 0;
    char *drop = calloc((size_t)n + 1, 1);
    for (int i = 0; i < n; i++) {
        if (drop[i]) continue;
        for (int j = i + 1; j < n; j++) {
            if (drop[j]) continue;
            int dup = 0;
            if (e[i].port == e[j].port && !strcasecmp(e[i].host, e[j].host) && !strcmp(e[i].path, e[j].path)) {
                dup = 1;
                same_addr++;
            } else if (nt == NET_KIWI ? same_kiwi(&e[i], &e[j], 0) : nt == NET_OWRX && same_owrx(&e[i], &e[j])) {
                dup = 1;
                two_addr++;
            }
            if (!dup) continue;
            /* keep the one that says how many listen (KiwiSDR) / the https one (OpenWebRX) */
            if ((e[i].users_max <= 0 && e[j].users_max > 0) || (nt == NET_OWRX && !e[i].tls && e[j].tls)) {
                dir_entry t = e[i];
                e[i] = e[j];
                e[j] = t;
            }
            if (getenv("SDR_DIR_DUMP")) /* dev aid: dropped = kept */
                fprintf(stderr, "[dup] %s:%d%s = %s:%d%s | %.40s\n", e[j].host, e[j].port, e[j].path, e[i].host, e[i].port,
                        e[i].path, e[i].name);
            drop[j] = 1;
        }
    }
    int m = 0;
    for (int i = 0; i < n; i++)
        if (!drop[i]) e[m++] = e[i];
    free(drop);
    /* 3: one name, several receivers */
    char *tag = calloc((size_t)m + 1, 1); /* 1 = shares its name, 2 = and its host */
    for (int i = 0; i < m; i++)
        for (int j = i + 1; j < m; j++)
            if (!strcasecmp(e[i].name, e[j].name)) {
                int t = !strcasecmp(e[i].host, e[j].host) ? 2 : 1;
                if (tag[i] < t) tag[i] = (char)t;
                if (tag[j] < t) tag[j] = (char)t;
            }
    for (int i = 0; i < m; i++) {
        if (!tag[i]) continue;
        char sfx[64];
        if (is_proxy(e[i].host)) {
            const char *dot = strchr(e[i].host, '.');
            snprintf(sfx, sizeof sfx, " - %.*s", dot ? (int)(dot - e[i].host) : 20, e[i].host);
        } else if (!strcasecmp(e[i].name, e[i].host)) snprintf(sfx, sizeof sfx, ":%d", e[i].port); /* (unnamed) */
        else if (tag[i] == 2 || nt == NET_KIWI) snprintf(sfx, sizeof sfx, " - PORT %d", e[i].port);
        else snprintf(sfx, sizeof sfx, " - %.50s", e[i].host);
        size_t room = sizeof e[i].name - 1 - strlen(sfx);
        e[i].name[room < strlen(e[i].name) ? room : strlen(e[i].name)] = 0;
        strncat(e[i].name, sfx, sizeof e[i].name - 1 - strlen(e[i].name));
        labelled++;
    }
    free(tag);
    fprintf(stderr, "[dir] %s clean-up: %d same address, %d same receiver at 2 addresses, %d labelled (shared name)\n",
            nt == NET_KIWI ? "KiwiSDR" : nt == NET_OWRX ? "OpenWebRX" : "SpyServer", same_addr, two_addr, labelled);
    return m;
}

static void install(directory *d, const char *text)
{
    dir_entry *e = NULL;
    int n = 0;
    if (d->type == NET_KIWI) {
        n = dir_parse_kiwi(text, &e, d->my_lat, d->my_lon);
        n = kiwi_merge_rb(&e, n, d->my_lat, d->my_lon);
    }
    else if (d->type == NET_SPY) n = dir_parse_spy(text, &e, d->my_lat, d->my_lon);
    else n = dir_parse_owrx(text, &e, d->my_lat, d->my_lon);
    n = list_dedupe(e, n, d->type);
    pthread_mutex_lock(&d->m);
    free(d->e);
    d->e = e;
    d->n = n;
    pthread_mutex_unlock(&d->m);
}

static const char *cache_name(directory *d)
{
    return d->type == NET_KIWI ? KIWI_CACHE : d->type == NET_SPY ? "spy_list.json" : "owrx_list.json";
}

static void *fetch_thread(void *arg)
{
    directory *d = arg;
    char *body = NULL, err[128];
    size_t len = 0;
    d->bytes = 0;
    int r = -1;
    if (d->type == NET_KIWI)
        r = http_get(KIWI_LIST_HOST, 80, KIWI_LIST_PATH, 0, &body, &len, &d->bytes, err, sizeof err);
    else if (d->type == NET_SPY)
        r = http_get("airspy.com", 443, "/directory/status.json", 1, &body, &len, &d->bytes, err, sizeof err);
    else
        r = http_get("www.receiverbook.de", 443, "/map?type=openwebrx", 1, &body, &len, &d->bytes, err, sizeof err);
    if (r == 0 && d->type == NET_OWRX) {
        /* keep only the receiver array so the cache file stays small */
        char *s = strstr(body, "var receivers = ");
        char *e = s ? strstr(s, "];") : NULL;
        if (!s || !e) {
            free(body);
            r = -1;
            snprintf(err, sizeof err, "receiver list not found on page");
        } else {
            s += 16;
            len = (size_t)(e + 1 - s);
            memmove(body, s, len);
            body[len] = 0;
        }
    }
    if (r != 0) {
        char m[160];
        snprintf(m, sizeof m, "Download failed: %s", err);
        pthread_mutex_lock(&d->m);
        /* keep showing the cached list if we have one */
        d->state = d->n > 0 ? DIR_READY : DIR_ERROR;
        snprintf(d->msg, sizeof d->msg, "%s", m);
        pthread_mutex_unlock(&d->m);
        return NULL;
    }
    FILE *f = fopen(cache_name(d), "wb");
    if (f) {
        fwrite(body, 1, len, f);
        fclose(f);
    }
    if (d->type == NET_KIWI) { /* + receiverbook's KiwiSDRs (kiwi_merge_rb); failing keeps the old copy */
        char *rb = NULL, rerr[128];
        size_t rlen = 0;
        if (http_get("www.receiverbook.de", 443, "/map?type=kiwisdr", 1, &rb, &rlen, NULL, rerr, sizeof rerr) == 0 && rb) {
            char *s = strstr(rb, "var receivers = ");
            char *e = s ? strstr(s, "];") : NULL;
            if (s && e) {
                FILE *rf = fopen(KIWI_RB_CACHE, "wb");
                if (rf) { fwrite(s + 16, 1, (size_t)(e + 1 - (s + 16)), rf); fclose(rf); }
            }
        } else fprintf(stderr, "[dir] receiverbook.de KiwiSDR list: %s\n", rerr);
        free(rb);
    }
    install(d, body);
    free(body);
    d->fetched = time(NULL);
    char m[64];
    snprintf(m, sizeof m, "Updated just now");
    set_msg(d, DIR_READY, m);
    return NULL;
}

void dir_init(directory *d, net_type type)
{
    memset(d, 0, sizeof *d);
    d->type = type;
    pthread_mutex_init(&d->m, NULL);
}

void dir_resort(directory *d, double my_lat, double my_lon)
{
    pthread_mutex_lock(&d->m);
    d->my_lat = my_lat;
    d->my_lon = my_lon;
    for (int i = 0; i < d->n; i++)
        d->e[i].dist_km = home_dist(my_lat, my_lon, &d->e[i]);
    qsort(d->e, (size_t)d->n, sizeof *d->e, cmp_dist);
    pthread_mutex_unlock(&d->m);
}

void dir_lock(directory *d) { pthread_mutex_lock(&d->m); }
void dir_unlock(directory *d) { pthread_mutex_unlock(&d->m); }

void dir_load_cache(directory *d)
{
    if (d->n > 0 || d->thr_running) return; /* already loaded, or a download will fill it */
    struct stat sb;
    if (stat(cache_name(d), &sb) != 0) return;
    FILE *f = fopen(cache_name(d), "rb");
    if (!f) return;
    char *buf = malloc((size_t)sb.st_size + 1);
    size_t got = fread(buf, 1, (size_t)sb.st_size, f);
    buf[got] = 0;
    fclose(f);
    install(d, buf);
    free(buf);
    d->fetched = sb.st_mtime;
}

void dir_refresh(directory *d, double my_lat, double my_lon, int force, int max_age_s)
{
    d->my_lat = my_lat;
    d->my_lon = my_lon;

    if (d->thr_running) {
        pthread_mutex_lock(&d->m);
        int busy = d->state == DIR_LOADING;
        pthread_mutex_unlock(&d->m);
        if (busy) return;
        pthread_join(d->thr, NULL);
        d->thr_running = 0;
    }

    /* load cache first so something shows immediately */
    dir_load_cache(d);

    int age = d->fetched ? (int)(time(NULL) - d->fetched) : -1;
    struct stat rbs;
    if (d->type == NET_KIWI && stat(KIWI_RB_CACHE, &rbs) != 0) force = 1; /* (receiverbook part never fetched) */
    if (!force && d->n > 0 && age >= 0 && age < max_age_s) {
        char m[64];
        snprintf(m, sizeof m, "List from %d min ago", age / 60);
        set_msg(d, DIR_READY, m);
        return;
    }
    set_msg(d, DIR_LOADING, "Downloading receiver list...");
    pthread_create(&d->thr, NULL, fetch_thread, d);
    d->thr_running = 1;
}

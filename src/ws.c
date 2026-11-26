#define _GNU_SOURCE /* strcasestr */
#include "ws.h"
#include "tls.h"
#include "mono.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define WS_MAX_MSG (8u * 1024u * 1024u)
#define CONNECT_TIMEOUT_MS 8000
#define RECV_TIMEOUT_S 20

/* ---------- byte stream: plain socket or TLS ---------- */

typedef struct {
    int fd;
    void *ssl;
} stream;

static int s_read(stream *s, void *p, size_t n)
{
    if (s->ssl) return tls_read(s->ssl, p, (int)n);
    ssize_t r;
    do r = recv(s->fd, p, n, 0); while (r < 0 && errno == EINTR);
    return (int)r;
}

static int s_write(stream *s, const void *p, size_t n)
{
    if (s->ssl) return tls_write(s->ssl, p, (int)n);
    ssize_t r;
    do r = send(s->fd, p, n, MSG_NOSIGNAL); while (r < 0 && errno == EINTR);
    return (int)r;
}

static int read_full(stream *s, void *p, size_t n)
{
    uint8_t *b = p;
    while (n) {
        int r = s_read(s, b, n);
        if (r <= 0) return -1;
        b += r;
        n -= (size_t)r;
    }
    return 0;
}

static int write_full(stream *s, const void *p, size_t n)
{
    const uint8_t *b = p;
    while (n) {
        int r = s_write(s, b, n);
        if (r <= 0) return -1;
        b += r;
        n -= (size_t)r;
    }
    return 0;
}

/* ---------- helpers ---------- */

static void base64(const uint8_t *in, int n, char *out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int i, o = 0;
    for (i = 0; i + 2 < n; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = t[(v >> 18) & 63];
        out[o++] = t[(v >> 12) & 63];
        out[o++] = t[(v >> 6) & 63];
        out[o++] = t[v & 63];
    }
    if (i < n) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < n) v |= (uint32_t)in[i + 1] << 8;
        out[o++] = t[(v >> 18) & 63];
        out[o++] = t[(v >> 12) & 63];
        out[o++] = (i + 1 < n) ? t[(v >> 6) & 63] : '=';
        out[o++] = '=';
    }
    out[o] = 0;
}

static void random_bytes(uint8_t *b, int n)
{
    static int seeded;
    if (!seeded) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        srand((unsigned)(tv.tv_sec ^ tv.tv_usec ^ (getpid() << 16)));
        seeded = 1;
    }
    for (int i = 0; i < n; i++) b[i] = (uint8_t)(rand() >> 7);
}

static int connect_timeout(int fd, const struct sockaddr *sa, socklen_t len)
{
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int r = connect(fd, sa, len);
    if (r < 0 && errno != EINPROGRESS) return -1;
    if (r < 0) {
        struct pollfd p = { fd, POLLOUT, 0 };
        r = poll(&p, 1, CONNECT_TIMEOUT_MS);
        if (r <= 0) { errno = r == 0 ? ETIMEDOUT : errno; return -1; }
        int so = 0;
        socklen_t sl = sizeof so;
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &so, &sl);
        if (so) { errno = so; return -1; }
    }
    fcntl(fd, F_SETFL, fl);
    return 0;
}

int net_connect(const char *host, int port, char *err, size_t errlen)
{
    char portstr[16];
    struct addrinfo hints, *res = NULL, *ai;
    int fd = -1;
    snprintf(portstr, sizeof portstr, "%d", port);
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int gr = getaddrinfo(host, portstr, &hints, &res);
    if (gr != 0) {
        snprintf(err, errlen, "DNS: %s", gai_strerror(gr));
        return -1;
    }
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        if (connect_timeout(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        snprintf(err, errlen, "connect: %s", strerror(errno));
        return -1;
    }
    struct timeval tv = { RECV_TIMEOUT_S, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return fd;
}

static int open_stream(stream *s, const char *host, int port, int tls, char *err, size_t errlen)
{
    s->ssl = NULL;
    s->fd = net_connect(host, port, err, errlen);
    if (s->fd < 0) return -1;
    if (tls) {
        s->ssl = tls_open(s->fd, host, err, errlen);
        if (!s->ssl) {
            close(s->fd);
            return -1;
        }
    }
    return 0;
}

static void close_stream(stream *s)
{
    tls_close(s->ssl);
    s->ssl = NULL;
    if (s->fd >= 0) close(s->fd);
    s->fd = -1;
}

int url_split(const char *url, char *host, size_t hn, int *port, char *path, size_t pn, int *tls)
{
    const char *s = url;
    int t = 0;
    if (!strncmp(s, "http://", 7)) s += 7;
    else if (!strncmp(s, "ws://", 5)) s += 5;
    else if (!strncmp(s, "https://", 8)) { s += 8; t = 1; }
    else if (!strncmp(s, "wss://", 6)) { s += 6; t = 1; }
    else return 0;
    const char *slash = strchr(s, '/');
    size_t hl = slash ? (size_t)(slash - s) : strlen(s);
    char hp[260];
    snprintf(hp, sizeof hp, "%.*s", (int)(hl < 259 ? hl : 259), s);
    char *colon = strrchr(hp, ':');
    *port = t ? 443 : 80;
    if (colon) { *colon = 0; *port = atoi(colon + 1); }
    snprintf(host, hn, "%s", hp);
    if (path) snprintf(path, pn, "%s", slash ? slash : "/");
    if (tls) *tls = t;
    return host[0] != 0;
}

/* Reads HTTP response headers byte by byte (so nothing after them is consumed). */
static int read_headers(stream *s, char *resp, size_t cap)
{
    size_t rl = 0;
    while (rl < cap - 1) {
        if (read_full(s, resp + rl, 1) < 0) return -1;
        rl++;
        if (rl >= 4 && memcmp(resp + rl - 4, "\r\n\r\n", 4) == 0) break;
    }
    resp[rl] = 0;
    return 0;
}

static int header_location(const char *resp, char *out, size_t n)
{
    const char *loc = strcasestr(resp, "\r\nLocation:");
    if (!loc) return 0;
    loc += 11;
    while (*loc == ' ') loc++;
    snprintf(out, n, "%.*s", (int)strcspn(loc, "\r\n"), loc);
    return 1;
}

/* Makes a relative redirect absolute. */
static void resolve_redirect(char *loc, size_t n, const char *host, int port, int tls)
{
    if (loc[0] == '/') {
        char tmp[600];
        snprintf(tmp, sizeof tmp, "%s://%s:%d%s", tls ? "https" : "http", host, port, loc);
        snprintf(loc, n, "%s", tmp);
    }
}

/* ---------- WebSocket ---------- */

typedef struct out_msg { struct out_msg *next; size_t len; uint8_t data[]; } out_msg;

struct ws_conn {
    stream s;
    pthread_mutex_t q_lock;
    out_msg *q_head, *q_tail;
    uint8_t *buf;
    size_t cap;
};

static ws_conn *ws_connect_once(const char *host, int port, const char *path, int tls, char *err, size_t errlen,
                                char *redir, size_t redirlen)
{
    stream s;
    if (open_stream(&s, host, port, tls, err, errlen) < 0) return NULL;

    uint8_t key[16];
    char key64[32], req[1200], hosthdr[300];
    random_bytes(key, 16);
    base64(key, 16, key64);
    if ((!tls && port == 80) || (tls && port == 443)) snprintf(hosthdr, sizeof hosthdr, "%s", host);
    else snprintf(hosthdr, sizeof hosthdr, "%s:%d", host, port);
    int n = snprintf(req, sizeof req,
                     "GET %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Key: %s\r\n"
                     "Sec-WebSocket-Version: 13\r\n"
                     "User-Agent: RG35XX-SDR/0.3\r\n"
                     "\r\n",
                     path, hosthdr, key64);
    char resp[4096];
    if (write_full(&s, req, (size_t)n) < 0 || read_headers(&s, resp, sizeof resp) < 0) {
        snprintf(err, errlen, "handshake: no response");
        close_stream(&s);
        return NULL;
    }
    if (getenv("KIWI_DEBUG")) fprintf(stderr, "[ws %s:%d%s] response:\n%s", host, port, path, resp);
    if (strncmp(resp, "HTTP/1.1 101", 12) != 0 && strncmp(resp, "HTTP/1.0 101", 12) != 0) {
        if (redir && header_location(resp, redir, redirlen)) resolve_redirect(redir, redirlen, host, port, tls);
        char *eol = strstr(resp, "\r\n");
        if (eol) *eol = 0;
        snprintf(err, errlen, "server said: %.60s", resp);
        close_stream(&s);
        return NULL;
    }

    ws_conn *c = calloc(1, sizeof *c);
    c->s = s;
    pthread_mutex_init(&c->q_lock, NULL);
    return c;
}

ws_conn *ws_connect(const char *host, int port, const char *path, int tls, char *err, size_t errlen)
{
    char h[256], p[512];
    snprintf(h, sizeof h, "%s", host);
    snprintf(p, sizeof p, "%s", path);
    for (int hop = 0; hop < 4; hop++) {
        char redir[600] = "";
        ws_conn *c = ws_connect_once(h, port, p, tls, err, errlen, redir, sizeof redir);
        if (c || !redir[0]) return c;
        if (!url_split(redir, h, sizeof h, &port, p, sizeof p, &tls)) {
            snprintf(err, errlen, "unsupported redirect: %.60s", redir);
            return NULL;
        }
    }
    snprintf(err, errlen, "too many redirects");
    return NULL;
}

static uint8_t *build_frame(int opcode, const uint8_t *payload, size_t len, size_t *outlen)
{
    uint8_t hdr[14], mask[4];
    size_t h = 0;
    hdr[h++] = (uint8_t)(0x80 | opcode);
    if (len < 126) {
        hdr[h++] = (uint8_t)(0x80 | len);
    } else if (len < 65536) {
        hdr[h++] = 0x80 | 126;
        hdr[h++] = (uint8_t)(len >> 8);
        hdr[h++] = (uint8_t)len;
    } else {
        hdr[h++] = 0x80 | 127;
        for (int i = 7; i >= 0; i--) hdr[h++] = (uint8_t)((uint64_t)len >> (8 * i));
    }
    random_bytes(mask, 4);
    memcpy(hdr + h, mask, 4);
    h += 4;
    uint8_t *buf = malloc(h + len);
    if (!buf) return NULL;
    memcpy(buf, hdr, h);
    for (size_t i = 0; i < len; i++) buf[h + i] = payload[i] ^ mask[i & 3];
    *outlen = h + len;
    return buf;
}

static int send_now(ws_conn *c, int opcode, const uint8_t *payload, size_t len)
{
    size_t n;
    uint8_t *f = build_frame(opcode, payload, len, &n);
    if (!f) return -1;
    int r = write_full(&c->s, f, n);
    free(f);
    return r;
}

int ws_send_text(ws_conn *c, const char *text)
{
    if (!c) return -1;
    size_t len = strlen(text);
    out_msg *m = malloc(sizeof *m + len);
    if (!m) return -1;
    m->next = NULL;
    m->len = len;
    memcpy(m->data, text, len);
    pthread_mutex_lock(&c->q_lock);
    if (c->q_tail) c->q_tail->next = m;
    else c->q_head = m;
    c->q_tail = m;
    pthread_mutex_unlock(&c->q_lock);
    return 0;
}

static int flush_queue(ws_conn *c)
{
    for (;;) {
        pthread_mutex_lock(&c->q_lock);
        out_msg *m = c->q_head;
        if (m) {
            c->q_head = m->next;
            if (!c->q_head) c->q_tail = NULL;
        }
        pthread_mutex_unlock(&c->q_lock);
        if (!m) return 0;
        int r = send_now(c, 1, m->data, m->len);
        free(m);
        if (r < 0) return -1;
    }
}

/* Waits until a frame starts arriving, sending queued messages meanwhile. */
static int wait_readable(ws_conn *c)
{
    time_t start = mono_s();
    for (;;) {
        if (flush_queue(c) < 0) return -1;
        if (c->s.ssl && tls_pending(c->s.ssl) > 0) return 0;
        struct pollfd p = { c->s.fd, POLLIN, 0 };
        int r = poll(&p, 1, 40);
        if (r > 0) return (p.revents & (POLLIN | POLLHUP | POLLERR)) ? 0 : -1;
        if (r < 0 && errno != EINTR) return -1;
        if (mono_s() - start > RECV_TIMEOUT_S) return -1;
    }
}

int ws_recv(ws_conn *c, const uint8_t **data, size_t *len)
{
    size_t total = 0;
    int msg_op = -1;

    for (;;) {
        if (wait_readable(c) < 0) return -1;
        uint8_t h[2];
        if (read_full(&c->s, h, 2) < 0) return -1;
        int fin = h[0] & 0x80;
        int op = h[0] & 0x0f;
        int masked = h[1] & 0x80;
        uint64_t plen = h[1] & 0x7f;
        if (plen == 126) {
            uint8_t e[2];
            if (read_full(&c->s, e, 2) < 0) return -1;
            plen = ((uint64_t)e[0] << 8) | e[1];
        } else if (plen == 127) {
            uint8_t e[8];
            if (read_full(&c->s, e, 8) < 0) return -1;
            plen = 0;
            for (int i = 0; i < 8; i++) plen = (plen << 8) | e[i];
        }
        uint8_t mk[4] = { 0, 0, 0, 0 };
        if (masked && read_full(&c->s, mk, 4) < 0) return -1;

        if (op >= 8) { /* control frame */
            uint8_t ctl[125];
            if (plen > sizeof ctl) return -1;
            if (read_full(&c->s, ctl, (size_t)plen) < 0) return -1;
            if (masked)
                for (size_t i = 0; i < plen; i++) ctl[i] ^= mk[i & 3];
            if (op == 8) return 0;                               /* close */
            if (op == 9) send_now(c, 10, ctl, (size_t)plen);     /* ping -> pong */
            continue;
        }

        if (op != 0) {
            msg_op = op;
            total = 0;
        }
        if (total + plen > WS_MAX_MSG) return -1;
        if (total + plen + 1 > c->cap) {
            size_t nc = (total + plen + 1) * 2;
            uint8_t *nb = realloc(c->buf, nc);
            if (!nb) return -1;
            c->buf = nb;
            c->cap = nc;
        }
        if (read_full(&c->s, c->buf + total, (size_t)plen) < 0) return -1;
        if (masked)
            for (size_t i = 0; i < plen; i++) c->buf[total + i] ^= mk[i & 3];
        total += (size_t)plen;

        if (fin && msg_op > 0) {
            c->buf[total] = 0; /* convenience terminator for text */
            *data = c->buf;
            *len = total;
            return msg_op;
        }
    }
}

void ws_shutdown(ws_conn *c)
{
    if (c) shutdown(c->s.fd, SHUT_RDWR);
}

void ws_close(ws_conn *c)
{
    if (!c) return;
    close_stream(&c->s);
    out_msg *m = c->q_head;
    while (m) {
        out_msg *n = m->next;
        free(m);
        m = n;
    }
    pthread_mutex_destroy(&c->q_lock);
    free(c->buf);
    free(c);
}

/* ---------- HTTP GET ---------- */

int http_get(const char *host, int port, const char *path, int tls, char **out, size_t *outlen,
             volatile long *progress, char *err, size_t errlen)
{
    return http_get_ex(host, port, path, tls, out, outlen, progress, err, errlen, NULL, 0);
}

int http_get_ex(const char *host, int port, const char *path, int tls, char **out, size_t *outlen,
                volatile long *progress, char *err, size_t errlen, char *date_out, size_t date_len)
{
    if (date_out && date_len) date_out[0] = 0;
    char h[256], p[512];
    snprintf(h, sizeof h, "%s", host);
    snprintf(p, sizeof p, "%s", path);
    *out = NULL;
    *outlen = 0;
    for (int hop = 0; hop < 4; hop++) {
        stream s;
        if (open_stream(&s, h, port, tls, err, errlen) < 0) return -1;
        char req[1024];
        int n = snprintf(req, sizeof req,
                         "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: RG35XX-SDR/0.3\r\nConnection: close\r\n\r\n", p, h);
        if (write_full(&s, req, (size_t)n) < 0) {
            snprintf(err, errlen, "send failed");
            close_stream(&s);
            return -1;
        }
        size_t cap = 1 << 20, len = 0;
        char *buf = malloc(cap + 1);
        for (;;) {
            if (len == cap) {
                cap *= 2;
                char *nb = realloc(buf, cap + 1);
                if (!nb) { free(buf); close_stream(&s); snprintf(err, errlen, "out of memory"); return -1; }
                buf = nb;
            }
            int r = s_read(&s, buf + len, cap - len);
            if (r < 0 && !s.ssl) { free(buf); close_stream(&s); snprintf(err, errlen, "download timed out"); return -1; }
            if (r <= 0) break; /* TLS: close_notify or EOF ends the body */
            len += (size_t)r;
            if (progress) *progress = (long)len;
        }
        close_stream(&s);
        buf[len] = 0;
        char *body = strstr(buf, "\r\n\r\n");
        if (!body) { free(buf); snprintf(err, errlen, "bad HTTP response"); return -1; }
        int code = 0;
        sscanf(buf, "HTTP/%*s %d", &code);
        if (code >= 300 && code < 400) {
            char url[600];
            *body = 0;
            int have = header_location(buf, url, sizeof url);
            free(buf);
            if (!have) { snprintf(err, errlen, "redirect without location"); return -1; }
            resolve_redirect(url, sizeof url, h, port, tls);
            if (!url_split(url, h, sizeof h, &port, p, sizeof p, &tls)) {
                snprintf(err, errlen, "unsupported redirect: %.50s", url);
                return -1;
            }
            continue;
        }
        if (code != 200) { free(buf); snprintf(err, errlen, "HTTP error %d", code); return -1; }
        if (date_out && date_len) {
            *body = 0; /* headers only */
            const char *d = strcasestr(buf, "\r\nDate:");
            if (d) {
                d += 7;
                while (*d == ' ') d++;
                snprintf(date_out, date_len, "%.*s", (int)strcspn(d, "\r\n"), d);
            }
            *body = '\r';
        }
        body += 4;
        size_t blen = len - (size_t)(body - buf);
        memmove(buf, body, blen);
        buf[blen] = 0;
        *out = buf;
        *outlen = blen;
        return 0;
    }
    snprintf(err, errlen, "too many redirects");
    return -1;
}

/* ---------- HTTP POST (no redirects) ---------- */

/* Undoes "Transfer-Encoding: chunked" in place. Returns the new length. */
static size_t unchunk(char *b, size_t len)
{
    size_t r = 0, w = 0;
    while (r < len) {
        char *e;
        unsigned long n = strtoul(b + r, &e, 16);
        char *nl = strstr(b + r, "\r\n");
        if (!nl || e == b + r) break;
        r = (size_t)(nl - b) + 2;
        if (!n || r + n > len) break;
        memmove(b + w, b + r, n);
        w += n;
        r += n + 2;
    }
    b[w] = 0;
    return w;
}

int http_post(const char *host, int port, const char *path, int tls, const char *headers,
              const char *body, size_t bodylen, char **out, size_t *outlen, int *status, char *err, size_t errlen)
{
    return http_request("POST", host, port, path, tls, headers, body, bodylen, out, outlen, status, err, errlen);
}

int http_request(const char *method, const char *host, int port, const char *path, int tls, const char *headers,
                 const char *body, size_t bodylen, char **out, size_t *outlen, int *status, char *err, size_t errlen)
{
    *out = NULL;
    *outlen = 0;
    if (status) *status = 0;
    stream s;
    if (open_stream(&s, host, port, tls, err, errlen) < 0) return -1;
    size_t rq = strlen(path) + strlen(host) + (headers ? strlen(headers) : 0) + 256;
    char *req = malloc(rq);
    if (!req) { close_stream(&s); snprintf(err, errlen, "out of memory"); return -1; }
    char clen[48] = "";
    if (strcmp(method, "GET")) snprintf(clen, sizeof clen, "Content-Length: %zu\r\n", bodylen);
    const char *ua = headers && strcasestr(headers, "User-Agent:") ? "" : "User-Agent: RG35XX-SDR/0.3\r\n";
    int n = snprintf(req, rq, "%s %s HTTP/1.0\r\nHost: %s\r\n%s%s%sConnection: close\r\n\r\n",
                     method, path, host, ua, headers ? headers : "", clen);
    int bad = write_full(&s, req, (size_t)n) < 0 || (bodylen && write_full(&s, body, bodylen) < 0);
    free(req);
    if (bad) {
        snprintf(err, errlen, "send failed");
        close_stream(&s);
        return -1;
    }
    size_t cap = 1 << 16, len = 0;
    char *buf = malloc(cap + 1);
    if (!buf) { close_stream(&s); snprintf(err, errlen, "out of memory"); return -1; }
    for (;;) {
        if (len == cap) {
            cap *= 2;
            char *nb = realloc(buf, cap + 1);
            if (!nb) { free(buf); close_stream(&s); snprintf(err, errlen, "out of memory"); return -1; }
            buf = nb;
        }
        int r = s_read(&s, buf + len, cap - len);
        if (r < 0 && !s.ssl) { free(buf); close_stream(&s); snprintf(err, errlen, "no answer (timed out)"); return -1; }
        if (r <= 0) break;
        len += (size_t)r;
    }
    close_stream(&s);
    buf[len] = 0;
    char *bstart = strstr(buf, "\r\n\r\n");
    if (!bstart) { free(buf); snprintf(err, errlen, len ? "bad HTTP response" : "no answer"); return -1; }
    int code = 0;
    sscanf(buf, "HTTP/%*s %d", &code);
    if (status) *status = code;
    *bstart = 0;
    int chunked = strcasestr(buf, "\r\nTransfer-Encoding: chunked") != NULL;
    bstart += 4;
    size_t blen = len - (size_t)(bstart - buf);
    memmove(buf, bstart, blen);
    buf[blen] = 0;
    if (chunked) blen = unchunk(buf, blen);
    *out = buf;
    *outlen = blen;
    if (code != 200) { snprintf(err, errlen, "HTTP error %d", code); return -1; }
    return 0;
}

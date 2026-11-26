#include "tls.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>

typedef struct ssl_st SSL;
typedef struct ssl_ctx_st SSL_CTX;
typedef struct ssl_method_st SSL_METHOD;

static const SSL_METHOD *(*p_TLS_client_method)(void);
static SSL_CTX *(*p_SSL_CTX_new)(const SSL_METHOD *);
static SSL *(*p_SSL_new)(SSL_CTX *);
static int (*p_SSL_set_fd)(SSL *, int);
static long (*p_SSL_ctrl)(SSL *, int, long, void *);
static int (*p_SSL_connect)(SSL *);
static int (*p_SSL_read)(SSL *, void *, int);
static int (*p_SSL_write)(SSL *, const void *, int);
static int (*p_SSL_pending)(const SSL *);
static int (*p_SSL_shutdown)(SSL *);
static void (*p_SSL_free)(SSL *);

static SSL_CTX *ctx;
static int ok;
static pthread_once_t once = PTHREAD_ONCE_INIT;

#define SSL_CTRL_SET_TLSEXT_HOSTNAME 55

static void load(void)
{
    static const char *names[] = { "libssl.so.3", "libssl.so.1.1", "libssl.so", NULL };
    void *h = NULL;
    for (int i = 0; names[i] && !h; i++) h = dlopen(names[i], RTLD_NOW);
    if (!h) {
        fprintf(stderr, "tls: libssl not found (%s)\n", dlerror());
        return;
    }
#define SYM(n) if (!(*(void **)&p_##n = dlsym(h, #n))) { fprintf(stderr, "tls: missing %s\n", #n); return; }
    SYM(TLS_client_method) SYM(SSL_CTX_new) SYM(SSL_new) SYM(SSL_set_fd) SYM(SSL_ctrl)
    SYM(SSL_connect) SYM(SSL_read) SYM(SSL_write) SYM(SSL_pending) SYM(SSL_shutdown) SYM(SSL_free)
#undef SYM
    ctx = p_SSL_CTX_new(p_TLS_client_method());
    ok = ctx != NULL;
    fprintf(stderr, "tls: %s\n", ok ? "available" : "init failed");
}

int tls_available(void)
{
    pthread_once(&once, load);
    return ok;
}

void *tls_open(int fd, const char *host, char *err, size_t errlen)
{
    if (!tls_available()) {
        snprintf(err, errlen, "HTTPS not available (no OpenSSL)");
        return NULL;
    }
    SSL *s = p_SSL_new(ctx);
    if (!s) {
        snprintf(err, errlen, "TLS: SSL_new failed");
        return NULL;
    }
    p_SSL_set_fd(s, fd);
    p_SSL_ctrl(s, SSL_CTRL_SET_TLSEXT_HOSTNAME, 0, (void *)host);
    if (p_SSL_connect(s) != 1) {
        snprintf(err, errlen, "TLS handshake failed");
        p_SSL_free(s);
        return NULL;
    }
    return s;
}

int tls_read(void *s, void *buf, int n) { return p_SSL_read(s, buf, n); }
int tls_write(void *s, const void *buf, int n) { return p_SSL_write(s, buf, n); }
int tls_pending(void *s) { return p_SSL_pending(s); }

void tls_close(void *s)
{
    if (!s) return;
    p_SSL_shutdown(s);
    p_SSL_free(s);
}

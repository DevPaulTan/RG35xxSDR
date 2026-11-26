/* TLS via the system OpenSSL, loaded at runtime (dlopen) so the app still runs
 * without it. Certificates are not verified: only public receiver data is fetched. */
#ifndef TLS_H
#define TLS_H

#include <stddef.h>

int tls_available(void);
void *tls_open(int fd, const char *host, char *err, size_t errlen);
int tls_read(void *s, void *buf, int n);        /* <=0 on error/close */
int tls_write(void *s, const void *buf, int n); /* <=0 on error */
int tls_pending(void *s);
void tls_close(void *s);

#endif

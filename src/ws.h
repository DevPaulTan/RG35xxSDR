/* Minimal WebSocket client (RFC 6455) and HTTP GET, plain or TLS. */
#ifndef WS_H
#define WS_H

#include <stddef.h>
#include <stdint.h>

typedef struct ws_conn ws_conn;

/* Connects and performs the HTTP upgrade (follows redirects, incl. http->https).
 * Returns NULL and fills err on failure. */
ws_conn *ws_connect(const char *host, int port, const char *path, int tls, char *err, size_t errlen);

/* Receives one complete message. *data points to an internal buffer valid until the
 * next call. Returns opcode (1 text, 2 binary), 0 on clean close, -1 on error.
 * Queued outgoing messages are sent from inside this call, so only one thread
 * ever touches the socket (required for TLS). */
int ws_recv(ws_conn *c, const uint8_t **data, size_t *len);

/* Queues a text frame. Thread-safe. Returns 0 on success. */
int ws_send_text(ws_conn *c, const char *text);

/* Unblocks a thread sitting in ws_recv (it will return -1). */
void ws_shutdown(ws_conn *c);

/* Closes the socket and frees the connection. */
void ws_close(ws_conn *c);

/* Opens a TCP connection with timeouts. Returns fd or -1. */
int net_connect(const char *host, int port, char *err, size_t errlen);

/* HTTP(S) GET (follows redirects). On success *out is a malloc'd,
 * NUL-terminated body. progress (optional) receives bytes read so far. */
int http_get(const char *host, int port, const char *path, int tls, char **out, size_t *outlen,
             volatile long *progress, char *err, size_t errlen);

/* Same, and also returns the server's "Date:" header (current UTC time). */
int http_get_ex(const char *host, int port, const char *path, int tls, char **out, size_t *outlen,
                volatile long *progress, char *err, size_t errlen, char *date_out, size_t date_len);

/* HTTP(S) POST. headers = extra header lines, each ending in "\r\n" (or NULL).
 * On return *out (if not NULL) is the malloc'd body, also for error statuses;
 * status receives the HTTP code. Returns 0 only for 200. */
int http_post(const char *host, int port, const char *path, int tls, const char *headers,
              const char *body, size_t bodylen, char **out, size_t *outlen, int *status, char *err, size_t errlen);

/* Same with any method ("GET" sends no body / Content-Length). No redirects. */
int http_request(const char *method, const char *host, int port, const char *path, int tls, const char *headers,
                 const char *body, size_t bodylen, char **out, size_t *outlen, int *status, char *err, size_t errlen);

/* Splits "http(s)://host[:port]/path" or "ws(s)://...". Returns 0 on failure. */
int url_split(const char *url, char *host, size_t hn, int *port, char *path, size_t pn, int *tls);

#endif

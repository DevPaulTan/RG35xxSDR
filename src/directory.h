/* Public receiver directories (downloaded over Wi-Fi, cached on the SD card). */
#ifndef DIRECTORY_H
#define DIRECTORY_H

#include <pthread.h>
#include <time.h>

typedef enum { NET_KIWI, NET_OWRX, NET_RTL /* local dongle, not in any list */,
               NET_SPY /* Airspy SpyServer: raw I/Q over TCP, demodulated here like the dongle */ } net_type;

typedef struct {
    net_type type;
    char name[80];
    char loc[56];
    char country[25];     /* from GPS position; "" if unknown */
    char ant[56];
    char host[128];
    int port;
    int tls;              /* https receiver */
    char path[64];        /* OpenWebRX: base path ("/" normally) */
    char version[16];     /* OpenWebRX version, if known */
    int users, users_max; /* -1 if unknown */
    int snr;              /* -1 if unknown */
    int has_pos;
    double lat, lon, dist_km; /* dist_km = -1 when unknown */
    char bands[40];       /* short human-readable range, e.g. "0-30 MHZ" */
    char device[16];      /* SpyServer: "AirspyOne", "AirspyHF+", "RTL-SDR" */
    long long fmin, fmax; /* SpyServer: tuning range in Hz (0 = unknown) */
    int full_control;     /* SpyServer: the server lets a client move the device itself */
} dir_entry;

typedef enum { DIR_EMPTY, DIR_LOADING, DIR_READY, DIR_ERROR } dir_state;

typedef struct {
    net_type type;
    pthread_mutex_t m;
    dir_entry *e;
    int n;
    dir_state state;
    char msg[120];
    volatile long bytes;
    time_t fetched;
    pthread_t thr;
    int thr_running;
    double my_lat, my_lon;
} directory;

void dir_init(directory *d, net_type type);

/* Loads the cached copy (if any) and starts a background download when the
 * cache is missing or older than max_age_s (or always, if force). */
void dir_refresh(directory *d, double my_lat, double my_lon, int force, int max_age_s);

/* Loads the cached copy from the SD card if nothing is loaded yet (no download). */
void dir_load_cache(directory *d);

/* Recomputes distances from a new home position and re-sorts. */
void dir_resort(directory *d, double my_lat, double my_lon);

/* Must be called from the UI thread before reading d->e / d->n. */
void dir_lock(directory *d);
void dir_unlock(directory *d);

/* Parsers (exposed for testing). Return count. */
int dir_parse_kiwi(const char *text, dir_entry **out, double my_lat, double my_lon);
int dir_parse_owrx(const char *text, dir_entry **out, double my_lat, double my_lon);
int dir_parse_spy(const char *text, dir_entry **out, double my_lat, double my_lon);

#endif

/* Wi-Fi, Bluetooth, Bluetooth audio and device-clock control for the Settings
 * pages. Everything slow (nmcli, bluetoothctl, NTP) runs on one background
 * worker thread; the UI queues requests and reads a snapshot of the state.
 *
 * On the RG35XX Plus stock firmware the app runs as root, NetworkManager owns
 * Wi-Fi (nmcli) and BlueZ 5.66 owns Bluetooth (bluetoothctl). Bluetooth sound
 * uses a private PulseAudio with the Bluetooth module shipped in the app's
 * pulse-bt/ folder (it runs only while the app runs); the app plays to its
 * bluez_sink through libpulse-simple. */
#ifndef NETCTL_H
#define NETCTL_H

#include <time.h>

#define NC_MAX_WIFI 16
#define NC_MAX_BT 24

typedef struct {
    char name[64];  /* NetworkManager connection name */
    char ssid[64];
    int signal;     /* 0..100, -1 = not in range */
    int active;
} nc_wifi;

typedef struct {
    char mac[18];
    char name[48];
    int paired, connected, audio; /* audio = headphones / speaker (A2DP sink) */
    int airpods;                  /* Apple AirPods (battery / noise control page) */
    int battery;                  /* % reported to BlueZ (speakers, headsets), -1 unknown */
} nc_bt;

typedef struct {
    int has_wifi, has_bt;  /* control tools found */
    int wifi_on;           /* 1 on, 0 off, -1 unknown yet */
    char wifi_active[64];  /* connection in use ("" none) */
    int nwifi;
    nc_wifi wifi[NC_MAX_WIFI];
    int bt_on;             /* 1 on, 0 off, -1 unknown yet */
    int nbt;
    nc_bt bt[NC_MAX_BT];
    int scanning;          /* Bluetooth scan running */
    int busy;              /* a request is running */
    char busy_msg[80];
    int btaudio;           /* our Bluetooth PulseAudio running */
    int btaudio_files;     /* pulse-bt/ folder present */
    int btaudio_policy;    /* D-Bus permission file installed */
    char audio_mac[18];    /* connected Bluetooth audio device ("" none) */
    char audio_name[48];
    int audio_airpods;     /* the audio device is AirPods */
    int audio_battery;     /* its battery from BlueZ, -1 unknown */
    unsigned msg_seq;      /* bumps with each new message */
    char msg[110];
    unsigned net_seq;      /* bumps when Wi-Fi (re)connects: reconnect the radio */
    int time_synced;       /* device clock set from the internet this run */
    int ntp_ok;            /* an NTP server answered this run */
    double ntp_offset;     /* NTP time minus the device clock (s); ~0 once the clock was set */
    char ntp_server[40];   /* the server that answered */
} nc_state;

enum {
    NC_WIFI_REFRESH, NC_WIFI_RESCAN, NC_WIFI_ON, NC_WIFI_OFF, NC_WIFI_CONNECT, /* arg: connection name */
    NC_BT_REFRESH, NC_BT_ON, NC_BT_OFF, NC_BT_SCAN,
    NC_BT_TAP,        /* arg: MAC. new -> pair + connect, paired -> connect, connected -> disconnect */
    NC_BT_REMOVE,     /* arg: MAC. forget the pairing */
    NC_BT_AUTOCONNECT,/* arg: MAC. at start: quietly reconnect the last audio device */
    NC_BTAUDIO_REMOVE,/* stop bluealsa, delete the D-Bus permission file */
    NC_TIME_SYNC,     /* set the device clock from NTP */
    NC_SET_TZ,        /* arg: time zone name (e.g. "Asia/Manila"): set the device time zone */
    NC_BT_AUDIO,      /* arg: MAC of a connected audio device: start bluealsa + make its audio stream exist */
    NC_BT_BATTERY,    /* arg: MAC. read the device's battery level again */
};

void nc_init(const char *appdir);
void nc_shutdown(void);
void nc_get(nc_state *out);
/* Queues a request; refreshes already queued are not added twice. */
void nc_request(int what, const char *arg);
/* Asks NTP for the time on its own thread (never waits behind Wi-Fi / Bluetooth
 * jobs); set_clock = also correct the device clock. Ignored while one runs. */
void nc_time_check(int set_clock);
/* Sets the device clock now (fallback when NTP fails); returns 0 on success. */
int nc_set_clock(time_t utc);
/* PulseAudio server to play Bluetooth audio through ("unix:..."), or NULL if not running. */
const char *nc_pulse_server(void);
/* One volume: mac = Bluetooth output in use ("" / NULL = speaker); the headphones
 * get the app volume, nc_hp_volume_set changes it, and nc_hp_volume_changed returns
 * a volume changed on the headphones (stem swipe) since *seq, else -1. */
/* Current UTC offset (seconds east, daylight saving included) of a time zone
 * like "Europe/Rome", from the system's zoneinfo. 0 = OK, -1 = unknown. */
int nc_tz_offset(const char *tz, long *offset);
void nc_hp_route(const char *mac);
void nc_hp_volume_set(int pct);
int nc_hp_volume_changed(unsigned *seq);

#endif

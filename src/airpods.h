/* AirPods extras over Apple's accessory protocol (AAP): battery levels, ear
 * detection and noise control (Off / Noise Cancellation / Transparency /
 * Adaptive). Own implementation from the packet layouts documented by the
 * LibrePods project and tyalie/AAP-Protocol-Defintion (no code copied).
 *
 * Runs on its own thread: an L2CAP channel (PSM 0x1001) next to the audio
 * link. Unofficial protocol - an AirPods firmware update may change it. */
#ifndef AIRPODS_H
#define AIRPODS_H

/* AirPods list this vendor UUID in their BlueZ UUIDs */
#define AIRPODS_UUID "74ec2172-0bad-4d01-8f77-997b2be0722a"

enum { AP_MODE_UNKNOWN = 0, AP_MODE_OFF = 1, AP_MODE_ANC = 2, AP_MODE_TRANSPARENCY = 3, AP_MODE_ADAPTIVE = 4 };
enum { AP_EAR_UNKNOWN = -1, AP_EAR_IN = 0, AP_EAR_OUT = 1, AP_EAR_CASE = 2 };

typedef struct {
    int running;          /* thread started for mac */
    int linked;           /* AAP channel up and answering */
    char mac[18];
    int left, right, box; /* battery % or -1 unknown */
    int left_chg, right_chg, box_chg;
    int ear1, ear2;       /* primary / secondary bud: AP_EAR_* */
    int mode;             /* AP_MODE_* */
    int ca;               /* conversation awareness: 1 on, 0 off, -1 unknown */
    char model[16];       /* e.g. "A3048" */
    char status[64];      /* "Connecting...", errors */
} ap_state;

void ap_start(const char *mac); /* no-op if already running for mac */
void ap_stop(void);
void ap_get(ap_state *out);
void ap_set_mode(int mode);     /* AP_MODE_OFF .. AP_MODE_ADAPTIVE */
void ap_set_ca(int on);         /* conversation awareness on / off */
const char *ap_mode_name(int mode);

#endif

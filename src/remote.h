/* Remote access (Settings > Debugging):
 *  - SSH server: bundled dropbear (ssh/ folder), key login only, port 22 (2222 if 22 is taken).
 *    Keys: ssh/authorized_keys next to the binary (one public key per line).
 *  - Live monitor: small web server on port 8090 (PIN protected):
 *      /                 page with the live screen, buttons and the log
 *      /screen.png       the current screen (640x480)
 *      /state            JSON (frequency, mode, receiver, menu ...)
 *      /log?from=N       log.txt from byte N (header X-Log-Size = next N)
 *      /press?b=a        press a button ("x+y" = combo, "up,up,a" = several)
 *      /restart          restart the app (launcher starts it again)
 *    Every request needs ?pin=NNNN (the PIN shown in Settings). */
#ifndef REMOTE_H
#define REMOTE_H
#include <stdint.h>

#define REMOTE_SSH_PORT 22
#define REMOTE_SSH_PORT_ALT 2222 /* when 22 is taken (the RG35XX H runs its own OpenSSH there) */
#define REMOTE_WEB_PORT 8090
#define REMOTE_RESTART_CODE 42 /* exit code: the launcher starts the app again */

void remote_init(const char *app_dir);
void remote_shutdown(void);

/* SSH server on/off. Returns 0 ok, -1 failed (message in remote_ssh_msg). */
int remote_ssh_set(int on);
int remote_ssh_running(void);
const char *remote_ssh_msg(void);
int remote_ssh_port(void); /* the port in use: 22, or REMOTE_SSH_PORT_ALT */
int remote_ssh_port_guess(void); /* ... or the one it would use if switched on now */
int remote_ssh_keys(void); /* number of keys in ssh/authorized_keys */

/* live monitor web server on/off */
int remote_web_set(int on, const char *pin);
int remote_web_running(void);

/* the device's Wi-Fi address ("" if none) */
void remote_ip(char *out, int n);

/* main thread, every frame */
void remote_frame(const uint32_t *argb, int w, int h); /* copies only when a client asked */
int remote_take_press(char *out, int n);               /* 1 = a press string was queued */
void remote_set_state(const char *json);              /* published as /state */
int remote_restart_requested(void);

/* live monitor sound (/audio): the audio thread hands over each chunk as heard (stereo
 * int16, before the device volume); does nothing while nobody listens */
void remote_audio_push(const int16_t *lr, int frames, int rate);
int remote_audio_listeners(void);

#endif

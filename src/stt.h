/* Speech to text (captions) for the radio audio.
 *
 * Runs entirely on the device with the sherpa-onnx streaming recognizer
 * (stt/libsherpa-onnx-c-api.so + libonnxruntime.so, loaded at run time) and
 * one downloaded streaming Zipformer model per language
 * (stt/models/<model>/). Words come out while they are being spoken. The
 * internet is only used to download a language. Recognition runs in its own
 * thread; the audio path only copies samples into a ring buffer. */
#ifndef STT_H
#define STT_H

#include <stddef.h>
#include <stdint.h>

typedef struct { const char *file; long long size; const char *sha256; } stt_file;

typedef struct {
    const char *name;   /* shown in the list, e.g. "English" */
    const char *model;  /* folder name in stt/models (= Hugging Face repo name) */
    const char *repo;   /* Hugging Face user/repo the files come from */
    stt_file f[4];      /* encoder, decoder, joiner, tokens.txt */
    long long bytes;    /* total download size (filled in at start) */
    int rtl;            /* right-to-left script */
} stt_lang;

enum { STT_IDLE, STT_LOADING, STT_READY, STT_FAILED };

void stt_init(void);     /* once, from the app folder */
void stt_shutdown(void);

int stt_lang_count(void);
const stt_lang *stt_lang_at(int i);
int stt_lang_find(const char *model); /* -1 = not in the list */
int stt_installed(int i);
int stt_engine_present(void);         /* the engine library is in stt/ */

/* Captions on/off and the language to use (-1 = none: unloads the model).
 * The model loads in the background (a few seconds). */
void stt_set_active(int on, int lang);
int stt_state(char *msg, size_t n); /* STT_*; msg = reason when FAILED */

/* Radio audio (any rate, mono). silent = squelch closed: fed as silence. */
void stt_feed(const int16_t *s, int n, double rate, int silent);

/* Captions: finished text (oldest first, UTF-8) and the words being heard
 * right now. Returns a counter that changes whenever either changes. */
unsigned stt_text(char *done, size_t dn, char *partial, size_t pn);
void stt_clear(void);

/* Downloads, one at a time, in the background. */
enum { STT_DL_NONE, STT_DL_GET, STT_DL_CHECK, STT_DL_UNPACK };
typedef struct {
    int phase;          /* STT_DL_* (NONE = no download running) */
    int lang;           /* language being downloaded */
    int pct;            /* download progress */
    unsigned seq;       /* changes when a download finishes or fails */
    int last_lang, last_ok;
    char last_msg[96];  /* result of the last finished download */
} stt_dl_info;

int stt_download(int lang);  /* 0 = started, -1 = another download is running */
void stt_cancel(void);
void stt_dl_get(stt_dl_info *d);
int stt_delete(int lang);    /* removes a downloaded language (0 = ok) */
long long stt_free_bytes(void);

#endif

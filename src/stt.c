/* Speech to text (captions) - see stt.h.
 *
 * Engine: sherpa-onnx (k2-fsa, Apache 2.0) streaming Zipformer transducers
 * through its C API, loaded with dlopen. Unlike the Vosk engine used before
 * (too slow on the RG35XX's Cortex-A53: 55-190 % of real time), these models
 * are built for real-time streaming on small ARM boards, and they put out
 * words while the speaker is still talking. */
#define _GNU_SOURCE
#include "stt.h"
#include "sherpa_api.h"

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define STT_DIR    "stt"
#define ENGINE_LIB "stt/libsherpa-onnx-c-api.so"
#define MODEL_DIR  "stt/models"
#define HF_URL     "https://huggingface.co/"
#define RATE       16000
#define THREADS    2   /* of the 4 cores: the radio, screen and network keep the others */

/* Streaming models from the sherpa-onnx project (k2-fsa), downloaded file by
 * file from Hugging Face; sizes and SHA-256 from the Hugging Face file list
 * (2026-11). Kroko models (Banafo) are the most accurate small streaming
 * models for their languages; the int8 ones are the fastest. */
static stt_lang langs[] = {
    { "English", "sherpa-onnx-streaming-zipformer-en-kroko-2025-08-06",
      "csukuangfj/sherpa-onnx-streaming-zipformer-en-kroko-2025-08-06",
      { { "encoder.onnx", 70092599, "d4881c57449d581e0770fd53fa66c2fdc6cd167d92ece7c715e603defc96d9d4" },
        { "decoder.onnx", 617488, "455ba38466fce8d5a57e7db68a323b684079ca4d9e1dd93a740d9b2429aae3b1" },
        { "joiner.onnx", 336817, "d406f616736350e2a7df3e39398b78eb2fc1a2ca6973a19d3853fa3227e25b52" },
        { "tokens.txt", 6310, NULL } }, 0, 0 },
    { "English (fastest)", "sherpa-onnx-streaming-zipformer-en-20M-2023-02-17",
      "csukuangfj/sherpa-onnx-streaming-zipformer-en-20M-2023-02-17",
      { { "encoder-epoch-99-avg-1.int8.onnx", 42845182, "3810755ce7c3ab26b42a8bcf39d191308fa27fb0f53358823ba46141d03b7eb3" },
        { "decoder-epoch-99-avg-1.onnx", 2092272, "45a7f940ecfb53d89fa270ad11b88b961e53a317203eb24b1c8e95ed208b0f30" },
        { "joiner-epoch-99-avg-1.int8.onnx", 259572, "e085d73b593cf9b0707f370dbd656d58327d3fe36d80d849202ef81df02cb01e" },
        { "tokens.txt", 5048, NULL } }, 0, 0 },
    /* own ATC models (SherpaATCTraining), not on Hugging Face: copied over FTP */
    { "English (ATC v1)", "sherpa-onnx-streaming-zipformer-en-atc-20M-2026-11-19",
      NULL, /* dataset only */
      { { "encoder.int8.onnx", 43063030, "dd12b57f2252e2886f0eef1116259de738e73ef78fd70e6857b8207c2881b623" },
        { "decoder.onnx", 2093081, "88b48558846fbd85dd93d37b2728951cf0ab13b647fceeb6343769bc24920023" },
        { "joiner.int8.onnx", 259417, "a6bb254b8649ec2f667f7a7ca0ce094bdcd9bc6dc7c6c268068a0881e13d21e6" },
        { "tokens.txt", 5048, NULL } }, 0, 0 },
    { "English (ATC v2)", "sherpa-onnx-streaming-zipformer-en-atc-20M-v2-2026-11-19",
      NULL, /* + soundsofatc.com recordings labelled by the Whisper ATC teacher */
      { { "encoder.int8.onnx", 43063030, "8c9fac13de310760262195ac58c8606d38972fb8bf7f1dfaaca0d0b717397fce" },
        { "decoder.onnx", 2093081, "996312eb21f5b55f42413144fbfac7ffd5d3345fbf86d5d1e624cf5e2eb8067e" },
        { "joiner.int8.onnx", 259417, "105a0f82cfd3b8532ce4bde5991ee7617d93af8557446c1f3433290f0e8e528c" },
        { "tokens.txt", 5048, NULL } }, 0, 0 },
    { "English (bigger)", "sherpa-onnx-streaming-zipformer-en-2023-06-26",
      "csukuangfj/sherpa-onnx-streaming-zipformer-en-2023-06-26",
      { { "encoder-epoch-99-avg-1-chunk-16-left-128.int8.onnx", 71083163, "563fde436d16cf7607cf408cd6b30909819d03162652ef389c2450ced3f45ac1" },
        { "decoder-epoch-99-avg-1-chunk-16-left-128.onnx", 2092621, "7bf787f90b194b307e5a4ad6a34fadb4e748304c35f78a8d66358a05b13ee6ef" },
        { "joiner-epoch-99-avg-1-chunk-16-left-128.int8.onnx", 259335, "d944208d660d67c8d72cd2acaeac971fa5ceb8c80e76c1968148846fedd6e297" },
        { "tokens.txt", 5048, NULL } }, 0, 0 },
    { "French", "sherpa-onnx-streaming-zipformer-fr-kroko-2025-08-06",
      "csukuangfj/sherpa-onnx-streaming-zipformer-fr-kroko-2025-08-06",
      { { "encoder.onnx", 70092599, "e02facae1daf6f1f13da67ea3ace7c722516d0868d1768d78c0580bc22cc0c5b" },
        { "decoder.onnx", 617488, "6aed547570e3ab5afc05429a017cedd3a056c16df3baa5703f02461cefa25bac" },
        { "joiner.onnx", 336817, "a51eec759bcdcaae2614686fa2a8b57417b2d420dd55a5a5558b388d35a9b2b6" },
        { "tokens.txt", 5415, NULL } }, 0, 0 },
    { "German", "sherpa-onnx-streaming-zipformer-de-kroko-2025-08-06",
      "csukuangfj/sherpa-onnx-streaming-zipformer-de-kroko-2025-08-06",
      { { "encoder.onnx", 70091557, "6e83993d6967ec7a3498b055b7e85ace85b5d64d1b1e8773cb29a43a11f5edb5" },
        { "decoder.onnx", 617489, "94a29592b403c53fa2231b478637da1ab4abcef7f5e46e432098416a4a3ed562" },
        { "joiner.onnx", 336817, "28356bff070aea51ab1d725a3278e81d19f9300f860d3248a7014292264df15a" },
        { "tokens.txt", 5606, NULL } }, 0, 0 },
    { "Spanish", "sherpa-onnx-streaming-zipformer-es-kroko-2025-08-06",
      "csukuangfj/sherpa-onnx-streaming-zipformer-es-kroko-2025-08-06",
      { { "encoder.onnx", 154878102, "2d9f5ef87d1a5257f8a6687e21501c56f3aa2fcbfcfab9364dcc4ce4e06ae81b" },
        { "decoder.onnx", 617488, "d4ce176b94b25f7acc88717bc3f704fcf5d6e131aaac2e0cabab3885541181ee" },
        { "joiner.onnx", 336817, "dae35df88d676e320fcdb99217328e66dcf722bf11b0f2459e14ddb5b982ded5" },
        { "tokens.txt", 6385, NULL } }, 0, 0 },
    { "Russian", "sherpa-onnx-streaming-zipformer-small-ru-vosk-int8-2025-08-16",
      "csukuangfj/sherpa-onnx-streaming-zipformer-small-ru-vosk-int8-2025-08-16",
      { { "encoder.int8.onnx", 26214060, "e0db705e94ec35d803b1df4f40cda23d064e1142977c80ab288430b109777a9d" },
        { "decoder.onnx", 2093080, "89b3088a9e20e1ef7f2e85ce1a3478afe6a9c4ac57369cabcc4beb8e95328ea0" },
        { "joiner.int8.onnx", 259417, "b55784b071ab7512eab4c7c44e4f5478284ef33c83562cc6a249b972515a31e5" },
        { "tokens.txt", 6388, NULL } }, 0, 0 },
    { "Chinese (Mandarin)", "sherpa-onnx-streaming-zipformer-zh-14M-2023-02-23",
      "csukuangfj/sherpa-onnx-streaming-zipformer-zh-14M-2023-02-23",
      { { "encoder-epoch-99-avg-1.int8.onnx", 21621684, "1c556ea57cec304e55ec4b72e52c1cc098bb01476ed7d90f3de939fe126487b1" },
        { "decoder-epoch-99-avg-1.onnx", 7509745, "5ee0f03a2768ff1d5c83ef3a493243c7935d316cd41280037b14783a3467cc78" },
        { "joiner-epoch-99-avg-1.int8.onnx", 1795562, "a7cf9d82757bdcf786059454495a9ca95e4bd7347f72473fc08d794475c36169" },
        { "tokens.txt", 48697, NULL } }, 0, 0 },
};
#define NLANG (int)(sizeof langs / sizeof langs[0])

int stt_lang_count(void) { return NLANG; }
const stt_lang *stt_lang_at(int i) { return i >= 0 && i < NLANG ? &langs[i] : NULL; }

int stt_lang_find(const char *model)
{
    if (!model || !*model) return -1;
    for (int i = 0; i < NLANG; i++)
        if (!strcmp(langs[i].model, model)) return i;
    return -1;
}

static void model_path(int i, char *out, size_t n) { snprintf(out, n, MODEL_DIR "/%s", langs[i].model); }

int stt_installed(int i)
{
    if (i < 0 || i >= NLANG) return 0;
    char p[300], q[340];
    model_path(i, p, sizeof p);
    snprintf(q, sizeof q, "%s/.complete", p); /* written after every file was checked */
    return access(q, R_OK) == 0;
}

int stt_engine_present(void) { return access(ENGINE_LIB, R_OK) == 0; }

long long stt_free_bytes(void)
{
    struct statvfs v;
    if (statvfs(".", &v) != 0) return -1;
    return (long long)v.f_bavail * (long long)v.f_frsize;
}

static int rm_cb(const char *p, const struct stat *sb, int flag, struct FTW *f)
{
    (void)sb; (void)flag; (void)f;
    return remove(p);
}
static void rm_rf(const char *p) { nftw(p, rm_cb, 16, FTW_DEPTH | FTW_PHYS); }

/* ------------------------------------------------------------------ engine (dlopen) */

static struct {
    void *lib;
    const SherpaOnnxOnlineRecognizer *(*create)(const SherpaOnnxOnlineRecognizerConfig *);
    void (*destroy)(const SherpaOnnxOnlineRecognizer *);
    const SherpaOnnxOnlineStream *(*stream_new)(const SherpaOnnxOnlineRecognizer *);
    void (*stream_free)(const SherpaOnnxOnlineStream *);
    void (*accept)(const SherpaOnnxOnlineStream *, int32_t, const float *, int32_t);
    int32_t (*ready)(const SherpaOnnxOnlineRecognizer *, const SherpaOnnxOnlineStream *);
    void (*decode)(const SherpaOnnxOnlineRecognizer *, const SherpaOnnxOnlineStream *);
    const SherpaOnnxOnlineRecognizerResult *(*result)(const SherpaOnnxOnlineRecognizer *, const SherpaOnnxOnlineStream *);
    void (*result_free)(const SherpaOnnxOnlineRecognizerResult *);
    int32_t (*endpoint)(const SherpaOnnxOnlineRecognizer *, const SherpaOnnxOnlineStream *);
    void (*reset)(const SherpaOnnxOnlineRecognizer *, const SherpaOnnxOnlineStream *);
    const char *(*version)(void);
} sh;

static int engine_load(char *err, size_t en)
{
    if (sh.lib) return 1;
    char cwd[400], p[480];
    if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, ".");
    /* the library finds libonnxruntime.so next to itself ($ORIGIN rpath) */
    snprintf(p, sizeof p, "%s/" ENGINE_LIB, cwd);
    void *h = dlopen(p, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        fprintf(stderr, "[stt] dlopen %s: %s\n", p, dlerror());
        snprintf(err, en, "Speech engine missing (stt folder)");
        return 0;
    }
#define SYM(f, name) do { *(void **)&sh.f = dlsym(h, name); if (!sh.f) { \
        snprintf(err, en, "Speech engine too old (%s)", name); dlclose(h); return 0; } } while (0)
    SYM(create, "SherpaOnnxCreateOnlineRecognizer");
    SYM(destroy, "SherpaOnnxDestroyOnlineRecognizer");
    SYM(stream_new, "SherpaOnnxCreateOnlineStream");
    SYM(stream_free, "SherpaOnnxDestroyOnlineStream");
    SYM(accept, "SherpaOnnxOnlineStreamAcceptWaveform");
    SYM(ready, "SherpaOnnxIsOnlineStreamReady");
    SYM(decode, "SherpaOnnxDecodeOnlineStream");
    SYM(result, "SherpaOnnxGetOnlineStreamResult");
    SYM(result_free, "SherpaOnnxDestroyOnlineRecognizerResult");
    SYM(endpoint, "SherpaOnnxOnlineStreamIsEndpoint");
    SYM(reset, "SherpaOnnxOnlineStreamReset");
    SYM(version, "SherpaOnnxGetVersionStr");
#undef SYM
    sh.lib = h;
    fprintf(stderr, "[stt] sherpa-onnx %s\n", sh.version());
    return 1;
}

/* ------------------------------------------------------------------ state */

#define RING (RATE * 8) /* 8 s: if recognition falls further behind, the oldest audio is dropped */

static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static pthread_t thr;
static int started, quit;

static int want_on, want_lang = -1;    /* what the app asked for */
static int state = STT_IDLE;
static char state_msg[96];

static int16_t ring[RING];
static int r_rd, r_wr, r_cnt;
static long dropped;

static char done_txt[1200], part_txt[400];
static unsigned text_seq;
static int clear_req;

/* resampler (feeding thread only) */
static double rs_rate, rs_t;
static float rs_prev;
#define NTAP 31
static float fir[NTAP], hist[NTAP];
static int hpos, use_fir;

static void rs_setup(double rate)
{
    rs_rate = rate;
    rs_t = 0;
    rs_prev = 0;
    hpos = 0;
    memset(hist, 0, sizeof hist);
    use_fir = rate > RATE + 100;
    if (use_fir) { /* low-pass at 7 kHz before going down to 16 kHz (windowed sinc) */
        double fc = 7000.0 / rate, sum = 0;
        for (int i = 0; i < NTAP; i++) {
            double k = i - (NTAP - 1) / 2.0;
            double s = k == 0 ? 2 * fc : sin(2 * M_PI * fc * k) / (M_PI * k);
            double w = 0.54 - 0.46 * cos(2 * M_PI * i / (NTAP - 1));
            fir[i] = (float)(s * w);
            sum += fir[i];
        }
        for (int i = 0; i < NTAP; i++) fir[i] = (float)(fir[i] / sum);
    }
}

static void ring_put(int16_t v)
{
    if (r_cnt == RING) { r_rd = (r_rd + 1) % RING; r_cnt--; dropped++; }
    ring[r_wr] = v;
    r_wr = (r_wr + 1) % RING;
    r_cnt++;
}

void stt_feed(const int16_t *s, int n, double rate, int silent)
{
    if (!want_on || n <= 0 || rate < 4000) return;
    if (fabs(rate - rs_rate) > 1) rs_setup(rate);
    double step = rate / RATE; /* input samples per output sample */
    pthread_mutex_lock(&mx);
    if (!want_on || state != STT_READY) { pthread_mutex_unlock(&mx); return; }
    for (int i = 0; i < n; i++) {
        float x = silent ? 0.0f : (float)s[i];
        if (use_fir) {
            hist[hpos] = x;
            hpos = (hpos + 1) % NTAP;
            float acc = 0;
            for (int k = 0, j = hpos; k < NTAP; k++, j = (j + 1) % NTAP) acc += fir[k] * hist[j];
            x = acc;
        }
        while (rs_t <= 1.0) { /* linear interpolation between the previous and this sample */
            float y = rs_prev + (x - rs_prev) * (float)rs_t;
            if (y > 32767) y = 32767;
            if (y < -32768) y = -32768;
            ring_put((int16_t)lrintf(y));
            rs_t += step;
        }
        rs_t -= 1.0;
        rs_prev = x;
    }
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mx);
}

/* English models write ALL CAPS: lower-case it, with a capital first letter
 * and "I". Text that already has small letters (or isn't Latin) is kept. */
static void tidy(const char *in, char *out, size_t n)
{
    while (*in == ' ') in++;
    snprintf(out, n, "%s", in);
    size_t l = strlen(out);
    while (l && out[l - 1] == ' ') out[--l] = 0;
    int lower = 0, upper = 0;
    for (const char *p = out; *p; p++) {
        if (*p >= 'a' && *p <= 'z') lower = 1;
        if (*p >= 'A' && *p <= 'Z') upper = 1;
    }
    if (lower || !upper) return;
    for (char *p = out; *p; p++) {
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    }
    for (char *p = out; *p; p++) /* " i " and "i'm" -> "I" */
        if (*p == 'i' && (p == out || p[-1] == ' ') && (p[1] == ' ' || p[1] == '\'' || !p[1])) *p = 'I';
    if (out[0] >= 'a' && out[0] <= 'z') out[0] = (char)(out[0] - 'a' + 'A');
}

/* Adds finished words to the caption text, dropping the oldest when full. */
static void append_done(const char *t) /* with mx held */
{
    if (!*t) return;
    size_t dl = strlen(done_txt), tl = strlen(t);
    if (tl > sizeof done_txt - 2) return;
    while (dl + tl + 2 > sizeof done_txt) { /* drop the oldest word */
        char *sp = strchr(done_txt, ' ');
        size_t cut = sp ? (size_t)(sp - done_txt) + 1 : dl;
        memmove(done_txt, done_txt + cut, dl - cut + 1);
        dl -= cut;
    }
    if (dl) done_txt[dl++] = ' ';
    memcpy(done_txt + dl, t, tl + 1);
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void wait_a_bit(void) /* with mx held: up to 100 ms or until audio / a request arrives */
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 100000000;
    if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    pthread_cond_timedwait(&cv, &mx, &ts);
}

static const SherpaOnnxOnlineRecognizer *open_model(int lang, char *err, size_t en)
{
    const stt_lang *L = &langs[lang];
    char dir[300], enc[400], dec[400], joi[400], tok[400];
    model_path(lang, dir, sizeof dir);
    snprintf(enc, sizeof enc, "%s/%s", dir, L->f[0].file);
    snprintf(dec, sizeof dec, "%s/%s", dir, L->f[1].file);
    snprintf(joi, sizeof joi, "%s/%s", dir, L->f[2].file);
    snprintf(tok, sizeof tok, "%s/%s", dir, L->f[3].file);
    SherpaOnnxOnlineRecognizerConfig c;
    memset(&c, 0, sizeof c);
    c.feat_config.sample_rate = RATE;
    c.feat_config.feature_dim = 80;
    c.model_config.transducer.encoder = enc;
    c.model_config.transducer.decoder = dec;
    c.model_config.transducer.joiner = joi;
    c.model_config.tokens = tok;
    c.model_config.num_threads = THREADS;
    c.model_config.provider = "cpu";
    c.decoding_method = "greedy_search"; /* fastest */
    c.max_active_paths = 4;
    /* a caption line is finished after a short pause in the speech */
    c.enable_endpoint = 1;
    c.rule1_min_trailing_silence = 2.4f; /* nothing said: reset after 2.4 s */
    c.rule2_min_trailing_silence = 0.8f; /* after words: 0.8 s pause ends the line */
    c.rule3_min_utterance_length = 15.0f;
    const SherpaOnnxOnlineRecognizer *r = sh.create(&c);
    if (!r) snprintf(err, en, "Could not load %s (delete + download again)", L->name);
    return r;
}

static void *worker(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 4); /* sound and screen come first */
    const SherpaOnnxOnlineRecognizer *rec = NULL;
    const SherpaOnnxOnlineStream *stream = NULL;
    int loaded = -1, need_reset = 0;
    static int16_t chunk[RATE / 10];
    static float fchunk[RATE / 10];
    char txt[sizeof done_txt];
    double busy = 0, fed = 0, last_rep = now_s(), lvl_sum = 0, lvl_peak = 0;
    long lvl_n = 0;
    for (;;) {
        pthread_mutex_lock(&mx);
        if (quit) { pthread_mutex_unlock(&mx); break; }
        int on = want_on, lang = want_lang;
        if (clear_req) {
            clear_req = 0;
            done_txt[0] = part_txt[0] = 0;
            text_seq++;
            need_reset = 1;
        }
        pthread_mutex_unlock(&mx);
        if (need_reset && rec && stream) { sh.reset(rec, stream); need_reset = 0; }

        /* load / unload the model the app asked for */
        if (lang != loaded && (on || lang < 0)) {
            if (stream) { sh.stream_free(stream); stream = NULL; }
            if (rec) { sh.destroy(rec); rec = NULL; }
            loaded = -1;
            if (lang >= 0) {
                char err[96] = "";
                pthread_mutex_lock(&mx);
                state = STT_LOADING;
                state_msg[0] = 0;
                pthread_mutex_unlock(&mx);
                double t0 = now_s();
                if (!engine_load(err, sizeof err)) {
                    /* err set */
                } else if (!stt_installed(lang)) {
                    snprintf(err, sizeof err, "%s is not downloaded", langs[lang].name);
                } else if ((rec = open_model(lang, err, sizeof err)) && !(stream = sh.stream_new(rec))) {
                    sh.destroy(rec);
                    rec = NULL;
                    snprintf(err, sizeof err, "Could not start %s", langs[lang].name);
                }
                fprintf(stderr, "[stt] load %s: %s (%.1f s)\n", langs[lang].model, rec ? "ok" : err, now_s() - t0);
                pthread_mutex_lock(&mx);
                if (rec) {
                    state = STT_READY;
                    r_rd = r_wr = r_cnt = 0;
                } else {
                    state = STT_FAILED;
                    snprintf(state_msg, sizeof state_msg, "%s", err);
                }
                pthread_mutex_unlock(&mx);
            } else {
                pthread_mutex_lock(&mx);
                state = STT_IDLE;
                pthread_mutex_unlock(&mx);
            }
            loaded = lang; /* also after a failure: no retry loop; the app asks again */
            continue;
        }

        if (!on || !rec) {
            pthread_mutex_lock(&mx);
            if (!on && part_txt[0]) { /* switched off: what was being heard is kept */
                append_done(part_txt);
                part_txt[0] = 0;
                text_seq++;
                need_reset = 1;
            }
            r_rd = r_wr = r_cnt = 0;
            if (!quit && want_on == on && want_lang == lang) wait_a_bit();
            pthread_mutex_unlock(&mx);
            continue;
        }

        /* take what has arrived (up to 0.1 s at a time, so words show quickly) */
        pthread_mutex_lock(&mx);
        if (r_cnt < RATE / 20 && !quit && want_on) wait_a_bit();
        int n = r_cnt < (int)(sizeof chunk / sizeof chunk[0]) ? r_cnt : (int)(sizeof chunk / sizeof chunk[0]);
        for (int i = 0; i < n; i++) {
            chunk[i] = ring[r_rd];
            r_rd = (r_rd + 1) % RING;
        }
        r_cnt -= n;
        pthread_mutex_unlock(&mx);
        if (n <= 0) continue;

        static FILE *dump;     /* dev aid: SDR_STT_DUMP=file keeps what the recognizer hears (16 kHz s16) */
        static int dump_tried;
        if (!dump_tried) { dump_tried = 1; if (getenv("SDR_STT_DUMP")) dump = fopen(getenv("SDR_STT_DUMP"), "wb"); }
        if (dump) fwrite(chunk, 2, (size_t)n, dump);
        for (int i = 0; i < n; i++) { /* level, for the log */
            double v = chunk[i];
            lvl_sum += v * v;
            if (fabs(v) > lvl_peak) lvl_peak = fabs(v);
        }
        lvl_n += n;
        double t0 = now_s();
        /* automatic level: radio audio is often quiet, which costs the smaller
         * models words. Brings speech to about -16 dBFS; gain limited to 20x so
         * band noise isn't blown up, and it falls fast on loud peaks. */
        static float agc_env = 3000, agc_gain = 1;
        for (int i = 0; i < n; i++) {
            float a = fabsf((float)chunk[i]);
            agc_env = a > agc_env ? agc_env + (a - agc_env) * 0.01f : agc_env * 0.99995f; /* ~5 ms up, ~1.2 s down */
            if (agc_env < 300) agc_env = 300;
            float want = 9000.0f / agc_env;
            if (want > 20) want = 20;
            agc_gain += (want - agc_gain) * (want < agc_gain ? 0.01f : 0.0002f);
            float y = chunk[i] * agc_gain;
            if (y > 32767) y = 32767;
            if (y < -32768) y = -32768;
            fchunk[i] = y / 32768.0f;
        }
        sh.accept(stream, RATE, fchunk, n);
        while (sh.ready(rec, stream)) sh.decode(rec, stream);
        const SherpaOnnxOnlineRecognizerResult *r = sh.result(rec, stream);
        tidy(r && r->text ? r->text : "", txt, sizeof txt);
        if (r) sh.result_free(r);
        int end = sh.endpoint(rec, stream);
        if (end) sh.reset(rec, stream);
        busy += now_s() - t0;
        fed += (double)n / RATE;

        pthread_mutex_lock(&mx);
        if (end && txt[0]) fprintf(stderr, "[stt] heard: %s\n", txt);
        if (end) {
            append_done(txt);
            part_txt[0] = 0;
            text_seq++;
        } else if (strcmp(txt, part_txt)) {
            snprintf(part_txt, sizeof part_txt, "%s", txt);
            text_seq++;
        }
        pthread_mutex_unlock(&mx);
        if (now_s() - last_rep > 15) { /* speed report for log.txt: must stay well below 100 % */
            fprintf(stderr, "[stt] %.0f s of audio in %.1f s (%.0f%% of real time), dropped %.1f s, level rms %.0f peak %.0f\n",
                    fed, busy, fed > 0 ? 100 * busy / fed : 0, dropped / (double)RATE,
                    lvl_n ? sqrt(lvl_sum / lvl_n) : 0.0, lvl_peak);
            lvl_sum = lvl_peak = 0;
            lvl_n = 0;
            last_rep = now_s();
            fed = busy = 0;
            dropped = 0;
        }
    }
    if (stream) sh.stream_free(stream);
    if (rec) sh.destroy(rec);
    return NULL;
}

void stt_init(void)
{
    if (started) return;
    for (int i = 0; i < NLANG; i++) {
        langs[i].bytes = 0;
        for (int k = 0; k < 4; k++) langs[i].bytes += langs[i].f[k].size;
    }
    /* models of the old Vosk engine can't be used any more: free the space */
    DIR *d = opendir(MODEL_DIR);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (strncmp(e->d_name, "vosk-model", 10)) continue;
            char p[400];
            snprintf(p, sizeof p, MODEL_DIR "/%s", e->d_name);
            fprintf(stderr, "[stt] removing old Vosk model %s\n", p);
            rm_rf(p);
        }
        closedir(d);
    }
    unlink(STT_DIR "/libvosk.so");
    unlink(STT_DIR "/libatomic.so.1");
    if (pthread_create(&thr, NULL, worker, NULL) == 0) started = 1;
}

void stt_set_active(int on, int lang)
{
    pthread_mutex_lock(&mx);
    want_on = on && lang >= 0;
    if (lang != want_lang && state == STT_FAILED) state = STT_IDLE;
    if (on && lang >= 0 && state == STT_FAILED) { /* asked again: try loading again */
        want_lang = -2; /* forces a reload in the worker */
        pthread_mutex_unlock(&mx);
        for (int i = 0; i < 50; i++) {
            pthread_mutex_lock(&mx);
            int s = state;
            pthread_mutex_unlock(&mx);
            if (s != STT_FAILED) break;
            usleep(10000);
        }
        pthread_mutex_lock(&mx);
    }
    want_lang = lang;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mx);
}

int stt_state(char *msg, size_t n)
{
    pthread_mutex_lock(&mx);
    int s = state;
    if (msg && n) snprintf(msg, n, "%s", state_msg);
    pthread_mutex_unlock(&mx);
    return s;
}

unsigned stt_text(char *done, size_t dn, char *partial, size_t pn)
{
    pthread_mutex_lock(&mx);
    if (done && dn) snprintf(done, dn, "%s", done_txt);
    if (partial && pn) snprintf(partial, pn, "%s", part_txt);
    unsigned s = text_seq;
    pthread_mutex_unlock(&mx);
    return s;
}

void stt_clear(void)
{
    pthread_mutex_lock(&mx);
    clear_req = 1;
    done_txt[0] = part_txt[0] = 0;
    text_seq++;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mx);
}

/* ------------------------------------------------------------------ downloads */

static pthread_mutex_t dmx = PTHREAD_MUTEX_INITIALIZER;
static stt_dl_info dl = { .lang = -1, .last_lang = -1 };
static volatile pid_t dl_child;
static volatile int dl_cancel;

/* Runs a program and waits; out_fd >= 0 receives its standard output.
 * Returns its exit code, 127 if it isn't installed. */
static int run(char *const argv[], int out_fd)
{
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    if (out_fd >= 0) posix_spawn_file_actions_adddup2(&fa, out_fd, 1);
    pid_t pid;
    int e = posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (e) return 127;
    dl_child = pid;
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    dl_child = 0;
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    return 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
}

/* 0 = ok, 1 = can't check (no sha256sum), -1 = wrong */
static int sha256_check(const char *path, const char *want)
{
    char tmp[] = "/tmp/sdr-sha-XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) return 1;
    char *argv[] = { "sha256sum", (char *)path, NULL };
    int rc = run(argv, fd);
    lseek(fd, 0, SEEK_SET);
    char buf[160] = "";
    ssize_t r = read(fd, buf, sizeof buf - 1);
    close(fd);
    unlink(tmp);
    if (rc == 127) return 1;
    if (rc != 0 || r < 64) return -1;
    return strncasecmp(buf, want, 64) ? -1 : 0;
}

static void dl_finish(int lang, int ok, const char *msg)
{
    pthread_mutex_lock(&dmx);
    dl.phase = STT_DL_NONE;
    dl.lang = -1;
    dl.last_lang = lang;
    dl.last_ok = ok;
    snprintf(dl.last_msg, sizeof dl.last_msg, "%s", msg);
    dl.seq++;
    pthread_mutex_unlock(&dmx);
    fprintf(stderr, "[stt] download %s: %s\n", langs[lang].model, msg);
}

static void dl_phase(int p)
{
    pthread_mutex_lock(&dmx);
    dl.phase = p;
    pthread_mutex_unlock(&dmx);
}

static long long part_bytes(int i) /* downloaded so far */
{
    char p[400];
    long long t = 0;
    struct stat s;
    for (int k = 0; k < 4; k++) {
        snprintf(p, sizeof p, MODEL_DIR "/%s.part/%s", langs[i].model, langs[i].f[k].file);
        if (stat(p, &s) == 0) t += s.st_size;
    }
    return t;
}

static void *dl_thread(void *arg)
{
    int i = (int)(intptr_t)arg;
    const stt_lang *L = &langs[i];
    char part[300], final_dir[300], m[96];
    mkdir(STT_DIR, 0755);
    mkdir(MODEL_DIR, 0755);
    snprintf(part, sizeof part, MODEL_DIR "/%s.part", L->model);
    model_path(i, final_dir, sizeof final_dir);
    mkdir(part, 0755);

    long long need = L->bytes - part_bytes(i) + 20 * 1024 * 1024LL;
    long long fr = stt_free_bytes();
    if (fr >= 0 && fr < need) {
        snprintf(m, sizeof m, "Not enough space on the SD card (need %lld MB)", need >> 20);
        dl_finish(i, 0, m);
        return NULL;
    }

    /* each file; a part left by a dropped connection is resumed (-c) */
    for (int k = 0; k < 4 && !dl_cancel; k++) {
        char out[400], url[400];
        snprintf(out, sizeof out, "%s/%s", part, L->f[k].file);
        snprintf(url, sizeof url, HF_URL "%s/resolve/main/%s", L->repo, L->f[k].file);
        struct stat s;
        if (stat(out, &s) == 0 && s.st_size == L->f[k].size) continue; /* already complete */
        fprintf(stderr, "[stt] downloading %s\n", url);
        char *wget[] = { "wget", "-q", "-c", "-T", "30", "-t", "3", "-O", out, url, NULL };
        int rc = run(wget, -1);
        if (rc == 5 && !dl_cancel) { /* certificate check failed (old CA list): SHA-256 below still protects */
            char *wget2[] = { "wget", "-q", "-c", "-T", "30", "-t", "3", "--no-check-certificate", "-O", out, url, NULL };
            rc = run(wget2, -1);
        }
        if (rc == 127 && !dl_cancel) {
            char *curl[] = { "curl", "-fsSL", "--retry", "3", "-C", "-", "-o", out, url, NULL };
            rc = run(curl, -1);
        }
        if (dl_cancel) break;
        if (rc != 0) {
            snprintf(m, sizeof m, rc == 127 ? "No wget/curl on this system" : "Download failed (%d) - check Wi-Fi, A retries", rc);
            dl_finish(i, 0, m);
            return NULL;
        }
        if (stat(out, &s) != 0 || s.st_size != L->f[k].size) {
            unlink(out);
            dl_finish(i, 0, "Download incomplete - press A to try again");
            return NULL;
        }
    }
    if (dl_cancel) {
        rm_rf(part);
        dl_finish(i, 0, "Download cancelled");
        return NULL;
    }

    dl_phase(STT_DL_CHECK);
    for (int k = 0; k < 4; k++) {
        if (!L->f[k].sha256) continue;
        char out[400];
        snprintf(out, sizeof out, "%s/%s", part, L->f[k].file);
        if (sha256_check(out, L->f[k].sha256) < 0) {
            unlink(out);
            dl_finish(i, 0, "Download damaged - press A to try again");
            return NULL;
        }
    }
    char ok[400];
    snprintf(ok, sizeof ok, "%s/.complete", part);
    FILE *f = fopen(ok, "w");
    if (f) { fputs("ok\n", f); fclose(f); }
    rm_rf(final_dir);
    if (rename(part, final_dir) != 0 || !stt_installed(i)) {
        dl_finish(i, 0, "Could not finish the download (rename failed)");
        return NULL;
    }
    snprintf(m, sizeof m, "%s downloaded", L->name);
    dl_finish(i, 1, m);
    return NULL;
}

int stt_download(int lang)
{
    if (lang < 0 || lang >= NLANG) return -1;
    pthread_mutex_lock(&dmx);
    if (dl.phase != STT_DL_NONE) { pthread_mutex_unlock(&dmx); return -1; }
    dl.phase = STT_DL_GET;
    dl.lang = lang;
    dl.pct = 0;
    dl_cancel = 0;
    pthread_mutex_unlock(&dmx);
    pthread_t t;
    if (pthread_create(&t, NULL, dl_thread, (void *)(intptr_t)lang) != 0) {
        dl_finish(lang, 0, "Could not start the download");
        return -1;
    }
    pthread_detach(t);
    return 0;
}

void stt_cancel(void)
{
    dl_cancel = 1;
    pid_t p = dl_child;
    if (p > 0) kill(p, SIGTERM);
}

void stt_dl_get(stt_dl_info *d)
{
    pthread_mutex_lock(&dmx);
    *d = dl;
    pthread_mutex_unlock(&dmx);
    if (d->phase == STT_DL_GET && d->lang >= 0 && langs[d->lang].bytes > 0) {
        d->pct = (int)(part_bytes(d->lang) * 100 / langs[d->lang].bytes);
        if (d->pct > 99) d->pct = 99;
    }
}

int stt_delete(int lang)
{
    if (lang < 0 || lang >= NLANG) return -1;
    for (int k = 0; k < 300; k++) { /* the worker must not have it loaded */
        pthread_mutex_lock(&mx);
        int busy = want_lang == lang || state == STT_LOADING;
        pthread_mutex_unlock(&mx);
        if (!busy) break;
        usleep(10000);
    }
    char p[300];
    model_path(lang, p, sizeof p);
    rm_rf(p);
    snprintf(p, sizeof p, MODEL_DIR "/%s.part", langs[lang].model);
    rm_rf(p);
    return stt_installed(lang) ? -1 : 0;
}

void stt_shutdown(void)
{
    stt_cancel();
    if (!started) return;
    pthread_mutex_lock(&mx);
    quit = 1;
    want_on = 0;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mx);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 3;
    if (pthread_timedjoin_np(thr, NULL, &ts) != 0) fprintf(stderr, "[stt] worker still busy at exit\n");
    started = 0;
}

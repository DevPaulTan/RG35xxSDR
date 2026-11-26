/* Song recognition page (Select + R2): in place of the spectrum and waterfall.
 * A listens to the radio for SONGID_SECONDS and asks Shazam (songid.c); every
 * song found is added to the top of the list (songs.txt next to the app).
 * Up/Down select, L2 twice deletes the highlighted song, B or Select + R2 close.
 * Left/Right still tune, so you can go to another station and try again.
 * Included from main.c after worldclock.inc. */

#define SONG_FILE  "songs.txt"
#define SONG_MAX   500
#define SG_TOP     (SCALE_Y + 66)   /* first list row */
#define SG_ROW     44
#define SG_ROWS    ((BAR_Y - 18 - SG_TOP) / SG_ROW)

typedef struct {
    char when[20];               /* local "YYYY-MM-DD HH:MM" */
    long long freq;              /* Hz */
    char mode[8];
    char rx[64];                 /* receiver name */
    char title[160], artist[160], album[160], year[16];
    char key[48];                /* songs/<key>.txt + .jpg (details, cover); empty = none yet */
} song_entry;

static song_entry *songs;
static int song_n, song_loaded;
static int song_sel, song_top;
static Uint32 song_del_time;     /* first L2 press (delete asks again) */
static int song_del_idx = -1;
static songid_result song_last;  /* last answer, shown in the status panel */
static int song_last_ok;         /* 1 = song_last holds an answer */
static Uint32 song_last_time;

static void song_field(char *d, size_t n, char **p)
{
    char *s = *p, *t = s ? strchr(s, '\t') : NULL;
    if (t) *t = 0;
    snprintf(d, n, "%s", s ? s : "");
    *p = t ? t + 1 : NULL;
}

static void songs_load(void)
{
    song_loaded = 1;
    FILE *f = fopen(SONG_FILE, "r");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f) && song_n < SONG_MAX) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0]) continue;
        song_entry *ns = realloc(songs, sizeof *ns * (size_t)(song_n + 1));
        if (!ns) break;
        songs = ns;
        song_entry *e = &songs[song_n];
        memset(e, 0, sizeof *e);
        char *p = line, fr[24];
        song_field(e->when, sizeof e->when, &p);
        song_field(fr, sizeof fr, &p);
        e->freq = atoll(fr);
        song_field(e->mode, sizeof e->mode, &p);
        song_field(e->rx, sizeof e->rx, &p);
        song_field(e->title, sizeof e->title, &p);
        song_field(e->artist, sizeof e->artist, &p);
        song_field(e->album, sizeof e->album, &p);
        song_field(e->year, sizeof e->year, &p);
        song_field(e->key, sizeof e->key, &p); /* (not in lists from the first version) */
        if (e->title[0]) song_n++;
    }
    fclose(f);
}

static void songs_save(void)
{
    FILE *f = fopen(SONG_FILE ".tmp", "w");
    if (!f) { fprintf(stderr, "[songid] cannot write %s\n", SONG_FILE); return; }
    for (int i = 0; i < song_n; i++) {
        song_entry *e = &songs[i];
        fprintf(f, "%s\t%lld\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n", e->when, e->freq, e->mode, e->rx, e->title, e->artist,
                e->album, e->year, e->key);
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    rename(SONG_FILE ".tmp", SONG_FILE);
}

static void songs_add(const songid_result *r)
{
    if (!song_loaded) songs_load();
    song_entry e;
    memset(&e, 0, sizeof e);
    struct tm tm;
    if (app_local_tm(&tm)) strftime(e.when, sizeof e.when, "%Y-%m-%d %H:%M", &tm);
    e.freq = st.freq;
    snprintf(e.mode, sizeof e.mode, "%s", modes[st.mode].name);
    snprintf(e.rx, sizeof e.rx, "%s", st.server.name);
    for (char *p = e.rx; *p; p++) if (*p == '\t') *p = ' ';
    snprintf(e.title, sizeof e.title, "%s", r->title);
    snprintf(e.artist, sizeof e.artist, "%s", r->artist);
    snprintf(e.album, sizeof e.album, "%s", r->album);
    snprintf(e.year, sizeof e.year, "%s", r->year);
    snprintf(e.key, sizeof e.key, "%s", r->key);
    if (song_n >= SONG_MAX) song_n = SONG_MAX - 1; /* oldest drops off */
    song_entry *ns = realloc(songs, sizeof *ns * (size_t)(song_n + 1));
    if (!ns) return;
    songs = ns;
    memmove(songs + 1, songs, sizeof *songs * (size_t)song_n);
    songs[0] = e;
    song_n++;
    song_sel = song_top = 0;
    songs_save();
}

/* ---- details view (X on a song) ---- */
#define SD_COVER 200
static int sd_open;              /* details shown for song_sel */
static int sd_idx = -1;          /* song whose details are loaded */
static int sd_wait;              /* iTunes lookup running for it */
static char sd_genre[96], sd_label[128], sd_released[40], sd_writers[200], sd_length[16], sd_source[80], sd_album[160];
static char sd_url[400];         /* Shazam track page or Apple Music (iTunes) link */
static char sd_isrc[40];
static char sd_apple[400], sd_spotify[200]; /* direct song links (songs/<key>.links) */
static int sd_links;             /* 0 none yet, 1 file read, 2 lookup running, 3 lookup done */
static int sd_share;             /* QR code shown (Y) */
static int sd_target;            /* SH_* chosen with Left/Right (kept for the session) */
enum { SH_SHAZAM, SH_APPLE, SH_SPOTIFY, SH_YOUTUBE, SH_COUNT };
static const char *sh_name[SH_COUNT] = { "SHAZAM", "APPLE MUSIC", "SPOTIFY", "YOUTUBE" };
static char *sd_lyr;             /* lyrics, lines separated by '\n' */
static char **sd_lines;          /* wrapped lyric lines (point into sd_wrapbuf) */
static char *sd_wrapbuf;
static int sd_nlines, sd_scroll;
static uint32_t sd_px[SD_COVER * SD_COVER];
static int sd_cover;             /* 1 = sd_px holds the cover */

static void sd_clear(void)
{
    sd_genre[0] = sd_label[0] = sd_released[0] = sd_writers[0] = sd_length[0] = sd_source[0] = sd_album[0] = 0;
    sd_url[0] = sd_isrc[0] = sd_apple[0] = sd_spotify[0] = 0;
    sd_links = 0;
    free(sd_lyr); sd_lyr = NULL;
    free(sd_lines); sd_lines = NULL;
    free(sd_wrapbuf); sd_wrapbuf = NULL;
    sd_nlines = sd_scroll = 0;
    sd_cover = 0;
}

/* word-wraps the lyrics to the screen width (Unifont 8x16) */
static void sd_wrap(int maxw)
{
    if (!sd_lyr) return;
    size_t L = strlen(sd_lyr);
    sd_wrapbuf = malloc(L * 2 + 2);
    int cap = 64;
    sd_lines = malloc(sizeof *sd_lines * (size_t)cap);
    if (!sd_wrapbuf || !sd_lines) return;
    char *w = sd_wrapbuf;
    const char *p = sd_lyr;
    while (*p) {
        const char *e = strchr(p, '\n');
        if (!e) e = p + strlen(p);
        /* one source line -> one or more screen lines */
        const char *s = p;
        do {
            const char *cut = s, *q = s, *lastsp = NULL;
            int wd = 0;
            while (q < e) {
                const char *nq = q;
                uint32_t cp = utf8_next(&nq);
                int cw = uf_w(cp);
                if (wd + cw > maxw) break;
                if (cp == ' ') lastsp = q;
                wd += cw;
                q = nq;
            }
            cut = q;
            if (q < e && lastsp && lastsp > s) cut = lastsp;
            if (cut == s && s < e) cut = q > s ? q : s + 1; /* very long word (an empty line stays empty) */
            if (sd_nlines == cap) {
                cap *= 2;
                char **nl = realloc(sd_lines, sizeof *nl * (size_t)cap);
                if (!nl) return;
                sd_lines = nl;
            }
            memcpy(w, s, (size_t)(cut - s));
            w[cut - s] = 0;
            sd_lines[sd_nlines++] = w;
            w += cut - s + 1;
            s = cut;
            while (s < e && *s == ' ') s++;
        } while (s < e);
        p = *e ? e + 1 : e;
    }
}

/* songs/<key>.links -> sd_apple / sd_spotify */
static void sd_load_links(void)
{
    if (sd_idx < 0 || sd_idx >= song_n || !songs[sd_idx].key[0]) return;
    char path[200], line[600];
    snprintf(path, sizeof path, SONGID_DIR "/%s.links", songs[sd_idx].key);
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *v = strchr(line, '=');
        if (!v) continue;
        *v++ = 0;
        if (!strcmp(line, "apple_url")) snprintf(sd_apple, sizeof sd_apple, "%s", v);
        else if (!strcmp(line, "spotify_url")) snprintf(sd_spotify, sizeof sd_spotify, "%s", v);
    }
    fclose(f);
    if (!sd_links) sd_links = 1;
}

/* share page opened: look the direct links up once if they are missing */
static void sd_links_check(void)
{
    if (sd_links >= 2 || sd_idx < 0 || sd_idx >= song_n || sd_wait) return;
    if (sd_apple[0] && sd_spotify[0]) return;
    song_entry *e = &songs[sd_idx];
    if (!e->key[0]) return;
    if (songid_links_fetch(e->key, e->title, e->artist, sd_isrc, strstr(sd_url, "apple.com") ? sd_url : "") == 0)
        sd_links = 2;
}

static void sd_load(int i)
{
    sd_clear();
    sd_idx = i;
    sd_wait = 0;
    if (i < 0 || i >= song_n) return;
    song_entry *e = &songs[i];
    char path[200];
    FILE *f = NULL;
    if (e->key[0]) {
        snprintf(path, sizeof path, SONGID_DIR "/%s.txt", e->key);
        f = fopen(path, "r");
    }
    if (!f) {
        /* no details saved (found by the first version, or lost): look them up */
        if ((!e->key[0] || !strncmp(e->key, "it_", 3)) && songid_details_state() != 1 &&
            songid_details_fetch(e->title, e->artist, e->key, sizeof e->key) == 0) {
            sd_wait = 1;
            songs_save();
        }
        return;
    }
    char line[1024];
    size_t lcap = 0, llen = 0;
    int in_lyr = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (in_lyr) {
            size_t n = strlen(line);
            if (llen + n + 2 > lcap) {
                lcap = (llen + n + 2) * 2;
                char *nb = realloc(sd_lyr, lcap);
                if (!nb) break;
                sd_lyr = nb;
            }
            memcpy(sd_lyr + llen, line, n);
            llen += n;
            sd_lyr[llen++] = '\n';
            sd_lyr[llen] = 0;
            continue;
        }
        if (!strcmp(line, "lyrics:")) { in_lyr = 1; continue; }
        char *v = strchr(line, '=');
        if (!v) continue;
        *v++ = 0;
        if (!strcmp(line, "genre")) snprintf(sd_genre, sizeof sd_genre, "%s", v);
        else if (!strcmp(line, "label")) snprintf(sd_label, sizeof sd_label, "%s", v);
        else if (!strcmp(line, "released")) snprintf(sd_released, sizeof sd_released, "%s", v);
        else if (!strcmp(line, "writers")) snprintf(sd_writers, sizeof sd_writers, "%s", v);
        else if (!strcmp(line, "length")) snprintf(sd_length, sizeof sd_length, "%s", v);
        else if (!strcmp(line, "source")) snprintf(sd_source, sizeof sd_source, "%s", v);
        else if (!strcmp(line, "album")) snprintf(sd_album, sizeof sd_album, "%s", v);
        else if (!strcmp(line, "url")) snprintf(sd_url, sizeof sd_url, "%s", v);
        else if (!strcmp(line, "isrc")) snprintf(sd_isrc, sizeof sd_isrc, "%s", v);
    }
    fclose(f);
    sd_load_links();
    if (sd_lyr) sd_wrap(W - 24 - 8);
    snprintf(path, sizeof path, SONGID_DIR "/%s.jpg", e->key);
    sd_cover = cover_load(path, SD_COVER, sd_px) == 0;
}

static void sd_show(int i)
{
    sd_open = 1;
    song_sel = i;
    sd_load(i);
}

/* removes a song's detail files unless another list entry still uses them */
static void sd_remove_files(const char *key)
{
    if (!key[0]) return;
    int users = 0;
    for (int i = 0; i < song_n; i++) users += !strcmp(songs[i].key, key);
    if (users > 1) return;
    char path[200];
    snprintf(path, sizeof path, SONGID_DIR "/%s.txt", key);
    remove(path);
    snprintf(path, sizeof path, SONGID_DIR "/%s.jpg", key);
    remove(path);
    snprintf(path, sizeof path, SONGID_DIR "/%s.links", key);
    remove(path);
}

static void songs_delete(int i)
{
    if (i < 0 || i >= song_n) return;
    fprintf(stderr, "[songid] deleted: %s - %s\n", songs[i].title, songs[i].artist);
    sd_remove_files(songs[i].key);
    sd_idx = -1;
    memmove(songs + i, songs + i + 1, sizeof *songs * (size_t)(song_n - i - 1));
    song_n--;
    if (song_sel >= song_n) song_sel = song_n ? song_n - 1 : 0;
    songs_save();
}

static void songpage_recognise(void)
{
    int s = songid_state(NULL);
    if (s == SID_LISTEN || s == SID_SEARCH) {
        show_toast("Already listening - wait for the answer");
        return;
    }
    if (!st.server.host[0]) {
        show_toast("Connect to a receiver first");
        return;
    }
    song_last_ok = 0;
    songid_start();
    fprintf(stderr, "[songid] listening on %.3f MHz %s\n", st.freq / 1e6, modes[st.mode].name);
}

/* every frame: picks up an answer (also with the page closed) */
static void songpage_poll(void)
{
    if (sd_wait && songid_details_state() >= 2) { /* iTunes lookup for an older song finished */
        int ok = songid_details_state() == 2;
        sd_wait = 0;
        if (ok && sd_idx >= 0) {
            int keep = sd_scroll;
            sd_load(sd_idx);
            sd_scroll = keep;
        } else snprintf(sd_source, sizeof sd_source, "NOTFOUND");
    }
    if (sd_links == 2 && songid_links_state() == 2) { /* direct links looked up */
        sd_links = 3;
        sd_load_links();
    }
    songid_result r;
    if (!songid_take(&r)) return;
    song_last = r;
    song_last_ok = 1;
    song_last_time = SDL_GetTicks();
    char m[200];
    if (r.found) {
        songs_add(&r);
        snprintf(m, sizeof m, "Song: %s - %s", r.title, r.artist);
        ascii_fold(m);
    } else snprintf(m, sizeof m, "%s", r.err[0] ? r.err : "No match - try again when the music is clearer");
    if (!song_open || !r.found) show_toast(m);
}

static void songpage_toggle(void)
{
    song_open = !song_open;
    if (song_open) {
        if (!song_loaded) songs_load();
        wc_open = 0;
        uf_load();
    }
    song_del_idx = -1;
    sd_open = sd_share = 0;
    show_toast(song_open ? "Song recognition  (X recognises, A details, B closes)" : "Song recognition closed");
}

/* Buttons on the radio screen while the page is open. Returns 1 when used.
 * A and B (which act on release) are handled in songpage_release. */
static int songpage_action(int a, int repeat)
{
    if (pressed[A_SELECT]) return 0; /* Select combinations work as usual */
    if (sd_open && sd_share) { /* QR code: Left/Right choose where it opens */
        if ((a == A_LEFT || a == A_RIGHT) && !repeat)
            sd_target = (sd_target + (a == A_RIGHT ? 1 : SH_COUNT - 1)) % SH_COUNT;
        return a != A_L1 && a != A_R1 && a != A_MENU && a != A_START; /* everything else waits */
    }
    if (sd_open) {
        int vis = 7; /* lyric lines on screen (see draw_songdetail) */
        switch (a) {
        case A_UP:
        case A_DOWN:
            sd_scroll += a == A_DOWN ? 1 : -1;
            if (sd_scroll > sd_nlines - vis) sd_scroll = sd_nlines - vis;
            if (sd_scroll < 0) sd_scroll = 0;
            return 1;
        case A_LEFT:
        case A_RIGHT: { /* previous / next song in the list (up = newer) */
            static Uint32 last;
            if (repeat && SDL_GetTicks() - last < 300) return 1;
            last = SDL_GetTicks();
            int ni = song_sel + (a == A_RIGHT ? 1 : -1);
            if (ni >= 0 && ni < song_n) sd_show(ni);
            song_del_idx = -1;
            return 1;
        }
        }
    }
    switch (a) {
    case A_UP:
    case A_DOWN:
        if (song_n) {
            song_sel += a == A_DOWN ? 1 : -1;
            if (song_sel < 0) song_sel = repeat ? 0 : song_n - 1;
            if (song_sel >= song_n) song_sel = repeat ? song_n - 1 : 0;
        }
        song_del_idx = -1;
        return 1;
    case A_L2:
        if (repeat || pressed[A_R2]) return 1;
        if (!song_n) { show_toast("No songs in the list"); return 1; }
        if (song_del_idx == song_sel && SDL_GetTicks() - song_del_time < 4000) {
            songs_delete(song_sel);
            song_del_idx = -1;
            sd_open = 0; /* back to the list */
            show_toast("Song deleted");
        } else {
            song_del_idx = song_sel;
            song_del_time = SDL_GetTicks();
            show_prompt("Press L2 again to delete this song");
        }
        return 1;
    case A_R2:
        return 1; /* zoom does nothing useful here */
    }
    return 0;
}

static int songpage_release(int a)
{
    if (sd_open && sd_share) { /* QR code: Y / B / A back to the details */
        if (a == A_Y || a == A_B || a == A_A) sd_share = 0;
        return 1;
    }
    if (sd_open) { /* details: A / B back to the list, X recognises (back on the list), Y share */
        if (a == A_Y) { sd_share = 1; return 1; }
        if (a == A_A || a == A_B) { sd_open = 0; song_del_idx = -1; return 1; }
        if (a == A_X) { sd_open = 0; songpage_recognise(); return 1; }
        return 1;
    }
    if (a == A_A) {
        if (song_n) sd_show(song_sel);
        else show_toast("No songs yet - X recognises the song playing now");
        return 1;
    }
    if (a == A_X) { songpage_recognise(); return 1; }
    if (a == A_B) {
        int s = songid_state(NULL);
        songpage_toggle();
        if (s == SID_LISTEN || s == SID_SEARCH) show_toast("Song recognition closed - the answer still comes as a message");
        return 1;
    }
    return 0;
}

/* UTF-8 text in Unifont (8x16), cut with ".." to fit maxw. Returns the width drawn. */
static int sg_text(int x, int y, uint32_t col, const char *s, int maxw)
{
    int w = 0, dots = 2 * uf_w('.');
    const char *p = s;
    int full = uf_word_w(s, (int)strlen(s));
    while (*p) {
        const char *q = p;
        uint32_t cp = utf8_next(&q);
        int cw = uf_w(cp);
        if (full > maxw && w + cw > maxw - dots) {
            uf_draw(x + w, y, 2, col, '.');
            uf_draw(x + w + uf_w('.'), y, 2, col, '.');
            return w + dots;
        }
        uf_draw(x + w, y, 2, col, cp);
        w += cw;
        p = q;
    }
    return w;
}

static void sg_when(const song_entry *e, char *o, size_t n)
{
    static const char *mon[] = { "JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC" };
    int y, mo, d, h, mi;
    if (sscanf(e->when, "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi) != 5 || mo < 1 || mo > 12) { o[0] = 0; return; }
    if (st.clock24) snprintf(o, n, "%d %s  %02d:%02d", d, mon[mo - 1], h, mi);
    else snprintf(o, n, "%d %s  %d:%02d %s", d, mon[mo - 1], h % 12 ? h % 12 : 12, mi, h < 12 ? "AM" : "PM");
}

/* one "LABEL  value" row of the details; returns the next y */
static int sd_row(int x, int y, int w, const char *label, const char *val, uint32_t col)
{
    if (!val || !val[0]) return y;
    text(x, y + 5, 1, C_DIM, label);
    sg_text(x + 64, y, col, val, w - 64);
    return y + 19;
}

/* percent-encodes for a URL (spaces as %20, which every app understands) */
static void sh_enc(char *o, size_t n, const char *s)
{
    size_t w = 0;
    for (; *s && w + 4 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '.' || c == '_')
            o[w++] = (char)c;
        else w += (size_t)snprintf(o + w, n - w, "%%%02X", c);
    }
    o[w] = 0;
}

/* link for the chosen app; returns 0 if there is none */
static int sh_link(const song_entry *e, int target, char *o, size_t n)
{
    char q[400], enc[1200];
    snprintf(q, sizeof q, "%s %s", e->artist, e->title);
    sh_enc(enc, sizeof enc, q);
    switch (target) {
    case SH_SHAZAM:
        if (!strstr(sd_url, "shazam.com")) return 0;
        snprintf(o, n, "%s", sd_url);
        return 1;
    case SH_APPLE:
        if (sd_apple[0]) snprintf(o, n, "%s", sd_apple);
        else if (strstr(sd_url, "apple.com")) snprintf(o, n, "%s", sd_url);
        else snprintf(o, n, "https://music.apple.com/us/search?term=%s", enc);
        return 1;
    case SH_SPOTIFY:
        if (sd_spotify[0]) snprintf(o, n, "%s", sd_spotify);
        else snprintf(o, n, "https://open.spotify.com/search/%s", enc);
        return 1;
    default: snprintf(o, n, "https://www.youtube.com/results?search_query=%s", enc); return 1;
    }
}

/* Y in the details: a QR code to scan with the phone's camera */
static void draw_songshare(const song_entry *e)
{
    const uint32_t frame = 0xFF46557Eu;
    char url[1400];
    sd_links_check();
    int have = sh_link(e, sd_target, url, sizeof url);
    static uint8_t qr[qrcodegen_BUFFER_LEN_MAX], tmp[qrcodegen_BUFFER_LEN_MAX];
    static char last[1400];
    static int ok;
    if (have && strcmp(last, url)) {
        snprintf(last, sizeof last, "%s", url);
        ok = qrcodegen_encodeText(url, tmp, qr, qrcodegen_Ecc_MEDIUM, qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                                  qrcodegen_Mask_AUTO, true);
    }
    int box = 264, bx = 16, by = SCALE_Y + 18;
    if (have && ok) {
        fill(bx, by, box, box, 0xFFFFFFFFu); /* white with a quiet zone, as phones expect */
        int nm = qrcodegen_getSize(qr), ms = (box - 24) / nm;
        if (ms < 1) ms = 1;
        int ox = bx + (box - nm * ms) / 2, oy = by + (box - nm * ms) / 2;
        for (int j = 0; j < nm; j++)
            for (int i = 0; i < nm; i++)
                if (qrcodegen_getModule(qr, i, j)) fill(ox + i * ms, oy + j * ms, ms, ms, 0xFF000000u);
    } else {
        fill(bx, by, box, box, C_PANEL);
        fill(bx, by, box, 1, frame); fill(bx, by + box - 1, box, 1, frame);
        fill(bx, by, 1, box, frame); fill(bx + box - 1, by, 1, box, frame);
        const char *m1 = "NO SHAZAM LINK", *m2 = "FOR THIS SONG";
        text(bx + box / 2 - text_w(m1, 1) / 2, by + box / 2 - 10, 1, C_DIM, m1);
        text(bx + box / 2 - text_w(m2, 1) / 2, by + box / 2 + 2, 1, C_DIM, m2);
    }

    int x = bx + box + 20, w = W - 12 - x, y = by;
    text(x, y, 1, C_DIM, "SHARE TO YOUR PHONE");
    y += 16;
    sg_text(x, y, C_TEXT, e->title, w);
    y += 18;
    sg_text(x, y, C_FREQ, e->artist, w);
    y += 30;
    /* app selector: < NAME >, cockpit style */
    text(x, y, 1, C_DIM, "OPENS IN");
    y += 12;
    fill(x, y, w, 30, C_PANEL);
    fill(x, y, w, 1, frame); fill(x, y + 29, w, 1, frame);
    fill(x, y, 1, 30, frame); fill(x + w - 1, y, 1, 30, frame);
    text(x + 8, y + 8, 2, C_DIM, "<");
    text(x + w - 8 - text_w(">", 2), y + 8, 2, C_DIM, ">");
    const char *nm = sh_name[sd_target];
    text(x + w / 2 - text_w(nm, 2) / 2, y + 8, 2, have ? C_GOOD : C_DIM, nm);
    y += 44;
    static const char *steps[] = { "1  OPEN THE CAMERA ON YOUR IPHONE", "2  POINT IT AT THE CODE",
                                   "3  TAP THE LINK THAT APPEARS" };
    for (int i = 0; i < 3; i++) { text(x, y, 1, C_TEXT, steps[i]); y += 16; }
    y += 8;
    int direct = sd_target == SH_SHAZAM || (sd_target == SH_APPLE && (sd_apple[0] || strstr(sd_url, "apple.com"))) ||
                 (sd_target == SH_SPOTIFY && sd_spotify[0]);
    int looking = sd_links == 2 && !direct && (sd_target == SH_APPLE || sd_target == SH_SPOTIFY);
    const char *why = looking ? "FINDING THE SONG LINK..."
                      : sd_target == SH_SHAZAM ? "OPENS THE SONG IN THE SHAZAM APP"
                      : sd_target == SH_APPLE ? (direct ? "OPENS THE SONG IN APPLE MUSIC" : "SEARCHES APPLE MUSIC FOR THE SONG")
                      : sd_target == SH_SPOTIFY ? (direct ? "OPENS THE SONG IN SPOTIFY" : "SEARCHES SPOTIFY FOR THE SONG")
                      : "SEARCHES YOUTUBE FOR THE SONG";
    char wb[96];
    snprintf(wb, sizeof wb, "%s", why);
    while (wb[0] && text_w(wb, 1) > w) wb[strlen(wb) - 1] = 0;
    text(x, y, 1, looking ? C_WARN : direct ? C_GOOD : C_DIM, wb);
    if (have) { /* the link itself, small, for reference */
        char u[200];
        snprintf(u, sizeof u, "%s", url);
        for (char *p = u; *p; p++) *p = (char)toupper((unsigned char)*p);
        int uy = by + box + 10;
        int maxc = (W - 32) / 6;
        if ((int)strlen(u) > maxc) { u[maxc - 2] = 0; strcat(u, ".."); }
        text(bx, uy, 1, 0xFF4F6B80u, u);
    }
    text(12, BAR_Y - 12, 1, C_DIM, "LEFT/RIGHT CHOOSE THE APP   A / B BACK");
}

static void draw_songdetail(void)
{
    const uint32_t frame = 0xFF46557Eu;
    if (sd_idx != song_sel) sd_load(song_sel);
    if (song_sel < 0 || song_sel >= song_n) { sd_open = 0; return; }
    song_entry *e = &songs[song_sel];
    if (sd_share) { draw_songshare(e); return; }
    int blink = (SDL_GetTicks() / 400) & 1;

    /* cover */
    int cx = 12, cy = SCALE_Y + 10;
    fill(cx - 1, cy - 1, SD_COVER + 2, SD_COVER + 2, frame);
    if (sd_cover) {
        for (int y = 0; y < SD_COVER; y++) memcpy(fb + (cy + y) * W + cx, sd_px + y * SD_COVER, SD_COVER * 4);
    } else {
        fill(cx, cy, SD_COVER, SD_COVER, C_PANEL);
        const char *m = sd_wait ? "LOADING COVER" : "NO COVER";
        text(cx + SD_COVER / 2 - text_w(m, 1) / 2, cy + SD_COVER / 2 - 3, 1,
             sd_wait ? (blink ? C_WARN : mix_colour(C_PANEL, C_WARN, 110)) : C_DIM, m);
    }

    /* title, artist, facts */
    int x = cx + SD_COVER + 16, w = W - 12 - x, y = cy;
    int tw = uf_word_w(e->title, (int)strlen(e->title));
    if (tw * 2 <= w) { /* big, if it fits */
        const char *p = e->title;
        int px = x;
        while (*p) { uint32_t c = utf8_next(&p); uf_draw(px, y, 4, C_TEXT, c); px += uf_w(c) * 2; }
        y += 36;
    } else {
        sg_text(x, y, C_TEXT, e->title, w);
        y += 20;
    }
    sg_text(x, y, C_FREQ, e->artist, w);
    y += 26;
    char rel[48] = "", heard[96], on[160], when[40];
    snprintf(rel, sizeof rel, "%s", sd_released[0] ? sd_released : e->year);
    const char *album = e->album[0] ? e->album : sd_album;
    y = sd_row(x, y, w, "ALBUM", album, C_TEXT);
    y = sd_row(x, y, w, "RELEASED", rel, C_TEXT);
    y = sd_row(x, y, w, "GENRE", sd_genre, C_TEXT);
    y = sd_row(x, y, w, "LABEL", sd_label, C_TEXT);
    y = sd_row(x, y, w, "LENGTH", sd_length, C_TEXT);
    sg_when(e, when, sizeof when);
    snprintf(heard, sizeof heard, "%s", when);
    y = sd_row(x, y, w, "HEARD", heard, C_DIM);
    if (e->freq >= 1000000) snprintf(on, sizeof on, "%.3f MHz %s  %s", e->freq / 1e6, e->mode, e->rx);
    else snprintf(on, sizeof on, "%.0f kHz %s  %s", e->freq / 1e3, e->mode, e->rx);
    y = sd_row(x, y, w, "ON", on, C_DIM);
    (void)y;

    /* lyrics (or why there are none) */
    int ly = cy + SD_COVER + 12;
    fill(8, ly, W - 16, 1, C_GRID);
    text(12, ly + 5, 1, C_DIM, "LYRICS");
    if (sd_writers[0]) { /* "Writer(s): ..." small, right of the heading */
        char wr[200];
        snprintf(wr, sizeof wr, "%s", sd_writers);
        ascii_fold(wr);
        for (char *p = wr; *p; p++) *p = (char)toupper((unsigned char)*p);
        while (wr[0] && text_w(wr, 1) > W - 70 - 12) wr[strlen(wr) - 1] = 0;
        text(W - 12 - text_w(wr, 1), ly + 5, 1, 0xFF4F6B80u, wr);
    }
    int vis = 7, lh = 17, ty = ly + 18;
    if (sd_nlines) {
        for (int i = 0; i < vis && sd_scroll + i < sd_nlines; i++)
            sg_text(12, ty + i * lh, 0xFFC9D3DCu, sd_lines[sd_scroll + i], W - 32);
        if (sd_nlines > vis) {
            int sh = vis * lh, th = sh * vis / sd_nlines;
            if (th < 8) th = 8;
            int yy = ty + (sh - th) * sd_scroll / (sd_nlines - vis);
            fill(W - 8, ty, 2, sh, C_GRID);
            fill(W - 8, yy, 2, th, C_DIM);
        }
    } else {
        const char *m = sd_wait ? "LOOKING UP THE DETAILS..."
                        : !strcmp(sd_source, "NOTFOUND") ? "NO DETAILS FOUND FOR THIS SONG"
                        : "NO LYRICS FOUND FOR THIS SONG (OR IT HAS NONE)";
        text(12, ty + 4, 1, C_DIM, m);
    }
    char ft[96];
    snprintf(ft, sizeof ft, "%d/%d  %sLEFT/RIGHT PREV/NEXT  Y SHARE  L2 L2 DELETE  A/B BACK", song_sel + 1, song_n,
             sd_nlines > vis ? "UP/DOWN LYRICS  " : "");
    text(12, BAR_Y - 12, 1, C_DIM, ft);
}

static void draw_songpage(void)
{
    fill(0, SCALE_Y, W, BAR_Y - SCALE_Y, C_BG);
    if (sd_open) { draw_songdetail(); return; }
    const uint32_t frame = 0xFF46557Eu;

    /* ---- status panel ---- */
    int py = SCALE_Y + 6, ph = 52;
    fill(8, py, W - 16, ph, C_PANEL);
    fill(8, py, W - 16, 1, frame);
    fill(8, py + ph - 1, W - 16, 1, frame);
    fill(8, py, 1, ph, frame);
    fill(W - 9, py, 1, ph, frame);
    text(16, py + 5, 1, C_DIM, "SONG RECOGNITION");
    double prog = 0;
    int s = songid_state(&prog);
    int blink = (SDL_GetTicks() / 400) & 1;
    if (s == SID_LISTEN) {
        int left = (int)ceil(SONGID_SECONDS * (1 - prog));
        char t[48];
        snprintf(t, sizeof t, "LISTENING  %d S", left);
        text(16, py + 22, 2, C_WARN, t);
        /* segmented progress bar, one segment per second (cockpit style) */
        int bx = 220, bw = W - 16 - 8 - bx, seg = bw / SONGID_SECONDS;
        int lit = (int)(prog * SONGID_SECONDS + 0.999);
        for (int i = 0; i < SONGID_SECONDS; i++)
            fill(bx + i * seg, py + 24, seg - 3, 12, i < lit ? C_WARN : 0xFF2A3440u);
        text(220, py + 40, 1, C_DIM, "KEEP THE STATION TUNED");
    } else if (s == SID_SEARCH) {
        text(16, py + 22, 2, blink ? C_WARN : mix_colour(C_PANEL, C_WARN, 110), "ASKING SHAZAM...");
    } else if (song_last_ok && SDL_GetTicks() - song_last_time < 30000) {
        if (song_last.found) {
            text(16, py + 22, 2, C_GOOD, "FOUND");
            char t[400];
            snprintf(t, sizeof t, "%s  -  %s", song_last.title, song_last.artist);
            sg_text(86, py + 20, C_TEXT, t, W - 24 - 86);
        } else {
            const char *m = song_last.err[0] ? song_last.err : "NO MATCH - TRY AGAIN WHEN THE MUSIC IS CLEARER";
            char t[160];
            snprintf(t, sizeof t, "%s", m);
            for (char *p = t; *p; p++) *p = (char)toupper((unsigned char)*p);
            text(16, py + 24, 1, song_last.err[0] && !strstr(song_last.err, "quiet") && !strstr(song_last.err, "No music")
                                  ? C_BAD : C_DIM, t);
            text(16, py + 38, 1, C_TEXT, "PRESS X TO TRY AGAIN");
        }
    } else {
        text(16, py + 22, 2, C_TEXT, "PRESS X");
        text(110, py + 26, 1, C_DIM, "TO RECOGNISE THE SONG PLAYING NOW");
    }

    /* ---- list ---- */
    char hd[64];
    snprintf(hd, sizeof hd, "RECOGNISED SONGS  %d", song_n);
    text(12, SG_TOP - 10, 1, C_DIM, hd);
    if (!song_n) {
        text(12, SG_TOP + 14, 1, C_DIM, "NO SONGS YET");
    } else {
        if (song_sel < song_top) song_top = song_sel;
        if (song_sel >= song_top + SG_ROWS) song_top = song_sel - SG_ROWS + 1;
        for (int r = 0; r < SG_ROWS && song_top + r < song_n; r++) {
            int i = song_top + r, y = SG_TOP + r * SG_ROW;
            song_entry *e = &songs[i];
            int selr = i == song_sel;
            if (selr) {
                fill(8, y, W - 16, SG_ROW - 4, C_PANEL);
                fill(8, y, 3, SG_ROW - 4, song_del_idx == i && SDL_GetTicks() - song_del_time < 4000 ? C_BAD : C_ACCENT);
            } else fill(14, y + SG_ROW - 3, W - 28, 1, C_GRID);
            char when[40], fq[48];
            sg_when(e, when, sizeof when);
            /* "MHz" / "kHz" with the lower-case glyphs the header uses (FONT_k, FONT_z) */
            if (e->freq >= 1000000) snprintf(fq, sizeof fq, "%.3f MH" FONT_z " %s", e->freq / 1e6, e->mode);
            else snprintf(fq, sizeof fq, "%.0f " FONT_k "H" FONT_z " %s", e->freq / 1e3, e->mode);
            int rw = text_w(when, 1) > text_w(fq, 1) ? text_w(when, 1) : text_w(fq, 1);
            int tx = 18, tw = W - 24 - rw - 12 - tx;
            sg_text(tx, y + 3, selr ? C_TEXT : 0xFFC9D3DCu, e->title, tw);
            char sub[400];
            if (e->album[0] && strcmp(e->album, e->title))
                snprintf(sub, sizeof sub, "%s  /  %s%s%s%s", e->artist, e->album, e->year[0] ? " (" : "", e->year, e->year[0] ? ")" : "");
            else snprintf(sub, sizeof sub, "%s%s%s%s", e->artist, e->year[0] ? " (" : "", e->year, e->year[0] ? ")" : "");
            sg_text(tx, y + 21, selr ? C_FREQ : C_DIM, sub, tw);
            text(W - 18 - text_w(when, 1), y + 6, 1, C_DIM, when);
            text(W - 18 - text_w(fq, 1), y + 24, 1, selr ? C_ACCENT : C_DIM, fq);
        }
        if (song_n > SG_ROWS) { /* scroll position */
            int sh = BAR_Y - 20 - SG_TOP, th = sh * SG_ROWS / song_n;
            if (th < 8) th = 8;
            int ty = SG_TOP + (sh - th) * song_top / (song_n - SG_ROWS);
            fill(W - 6, SG_TOP, 2, sh, C_GRID);
            fill(W - 6, ty, 2, th, C_DIM);
        }
    }
    const char *ft = "X RECOGNISE   A DETAILS   UP/DOWN SELECT   L2 L2 DELETE   B CLOSE";
    text(12, BAR_Y - 12, 1, C_DIM, ft);
}

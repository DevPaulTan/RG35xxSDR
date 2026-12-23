/* World clock (Select + L2): a wireframe world map in place of the spectrum and
 * waterfall, with your position and the receiver's as dots, the great-circle path
 * between them, day / night, and both local times.
 *
 * Map: equirectangular (plate carree), same scale on both axes, 360 degrees over
 * the 640-pixel width (1.78 px per degree), latitudes 84 N .. 60 S. Borders are
 * the Natural Earth 1:50m outlines from countries.bin; grid every 15 degrees (one
 * hour of time per meridian), equator / Greenwich brighter, tropics and polar
 * circles dotted. Receiver time zone from tzmap.bin (timezone-boundary-builder),
 * its offset (daylight saving included) from the device's zoneinfo. Included
 * from main.c. */

#define WC_Y      SCALE_Y                     /* map top */
#define WC_LAT0   84.0                        /* top latitude */
#define WC_LAT1   -60.0                       /* bottom latitude */
#define WC_PPD    ((double)W / 360.0)         /* pixels per degree */
#define WC_H      ((int)((WC_LAT0 - WC_LAT1) * WC_PPD + 0.5)) /* 256 */
#define WC_INFO_Y (WC_Y + WC_H)

static int wc_open;
static uint8_t wc_mask[256][W]; /* 0 sea, 1 minor grid, 2 dotted circle, 3 major grid, 4 border */
static int wc_mask_ok;
static uint32_t wc_img[256][W]; /* map with day / night, rebuilt every 30 s */
static time_t wc_img_t;

static double wc_x(double lon) { return (lon + 180.0) * WC_PPD; }
static double wc_y(double lat) { return (WC_LAT0 - lat) * WC_PPD; }

static void wc_plot(int x, int y, uint8_t v)
{
    if (x < 0 || x >= W || y < 0 || y >= WC_H) return;
    if (wc_mask[y][x] < v) wc_mask[y][x] = v;
}

static void wc_line(double x0, double y0, double x1, double y1, uint8_t v)
{
    double dx = x1 - x0, dy = y1 - y0;
    int n = (int)ceil(fmax(fabs(dx), fabs(dy)));
    if (n < 1) n = 1;
    for (int i = 0; i <= n; i++) {
        double t = (double)i / n;
        wc_plot((int)floor(x0 + dx * t), (int)floor(y0 + dy * t), v);
    }
}

static void wc_build_mask(void)
{
    memset(wc_mask, 0, sizeof wc_mask);
    /* grid: meridians every 15 degrees, parallels every 15 degrees */
    for (int lon = -180; lon <= 180; lon += 15) {
        int x = (int)floor(wc_x(lon));
        if (x >= W) x = W - 1;
        for (int y = 0; y < WC_H; y++) wc_plot(x, y, lon == 0 ? 3 : 1);
    }
    for (int lat = -60; lat <= 75; lat += 15) {
        int y = (int)floor(wc_y(lat));
        for (int x = 0; x < W; x++) wc_plot(x, y, lat == 0 ? 3 : 1);
    }
    /* tropics and polar circles, dotted */
    static const double circ[] = { 23.44, -23.44, 66.56 };
    for (int i = 0; i < 3; i++) {
        int y = (int)floor(wc_y(circ[i]));
        for (int x = 0; x < W; x += 3) wc_plot(x, y, 2);
    }
    /* country borders and coasts */
    int nc = country_count();
    for (int c = 0; c < nc; c++)
        for (int r = 0; r < country_rings(c); r++) {
            int n;
            const int16_t *p = country_ring(c, r, &n);
            for (int k = 1; k < n; k++) {
                double lo0 = p[2 * k - 2] / 100.0, la0 = p[2 * k - 1] / 100.0;
                double lo1 = p[2 * k] / 100.0, la1 = p[2 * k + 1] / 100.0;
                if (fabs(lo1 - lo0) > 180) continue; /* crosses the date line */
                wc_line(wc_x(lo0), wc_y(la0), wc_x(lo1), wc_y(la1), 4);
            }
        }
    wc_mask_ok = 1;
}

static uint32_t wc_mix(uint32_t a, uint32_t b, double t) /* t 0 = a, 1 = b */
{
    if (t <= 0) return a;
    if (t >= 1) return b;
    int r = (int)(((a >> 16) & 255) * (1 - t) + ((b >> 16) & 255) * t);
    int g = (int)(((a >> 8) & 255) * (1 - t) + ((b >> 8) & 255) * t);
    int bl = (int)((a & 255) * (1 - t) + (b & 255) * t);
    return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)bl;
}

/* Sub-solar point (where the sun is overhead) for a UTC time. */
static void wc_sun(time_t utc, double *dec_deg, double *lon_deg)
{
    double d = (double)utc / 86400.0 - 10957.5; /* days since J2000.0 */
    double g = fmod(357.529 + 0.98560028 * d, 360.0) * M_PI / 180;
    double q = fmod(280.459 + 0.98564736 * d, 360.0);
    double L = (q + 1.915 * sin(g) + 0.020 * sin(2 * g)) * M_PI / 180;
    double e = (23.439 - 0.00000036 * d) * M_PI / 180;
    double ra = atan2(cos(e) * sin(L), cos(L)) * 180 / M_PI;
    *dec_deg = asin(sin(e) * sin(L)) * 180 / M_PI;
    double eqt = q - ra; /* equation of time, degrees */
    eqt = fmod(eqt + 540.0, 360.0) - 180.0;
    double utc_h = fmod((double)utc, 86400.0) / 3600.0;
    *lon_deg = -15.0 * (utc_h - 12.0) - eqt;
    *lon_deg = fmod(*lon_deg + 540.0, 360.0) - 180.0;
}

static void wc_build_image(time_t utc)
{
    double dec, slon;
    wc_sun(utc, &dec, &slon);
    double sd = sin(dec * M_PI / 180), cd = cos(dec * M_PI / 180);
    static double cosh_[W];
    for (int x = 0; x < W; x++) {
        double lon = (x + 0.5) / WC_PPD - 180.0;
        cosh_[x] = cos((lon - slon) * M_PI / 180);
    }
    const uint32_t day_bg = 0xFF0B1A2Au, night_bg = 0xFF03070Cu;
    static const uint32_t day_c[5] = { 0, 0xFF1A3346u, 0xFF2A4E66u, 0xFF3D7590u, 0xFF4BE3B0u };
    static const uint32_t night_c[5] = { 0, 0xFF0F1D29u, 0xFF16293Au, 0xFF234257u, 0xFF23826Au };
    for (int y = 0; y < WC_H; y++) {
        double lat = WC_LAT0 - (y + 0.5) / WC_PPD;
        double sl = sin(lat * M_PI / 180), cl = cos(lat * M_PI / 180);
        for (int x = 0; x < W; x++) {
            double el = asin(sl * sd + cl * cd * cosh_[x]) * 180 / M_PI; /* sun elevation */
            double night = (0.0 - el) / 12.0 + 0.5; /* twilight: +6 .. -6 degrees */
            if (night < 0) night = 0;
            if (night > 1) night = 1;
            int m = wc_mask[y][x];
            uint32_t c = m ? wc_mix(day_c[m], night_c[m], night) : wc_mix(day_bg, night_bg, night);
            if (!m && fabs(el) < 0.45) c = 0xFF3A3420u; /* the terminator (grey line) */
            wc_img[y][x] = c;
        }
    }
    wc_img_t = utc;
}

static time_t wc_utc_now(void)
{
    double u;
    if (app_utc(&u)) return (time_t)floor(u); /* NTP first */
    return time(NULL);
}

static long wc_my_offset(void)
{
    if (clk.ok) return clk.offset;
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    return tm.tm_gmtoff;
}

/* the receiver's time zone and offset, looked up when it changes and every 10 min */
static char wc_rx_tz[64];
static long wc_rx_off;
static int wc_rx_off_ok;
static Uint32 wc_rx_t;
static double wc_rx_lat = 1e9, wc_rx_lon = 1e9;

static void wc_rx_update(void)
{
    if (!st.server.has_pos) { wc_rx_tz[0] = 0; wc_rx_off_ok = 0; return; }
    Uint32 now = SDL_GetTicks();
    int moved = st.server.lat != wc_rx_lat || st.server.lon != wc_rx_lon;
    if (!moved && wc_rx_t && now - wc_rx_t < 600000) return;
    wc_rx_lat = st.server.lat;
    wc_rx_lon = st.server.lon;
    wc_rx_t = now;
    snprintf(wc_rx_tz, sizeof wc_rx_tz, "%s", tz_at(st.server.lat, st.server.lon));
    long off;
    wc_rx_off_ok = nc_tz_offset(wc_rx_tz, &off) == 0;
    if (wc_rx_off_ok) wc_rx_off = off;
    else if (!strncmp(wc_rx_tz, "Etc/GMT", 7) && wc_rx_tz[7]) { /* sea zones: sign is reversed by POSIX convention */
        wc_rx_off = -atol(wc_rx_tz + 7) * 3600L;
        wc_rx_off_ok = 1;
    }
    fprintf(stderr, "[worldclock] receiver %.3f,%.3f zone %s offset %s%ld s\n", st.server.lat, st.server.lon,
            wc_rx_tz[0] ? wc_rx_tz : "?", wc_rx_off_ok ? "" : "unknown ", wc_rx_off);
}

static void wc_disc(int cx, int cy, int r, uint32_t c)
{
    for (int dy = -r; dy <= r; dy++)
        for (int dx = -r; dx <= r; dx++)
            if (dx * dx + dy * dy <= r * r + r) {
                int x = cx + dx, y = cy + dy;
                if (x >= 0 && x < W && y >= WC_Y && y < WC_Y + WC_H) fb[y * W + x] = c;
            }
}

static void wc_ring(int cx, int cy, int r, uint32_t c)
{
    for (int a = 0; a < 360; a += 3) {
        int x = cx + (int)lround(r * cos(a * M_PI / 180)), y = cy + (int)lround(r * sin(a * M_PI / 180));
        if (x >= 0 && x < W && y >= WC_Y && y < WC_Y + WC_H) fb[y * W + x] = c;
    }
}

static void wc_pset(int x, int y, uint32_t c)
{
    if (x >= 0 && x < W && y >= WC_Y && y < WC_Y + WC_H) fb[y * W + x] = c;
}

/* dashed segment in map pixels; *run carries the dash phase along the path */
static void wc_seg(double x0, double y0, double x1, double y1, double *run, uint32_t c)
{
    double dx = x1 - x0, dy = y1 - y0, len = sqrt(dx * dx + dy * dy);
    int n = (int)ceil(len * 2) + 1;
    for (int i = 0; i <= n; i++) {
        double t = (double)i / n, d = *run + t * len;
        if (fmod(d, 7.0) >= 4.0) continue; /* 4 px dash, 3 px gap */
        int x = (int)floor(x0 + dx * t), y = WC_Y + (int)floor(y0 + dy * t);
        wc_pset(x, y, c);
        wc_pset(x, y + 1, c); /* 2 px thick */
    }
    *run += len;
}

/* little open arrow at the map edge where the path wraps round (dir -1 left, +1 right) */
static void wc_wrap_mark(int x, double y, int dir, uint32_t c)
{
    int yy = WC_Y + (int)floor(y);
    for (int k = 0; k < 5; k++) {
        wc_pset(x - dir * k, yy - k, c);
        wc_pset(x - dir * k, yy + 1 + k, c);
    }
}

/* shortest (great-circle) path between the two points, dashed, drawn over
 * the map; where it crosses the 180° line it is cut exactly at the edge on
 * both sides and marked with arrows */
static double wc_path(double la1, double lo1, double la2, double lo2)
{
    double p1 = la1 * M_PI / 180, l1 = lo1 * M_PI / 180, p2 = la2 * M_PI / 180, l2 = lo2 * M_PI / 180;
    double ax = cos(p1) * cos(l1), ay = cos(p1) * sin(l1), az = sin(p1);
    double bx = cos(p2) * cos(l2), by = cos(p2) * sin(l2), bz = sin(p2);
    double dot = ax * bx + ay * by + az * bz;
    if (dot > 1) dot = 1;
    if (dot < -1) dot = -1;
    double ang = acos(dot);
    if (ang < 1e-6) return 0;
    const uint32_t c = 0xFFC8D2DCu;
    int n = (int)(ang * 180 / M_PI * 2) + 2; /* a point every half degree */
    double run = 0, plat = 0, plon = 0;
    for (int i = 0; i <= n; i++) {
        double t = (double)i / n, s = sin(ang);
        double f1 = sin((1 - t) * ang) / s, f2 = sin(t * ang) / s;
        double x = f1 * ax + f2 * bx, y = f1 * ay + f2 * by, z = f1 * az + f2 * bz;
        double lat = atan2(z, sqrt(x * x + y * y)) * 180 / M_PI, lon = atan2(y, x) * 180 / M_PI;
        if (i) {
            double dl = lon - plon;
            if (fabs(dl) > 180) { /* crosses the date line: split at ±180 */
                double e1 = plon > 0 ? 180 : -180, l2u = lon + (plon > 0 ? 360 : -360);
                double f = (e1 - plon) / (l2u - plon), lc = plat + (lat - plat) * f;
                double ex1 = e1 > 0 ? W - 0.01 : 0, ex2 = e1 > 0 ? 0 : W - 0.01;
                wc_seg(wc_x(plon), wc_y(plat), ex1, wc_y(lc), &run, c);
                wc_seg(ex2, wc_y(lc), wc_x(lon), wc_y(lat), &run, c);
                wc_wrap_mark(e1 > 0 ? W - 1 : 0, wc_y(lc), e1 > 0 ? 1 : -1, c);
                wc_wrap_mark(e1 > 0 ? 5 : W - 6, wc_y(lc), e1 > 0 ? 1 : -1, c);
            } else {
                wc_seg(wc_x(plon), wc_y(plat), wc_x(lon), wc_y(lat), &run, c);
            }
        }
        plat = lat;
        plon = lon;
    }
    return ang * 6371.0;
}

static void wc_upper(char *s) { for (; *s; s++) *s = (char)toupper((unsigned char)*s); }

static void wc_time_str(time_t local, char *t, size_t tn, char *d, size_t dn)
{
    struct tm tm;
    gmtime_r(&local, &tm);
    static const char *wd[] = { "SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT" };
    static const char *mo[] = { "JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC" };
    if (st.clock24) snprintf(t, tn, "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    else snprintf(t, tn, "%d:%02d:%02d %s", tm.tm_hour % 12 ? tm.tm_hour % 12 : 12, tm.tm_min, tm.tm_sec,
                  tm.tm_hour < 12 ? "AM" : "PM");
    snprintf(d, dn, "%s %d %s", wd[tm.tm_wday], tm.tm_mday, mo[tm.tm_mon]);
}

static void wc_off_str(long off, char *s, size_t n)
{
    long a = labs(off);
    if (a % 3600) snprintf(s, n, "UTC%c%ld:%02ld", off < 0 ? '-' : '+', a / 3600, (a % 3600) / 60);
    else if (a) snprintf(s, n, "UTC%c%ld", off < 0 ? '-' : '+', a / 3600);
    else snprintf(s, n, "UTC");
}

/* one clock panel: x .. x+w, dot colour, title, place, time */
static void wc_panel(int x, int w, uint32_t dotc, const char *title, const char *place, int ok, time_t local,
                     long off, const char *extra)
{
    int y = WC_INFO_Y + 8;
    fill(x + 4, y + 1, 7, 7, dotc);
    text(x + 16, y, 1, C_DIM, title);
    char pl[64];
    snprintf(pl, sizeof pl, "%s", place);
    wc_upper(pl);
    while (pl[0] && text_w(pl, 1) > w - 8) pl[strlen(pl) - 1] = 0;
    text(x + 4, y + 14, 1, C_TEXT, pl);
    if (!ok) {
        text(x + 4, y + 40, 2, C_DIM, "TIME UNKNOWN");
        return;
    }
    char t[32], d[32], o[24], line[96];
    wc_time_str(local, t, sizeof t, d, sizeof d);
    text(x + 4, y + 30, 3, dotc, t);
    wc_off_str(off, o, sizeof o);
    snprintf(line, sizeof line, "%s  %s%s%s", d, o, extra && extra[0] ? "  " : "", extra ? extra : "");
    while (line[0] && text_w(line, 1) > w - 8) line[strlen(line) - 1] = 0;
    text(x + 4, y + 60, 1, C_TEXT, line);
}

static void draw_worldclock(void)
{
    if (!wc_mask_ok) wc_build_mask();
    time_t utc = wc_utc_now();
    if (!wc_img_t || llabs((long long)(utc - wc_img_t)) >= 30) wc_build_image(utc);
    for (int y = 0; y < WC_H; y++) memcpy(fb + (WC_Y + y) * W, wc_img[y], W * 4);

    /* grid labels: longitude along the bottom, latitude on the left */
    for (int lon = -150; lon <= 150; lon += 30) {
        char lb[8];
        snprintf(lb, sizeof lb, lon ? "%d%c" : "0", abs(lon), lon < 0 ? 'W' : 'E');
        int x = (int)floor(wc_x(lon)) - text_w(lb, 1) / 2;
        text(x, WC_Y + WC_H - 10, 1, 0xFF4F6B80u, lb);
    }
    for (int lat = -45; lat <= 75; lat += 15) {
        if (lat == 0) continue;
        char lb[8];
        snprintf(lb, sizeof lb, "%d%c", abs(lat), lat < 0 ? 'S' : 'N');
        text(3, WC_Y + (int)floor(wc_y(lat)) + 2, 1, 0xFF4F6B80u, lb);
    }
    text(3, WC_Y + (int)floor(wc_y(0)) + 2, 1, 0xFF6F8BA0u, "EQ");

    /* UTC, top right */
    {
        char t[32], d[32], u[48];
        wc_time_str(utc, t, sizeof t, d, sizeof d);
        snprintf(u, sizeof u, "UTC %s", t);
        int x = W - 6 - text_w(u, 1);
        tint(x - 4, WC_Y + 3, text_w(u, 1) + 8, 11, C_BG, 200);
        text(x, WC_Y + 5, 1, C_DIM, u);
    }

    wc_rx_update();
    int have_me = !isnan(st.my_lat) && !isnan(st.my_lon), have_rx = st.server.has_pos;
    double km = -1;
    if (have_me && have_rx) km = wc_path(st.my_lat, st.my_lon, st.server.lat, st.server.lon);

    /* dots, with a slow pulse ring */
    double ph = (SDL_GetTicks() % 1600) / 1600.0;
    const uint32_t me_c = C_FREQ /* yellow */, rx_c = 0xFF4DA6FFu /* blue */;
    if (have_rx) {
        int x = (int)floor(wc_x(st.server.lon)), y = WC_Y + (int)floor(wc_y(st.server.lat));
        wc_ring(x, y, 5 + (int)(ph * 7), wc_mix(rx_c, 0xFF0B1A2Au, ph));
        wc_disc(x, y, 4, rx_c);
        wc_disc(x, y, 1, 0xFFFFFFFFu);
        text(x + 8, y - 11, 1, rx_c, "RX");
    }
    if (have_me) {
        int x = (int)floor(wc_x(st.my_lon)), y = WC_Y + (int)floor(wc_y(st.my_lat));
        wc_ring(x, y, 5 + (int)(ph * 7), wc_mix(me_c, 0xFF0B1A2Au, ph));
        wc_disc(x, y, 4, me_c);
        wc_disc(x, y, 1, 0xFFFFFFFFu);
        text(x + 8, y + 5, 1, me_c, "YOU");
    }

    /* the two clocks */
    fill(0, WC_INFO_Y, W, BAR_Y - WC_INFO_Y, C_BG);
    fill(0, WC_INFO_Y, W, 1, C_GRID);
    fill(W / 2, WC_INFO_Y + 6, 1, BAR_Y - WC_INFO_Y - 12, C_GRID);
    long my_off = wc_my_offset();
    wc_panel(8, W / 2 - 12, me_c, "MY TIME", st.my_place[0] ? st.my_place : "YOUR LOCATION", 1,
             utc + my_off, my_off, NULL);

    char place[96], diff[48] = "";
    if (st.server.loc[0] && st.server.country[0] && !strstr(st.server.loc, st.server.country))
        snprintf(place, sizeof place, "%s, %s", st.server.loc, st.server.country);
    else if (st.server.loc[0]) snprintf(place, sizeof place, "%s", st.server.loc);
    else if (st.server.country[0]) snprintf(place, sizeof place, "%s - %s", st.server.name, st.server.country);
    else snprintf(place, sizeof place, "%s", st.server.host[0] ? st.server.name : "NO RECEIVER");
    if (wc_rx_off_ok) {
        long d = wc_rx_off - my_off, a = labs(d);
        if (!d) snprintf(diff, sizeof diff, "SAME AS YOU");
        else if (a % 3600) snprintf(diff, sizeof diff, "%ldH%02ld %s", a / 3600, (a % 3600) / 60, d < 0 ? "BEHIND" : "AHEAD");
        else snprintf(diff, sizeof diff, "%ldH %s", a / 3600, d < 0 ? "BEHIND" : "AHEAD");
    }
    wc_panel(W / 2 + 8, W / 2 - 12, rx_c, "RECEIVER TIME", place, wc_rx_off_ok, utc + wc_rx_off, wc_rx_off, diff);
    if (!have_rx && st.server.host[0]) text(W / 2 + 12, WC_INFO_Y + 74, 1, C_DIM, "RECEIVER POSITION NOT IN THE LISTS");

    /* bottom line: distance and how to close */
    char foot[96];
    if (km >= 0) snprintf(foot, sizeof foot, "DISTANCE %.0f KM  (%.0f MI)", km, km / 1.609344);
    else snprintf(foot, sizeof foot, "%s", have_me ? "" : "YOUR LOCATION UNKNOWN (NEEDS INTERNET)");
    text(12, BAR_Y - 14, 1, C_DIM, foot);
    char cl[96]; /* the keys as mapped now (Settings > Controls); the stick press on the H */
    if (!ctl_row_hidden(FN_LS_WCLOCK) && ctl.bind[FN_LS_WCLOCK])
        snprintf(cl, sizeof cl, "%s OR %s  CLOSE", ctl_str(FN_WCLOCK), ctl_str(FN_LS_WCLOCK));
    else snprintf(cl, sizeof cl, "%s  CLOSE", ctl_str(FN_WCLOCK));
    text(W - 12 - text_w(cl, 1), BAR_Y - 14, 1, C_DIM, cl);
}

static void worldclock_toggle(void)
{
    wc_open = !wc_open;
    if (wc_open) { wc_rx_t = 0; song_open = 0; } /* look the receiver's zone up again now; one page at a time */
    if (!wc_open) { show_toast("World clock off"); return; }
    char m[128]; /* the keys as mapped now (Settings > Controls), the stick press too on the H */
    if (!ctl_row_hidden(FN_LS_WCLOCK) && ctl.bind[FN_LS_WCLOCK])
        snprintf(m, sizeof m, "World clock  (%s or %s closes)", ctl_str(FN_WCLOCK), ctl_str(FN_LS_WCLOCK));
    else snprintf(m, sizeof m, "World clock  (%s closes)", ctl_str(FN_WCLOCK));
    show_toast(m);
}

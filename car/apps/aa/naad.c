/* naad.c -- NATIVE ANDROID AUTO DAEMON (car/apps/aa/notes/native-aa-design.md).
 *
 * One process, outside HmiMain: an app of the platform (car/platform/README.md), started by the supervisor cicsup when the user
 * presses "Open" on its HMI page (manifest: app.conf).  HmiMain runs none of this code: the platform shim inside it only forwards
 * focus and iDrive keys through the app's slot of the shared memory (car/platform/cicapps.h).
 *
 *   transport + TLS + AA channels : libcicaa.so (third_party/bmw-cic-androidauto, PolyForm Noncommercial; loaded with dlopen from
 *                                   AAP_LIB, unmodified), over the car's USB (io-usb)
 *   video                          : upstream's cicaalive (unmodified), a child of naad while AA is shown: it reads libcicaa's ring
 *                                   and feeds the DM642 video DSP through the car's libdspipc.so (its header explains the protocol).
 *                                   The DSP's stock image refuses AA's 800 pixel wide video, so a picture needs the patched image:
 *                                   upstream's dspload makes it from the car's own file, in RAM (/dev/shmem), links it over the
 *                                   original in RAM and restarts the DSP; a CIC restart brings the original back.  Only with
 *                                   dsp_patch = on (naa.conf / the page; default off); off = the DSP is left alone, no picture.
 *   picture position               : the video displayable (cid 28, registered by CicHighEceUsaRoot) is resized and moved with the
 *                                   layermanager calls Root uses for its own video, and shown together with the HMI's or alone.
 *   video route                    : the route module naaroute (car/apps/aa/notes/route-module.md), run before the first picture
 *                                   after a focus gain (`set`: DSP642 -> video capture, crop, deinterlace via /dev/videoctrl) and
 *                                   on focus loss / exit (`restore`).  Refused (unknown firmware) = no picture, AA keeps running.
 *   input                          : shim ring -> cicaa_input (rotary REL, Android keycodes: AAPlugin's default keymap + naa.conf)
 *   audio                          : none (phone audio over Bluetooth; libcicaa's default "BT audio" mode; audio=usb in naa.conf
 *                                   is accepted, logged as not available yet, and falls back to Bluetooth)
 *   configuration                  : NAA_DIR/naa.conf, the ONE settings file (car/apps/aa/naa.conf documents every key), read at
 *                                   start (= the first Open) and again before a new phone session after an edit.  naad turns it into
 *                                   libcicaa's flag files (logs.on, video.txt, driver.txt, gps.txt; aaaudio.on/video.txt
 *                                   removed) and the route module's route.conf.  Invalid values: logged, default used.
 *   settings page                  : naad declares the user-facing keys in its slot (appset.h); the platform shim shows them
 *                                   on the app's HMI page; a choice there comes back through shared memory and naad rewrites that
 *                                   one value in naa.conf (temp + rename), applies it, publishes the state (design 3a.1).
 *   screen ownership               : the HMI's focus word.  focus 1 -> picture on; 0 -> picture off, cicaalive stopped (the DSP is
 *                                   the HMI's again), next focus = fresh start with a new IDR.  The video displayable is shown under
 *                                   the HMI's (normal, native) or alone (modes that cover the CIC's left column) and shown again
 *                                   every 500 ms for the first REASSERT_MS only (HmiMain re-shows its own set while it opens a page,
 *                                   emu/app-notes run X3/X4); after that the HMI wins.
 *   rear-view camera               : it uses the same capture and the same displayable, and always wins.  naad looks at the capture's
 *                                   state (caprec.h, read only) before every layermanager call and makes none while the HMI uses the
 *                                   capture; the picture is then switched off, no key goes to the phone, and the picture comes
 *                                   back when the capture has been free for a second and the page still has the focus.
 *   status                         : a short text in its slot ("waiting for phone", "connected", ...): the page's "Status:" line.
 *   settings without a session     : `naad --settings` / `naad --set KEY=VALUE` (the supervisor, while naad does not run): the page's
 *                                    settings from naa.conf / one change stored; nothing else starts
 *   restore                        : `naad --restore` (an on_death hook of app.conf, run by the supervisor after a crash or hang):
 *                                   shows the HMI again and puts the video displayable back to its registered place, both only if the HMI does
 *                                   not use the capture (cicaalive ends by itself when naad is gone).
 * The same program runs in the emulator and in the car.  Nothing here writes flash or opens a car device for writing; the DSP restart
 * is dspload's (a devctl to the DSP's driver), once per CIC boot.
 * Output lines: NAAD ... (the supervisor writes them to log/naa.log, or the console in the emulator image; the cic tests read them). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <signal.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/neutrino.h>
#include <sys/wait.h>
#include <spawn.h>
#include <errno.h>
#include <stddef.h>
extern char **environ;
#include "cicapps.h"
#include "aa_ring.h"        /* upstream interface header (ring layout), PolyForm Noncommercial */
#include "hdview.h"
#include "caprec.h"         /* who uses the video capture (shared with naaroute) */
#include "aap_paths.h"      /* upstream paths / geometry / CICAA_IN_* (PolyForm Noncommercial) */

extern int lmgrComponentConnect(void);
extern int lmgrShowDisplayables(int *, int, int);
extern int lmgrResizeDisplayable(int cid, int w, int h);
extern int lmgrSetDestinationViewport(int cid, int x, int y, int w, int h, int display);

#ifndef NAA_DIR
#define NAA_DIR "/mnt/hbuser/cicapps/apps/aa" /* the app's directory: naa.conf; same dir as libcicaa's AAP_DIR (car/apps/aa/include) */
#endif
#ifndef NAA_PRIO
#define NAA_PRIO 10                             /* below HmiMain (11): the HMI thread always wins */
#endif
#ifndef NAA_ROUTE
#define NAA_ROUTE NAA_DIR "/naaroute"              /* route module, part of the app */
#endif
#define NAA_DSP_IMG "/dev/shmem/dvd_dm642_aa.bin"  /* the patched DSP image: in RAM like the link to it, both gone after a CIC restart */
#define VIDEO_CID 28                            /* the video displayable (Carmine layer 6), registered by CicHighEceUsaRoot as 1280x480 */
#define HMI_CID   256
#define REASSERT_MS 3000                        /* HmiMain shows its own set for up to ~2 s after Open (native-aa-design.md 5.1) */
#define CAP_LOOK_MS 100                         /* how often the video thread looks at the capture while the picture is on (or waits) */
#define CAP_FREE_MS 1000                        /* the capture must be free this long before the picture comes back */

static CicAppsShm *P;
static CicApp *S;                               /* this app's slot (CICAPP_SLOT from the supervisor) */
enum { SESS_IDLE, SESS_STARTING, SESS_RUNNING, SESS_VIDEO, SESS_ENDED, SESS_NOLIB };
static unsigned g_sess = SESS_IDLE;             /* phone session state (this daemon's own) */
static volatile unsigned g_frames;              /* video frames that arrived for cicaalive this session (ring) */
enum { V_OFF, V_ON, V_NOPATCH, V_FAIL, V_TAKEN };
static volatile int live_stale;                 /* a setting changed: a cicaalive kept in the background has the old value */
static volatile int g_video;                    /* the picture: off, on, needs dsp_patch = on, failed (route or DSP), the HMI has the capture */
static volatile int g_stop;
static long t0;
static FILE *g_logf;                            /* NAA_DIR/logs/naad.log while logging=on */
static long ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000L + t.tv_nsec / 1000000L; }
static void nap_ms(int n) { struct timespec t; t.tv_sec = n / 1000; t.tv_nsec = (n % 1000) * 1000000L; nanosleep(&t, 0); }
static void on_sig(int s) { (void)s; g_stop = 1; }
#define LOG(...) do { long t_ = ms() - t0; printf("NAAD +%ld ", t_); printf(__VA_ARGS__); printf("\n"); fflush(stdout); \
    if (g_logf) { fprintf(g_logf, "+%ld ", t_); fprintf(g_logf, __VA_ARGS__); fputc('\n', g_logf); fflush(g_logf); } } while (0)

/* ---------------- configuration: NAA_DIR/naa.conf ----------------
 * key = value lines, '#' starts a comment, the last value of a key wins, unknown keys / invalid values are logged and the
 * default is used.  car/apps/aa/naa.conf is the documented default (every key, its values and what it does). */
#define NAA_CONF NAA_DIR "/naa.conf"
#define ROUTE_CONF NAA_DIR "/route.conf"           /* the route module's input (naaroute.c): generated here, never by hand */
static const char *const ONOFF[] = { "off", "on" }, *const AUDIO[] = { "bt", "usb" }, *const DRIVER[] = { "left", "right" },
                         *const GPS[] = { "phone", "car" }, *const ROUTE[] = { "off", "di", "full" },
                         *const DEINT[] = { "bob", "weave", "odd" }, *const BCS[] = { "keep", "neutral" };
static const unsigned short KEYMAP_DEF[16] = { [2] = 4, [8] = 23, [9] = 19, [10] = 20, [11] = 21, [12] = 22 };   /* AAPlugin defaults */
typedef struct {
    int dsp_patch, logging, autoconnect, audio, driver, gps, vlead, route, deint, bcs, vp[4];   /* vp[2] 0 = auto */
    unsigned short keymap[16];
} Conf;
static Conf C;
static int g_scr_w = 1280, g_scr_h = 480;       /* the screen (hd_screen) */
static const short g_geo[8] = AAP_GEOM_FULL;     /* geometry (overlay placement, capture crop) */

static void conf_defaults(Conf *c)
{
    memset(c, 0, sizeof *c);
    c->vlead = AAP_VLEAD_MS; c->route = 2; c->deint = 1;
    memcpy(c->keymap, KEYMAP_DEF, sizeof KEYMAP_DEF);
}
static char *trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t') s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}
static int lc_eq(const char *a, const char *b) { while (*a && *b && (*a | 32) == (*b | 32)) a++, b++; return !*a && !*b; }
/* integers separated by ' ' or ',' : count read, -1 on anything else */
static int nums(const char *s, int *v, int max)
{
    int k = 0;
    while (*s) {
        char *e; long x;
        while (*s == ' ' || *s == ',' || *s == '\t') s++;
        if (!*s) break;
        if (k == max) return -1;
        x = strtol(s, &e, 10); if (e == s || x < -100000 || x > 100000) return -1;
        v[k++] = (int)x; s = e;
        if (*s && *s != ' ' && *s != ',' && *s != '\t') return -1;
    }
    return k;
}
static int g_quiet;                             /* conf_read: first pass (only to know logging=on/off) prints nothing */
#define CLOG(...) do { if (!g_quiet) LOG(__VA_ARGS__); } while (0)
#define BAD(dflt) CLOG("CONF line %d: %s = '%s' is not valid (%s) -> default %s", ln, k, v, why, dflt)
static int choice(int ln, const char *k, const char *v, const char *const *names, int n, int dflt)
{
    char why[96] = "one of:"; int i;
    for (i = 0; i < n; i++) if (lc_eq(v, names[i])) return i;
    for (i = 0; i < n; i++) { strncat(why, " ", sizeof why - strlen(why) - 1); strncat(why, names[i], sizeof why - strlen(why) - 1); }
    BAD(names[dflt]);
    return dflt;
}
static void conf_line(Conf *c, int ln, char *k, char *v)
{
    Conf d; const char *why; int x[4], n;
    conf_defaults(&d);
    if (lc_eq(k, "dsp_patch")) c->dsp_patch = choice(ln, k, v, ONOFF, 2, d.dsp_patch);
    else if (lc_eq(k, "logging")) c->logging = choice(ln, k, v, ONOFF, 2, d.logging);
    else if (lc_eq(k, "autoconnect")) c->autoconnect = choice(ln, k, v, ONOFF, 2, d.autoconnect);
    else if (lc_eq(k, "audio")) c->audio = choice(ln, k, v, AUDIO, 2, d.audio);
    else if (lc_eq(k, "driver")) c->driver = choice(ln, k, v, DRIVER, 2, d.driver);
    else if (lc_eq(k, "gps")) c->gps = choice(ln, k, v, GPS, 2, d.gps);
    else if (lc_eq(k, "route")) c->route = choice(ln, k, v, ROUTE, 3, d.route);
    else if (lc_eq(k, "deinterlace")) c->deint = choice(ln, k, v, DEINT, 3, d.deint);
    else if (lc_eq(k, "bcs")) c->bcs = choice(ln, k, v, BCS, 2, d.bcs);
    else if (lc_eq(k, "video_lead_ms")) {
        n = nums(v, x, 1); why = "50..1000";
        if (n == 1 && x[0] >= 50 && x[0] <= 1000) c->vlead = x[0]; else { c->vlead = d.vlead; BAD("50"); }
    } else if (lc_eq(k, "route_viewport")) {
        why = "auto or x,y,w,h inside 720x576";
        if (lc_eq(v, "auto")) memset(c->vp, 0, sizeof c->vp);
        else if (nums(v, x, 4) == 4 && x[0] >= 0 && x[1] >= 0 && x[2] > 1 && x[3] > 1 && x[0] + x[2] <= 720 && x[1] + x[3] <= 576) memcpy(c->vp, x, sizeof x);
        else { memset(c->vp, 0, sizeof c->vp); BAD("auto"); }
    } else if (lc_eq(k, "keymap")) {          /* "cic:android ..." on top of the defaults; one bad pair is skipped, the rest kept */
        char *p = v, *t;
        memcpy(c->keymap, d.keymap, sizeof d.keymap);
        while ((t = strtok_r(p, " ,\t", &p))) {
            char *e; long ck = strtol(t, &e, 10), ak = -1;
            if (*e == ':') { char *e2; ak = strtol(e + 1, &e2, 10); if (e2 == e + 1 || *e2) ak = -1; }
            if (e == t || ck < 0 || ck > 15 || ck == 13 || ck == 14 || ak < 0 || ak > 1000)
                CLOG("CONF line %d: keymap pair '%s' is not valid (cic key 0..15 except 13/14 = rotary, android keycode 0..1000) -> skipped", ln, t);
            else c->keymap[ck] = (unsigned short)ak;
        }
    } else CLOG("CONF line %d: unknown key '%s' -> ignored", ln, k);
}
static void conf_read(Conf *c)
{
    char b[8192], *l, *nx; int fd = open(NAA_CONF, O_RDONLY), n, ln = 0;
    conf_defaults(c);
    if (fd < 0) { CLOG("CONF %s missing -> built-in defaults", NAA_CONF); return; }
    n = read(fd, b, sizeof b - 1); close(fd);
    if (n < 0) n = 0;
    b[n] = 0;
    if (n == (int)sizeof b - 1) CLOG("CONF %s longer than %d bytes: the rest is ignored", NAA_CONF, n);
    for (l = b; l; l = nx) {
        char *h, *eq, *k, *v;
        nx = strchr(l, '\n'); if (nx) *nx++ = 0;
        ln++;
        if ((h = strchr(l, '#'))) *h = 0;
        l = trim(l);
        if (!*l) continue;
        if (!(eq = strchr(l, '='))) { CLOG("CONF line %d: '%s' is not key = value -> ignored", ln, l); continue; }
        *eq = 0; k = trim(l); v = trim(eq + 1);
        conf_line(c, ln, k, v);
    }
}
static void put_txt(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, text, strlen(text)) != (int)strlen(text)) LOG("CONF cannot write %s", path);
    if (fd >= 0) close(fd);
}
/* 1 when naa.conf's size or mtime differs from the last conf_load (re-reads, and their log lines, only after an edit) */
static struct stat g_cst;
static int conf_changed(void)
{
    struct stat st; int r = stat(NAA_CONF, &st);
    if (r) st.st_size = -1, st.st_mtime = 0;
    return st.st_size != g_cst.st_size || st.st_mtime != g_cst.st_mtime;
}
/* pieces of the derived state, also used when a page setting is applied while a session runs (settings_apply) */
static void log_apply(void)                     /* naad.log now; libcicaa's logs.on is read at its next session start */
{
    if (C.logging) { mkdir(AAP_LOGDIR, 0755); if (!g_logf) g_logf = fopen(AAP_LOGDIR "/naad.log", "a"); }
    else if (g_logf) { fclose(g_logf); g_logf = 0; }
    /* logging: libcicaa's logs.on (cicaa.log) + naad.log (RAM stand-in /dev/shmem: no mkdir, the file names make the dir) */
    if (C.logging) { if (access(AAP_LOGS_ON, F_OK)) put_txt(AAP_LOGS_ON, ""); }
    else unlink(AAP_LOGS_ON);
}
static void route_write(void)                   /* route module input; naaroute reads it at `set` (the next focus gain) */
{
    int vp[4] = { 0, 0, g_geo[2], g_geo[3] };
    char r[160];
    if (C.vp[2]) memcpy(vp, C.vp, sizeof vp);
    if (vp[2] > 720) vp[2] = 720;               /* the capture takes at most 720 columns */
    snprintf(r, sizeof r, "# generated by naad from naa.conf (at start and after an edit); edit naa.conf, not this file\n"
                          "route=%s\ndeinterlace=%s\nbcs=%s\nviewport=%d,%d,%d,%d\n", ROUTE[C.route], DEINT[C.deint], BCS[C.bcs], vp[0], vp[1], vp[2], vp[3]);
    put_txt(ROUTE_CONF, r);
}
static Conf F;                                  /* naa.conf as stored (C = in effect; they differ only while a change waits for the next session) */
static int g_dirty;                             /* F != C: conf_load when no session runs */
static int g_sess_logging;                      /* logging value libcicaa's running session started with */
/* naa.conf -> the files libcicaa and the route module read (all in NAA_DIR), and naad's own state */
static void conf_load(void)
{
    char t[96]; const short *g; int i, n;
    if (stat(NAA_CONF, &g_cst)) g_cst.st_size = -1, g_cst.st_mtime = 0;
    g_quiet = 1; conf_read(&C); g_quiet = 0;        /* logging first, so the file's own warnings also reach naad.log */
    log_apply();
    conf_read(&C); F = C; g_dirty = 0;
    g = g_geo;
    /* the phone's UI is exactly as large as the screen, in the top left corner of the 1280x720 it draws */
    snprintf(t, sizeof t, "%d %d 180 topleft\n", 1280 - g_scr_w, 720 - g_scr_h); put_txt(AAP_VIDEO_TXT, t);
    /* the phone draws 1280x720, 30 pictures a second */
    unlink(AAP_SD_ONLY);
    put_txt(AAP_HD_ON, ""); put_txt(AAP_DIR "/maxfps.txt", "30\n");
    /* audio: native AA has no CIC audio route (no DSP audio path yet) -> Bluetooth always */
    unlink(AAP_AAUDIO_ON);
    if (C.audio) LOG("CONF audio = usb: USB audio is not available in native AA yet (no CIC audio route) -> Bluetooth audio");
    if (C.driver) put_txt(AAP_DRIVER_TXT, "right\n"); else unlink(AAP_DRIVER_TXT);
    /* position: naad forwards no CIC position yet, so the LOCATION sensor is never announced and the phone uses its own GPS */
    put_txt(AAP_GPS_TXT, "off\n");
    if (C.gps) LOG("CONF gps = car: the CIC position is not forwarded in native AA yet -> the phone's own GPS");
    if (C.vlead != AAP_VLEAD_MS) { snprintf(t, sizeof t, "%d\n", C.vlead); put_txt(AAP_VLEAD_TXT, t); } else unlink(AAP_VLEAD_TXT);
    route_write();                                  /* route module */
    n = 0; t[0] = 0;
    for (i = 0; i < 16; i++) if (C.keymap[i] && n < (int)sizeof t - 12) n += snprintf(t + n, sizeof t - n, "%s%d:%d", n ? "," : "", i, C.keymap[i]);
    LOG("CONF screen=%dx%d geo=%d,%d,%d,%d->%d,%d,%d,%d dsp_patch=%s logging=%s autoconnect=%s audio=bt%s driver=%s gps=phone keymap=%s video_lead_ms=%d "
        "route=%s deinterlace=%s bcs=%s viewport=%s", g_scr_w, g_scr_h, g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7], ONOFF[C.dsp_patch], ONOFF[C.logging],
        ONOFF[C.autoconnect], C.audio ? "(usb requested)" : "", DRIVER[C.driver], t, C.vlead, ROUTE[C.route], DEINT[C.deint], BCS[C.bcs],
        C.vp[2] ? "fixed" : "auto");
}

/* ---------------- settings page (appset.h, design 3a): declared here, rendered by the shim, stored in naa.conf ----------------
 * Only the user-facing keys; the rest stays file-only (route/deinterlace/bcs/route_viewport/keymap: technical).
 * Not on the page: audio, gps (one working value each: usb / car are not available in native AA yet) -- a control that cannot
 * change anything is not shown. */
static const char *const ONOFF_TEXT[] = { "Off", "On" }, *const DRIVER_TEXT[] = { "Left", "Right" };
enum { W_NOW, W_SESSION, W_LOGGING };  /* when a change takes effect while a phone session runs (none running: at once) */
static const struct { const char *key, *label; unsigned type, n; const char *const *val, *const *txt; size_t off; int when; } SET[] = {
    { "logging", "Logging", APPSET_BOOL, 2, ONOFF, ONOFF_TEXT, offsetof(Conf, logging), W_LOGGING },
    { "autoconnect", "Autoconnect", APPSET_BOOL, 2, ONOFF, ONOFF_TEXT, offsetof(Conf, autoconnect), W_NOW },
    { "driver", "Driver side", APPSET_CHOICE, 2, DRIVER, DRIVER_TEXT, offsetof(Conf, driver), W_SESSION },
    { "dsp_patch", "Video chip patch", APPSET_BOOL, 2, ONOFF, ONOFF_TEXT, offsetof(Conf, dsp_patch), W_NOW },
};
#define NSET ((unsigned)(sizeof SET / sizeof SET[0]))
#define FLD(c, i) (*(int *)((char *)(c) + SET[i].off))
typedef char nset_fits[NSET <= APPSET_MAX ? 1 : -1];

/* key = value in naa.conf, everything else byte for byte (comments, order, other keys): the LAST active line of the key gets the
 * new value (that is the line naad reads), or "key = value" is appended.  Atomic: NAA_CONF.tmp in the same directory, fsync,
 * rename.  Returns 0 or an errno. */
static int conf_set(const char *key, const char *val)
{
    static char b[16384], o[16384 + 64];
    int fd = open(NAA_CONF, O_RDONLY), n = 0, i = 0, vs = -1, ve = -1, on, w, e = 0;
    if (fd >= 0) { n = read(fd, b, sizeof b); close(fd); if (n < 0) return errno; }
    else if (errno != ENOENT) return errno;
    if (n >= (int)sizeof b) return EFBIG;
    while (i < n) {                             /* one line: [i, le) */
        int le = i, cs, eq = -1, ks, ke, a, z; char k[32];
        while (le < n && b[le] != '\n') le++;
        for (cs = i; cs < le && b[cs] != '#'; cs++) if (b[cs] == '=' && eq < 0) eq = cs;
        if (eq >= 0) {
            for (ks = i; ks < eq && (b[ks] == ' ' || b[ks] == '\t'); ks++) ;
            for (ke = eq; ke > ks && (b[ke - 1] == ' ' || b[ke - 1] == '\t'); ke--) ;
            if (ke - ks < (int)sizeof k) {
                memcpy(k, b + ks, ke - ks); k[ke - ks] = 0;
                if (lc_eq(k, key)) {
                    for (a = eq + 1; a < cs && (b[a] == ' ' || b[a] == '\t'); a++) ;
                    for (z = cs; z > a && (b[z - 1] == ' ' || b[z - 1] == '\t' || b[z - 1] == '\r'); z--) ;
                    vs = a; ve = z;
                }
            }
        }
        i = le + 1;
    }
    if (vs >= 0) on = snprintf(o, sizeof o, "%.*s%s%.*s", vs, b, val, n - ve, b + ve);
    else on = snprintf(o, sizeof o, "%.*s%s%s = %s\n", n, b, n && b[n - 1] != '\n' ? "\n" : "", key, val);
    if (on < 0 || on >= (int)sizeof o) return EFBIG;
    fd = open(NAA_CONF ".tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return errno;
    w = write(fd, o, on);
    if (w != on) e = w < 0 ? errno : EIO;
    if (!e && fsync(fd) && errno != ENOSYS && errno != EINVAL && errno != ENOTSUP) e = errno;   /* (RAM stand-in: no fsync) */
    close(fd);
    if (!e && rename(NAA_CONF ".tmp", NAA_CONF)) {
        e = errno;
        if (e == ENOSYS) {                      /* a file system without rename: only the emulator's RAM stand-in (/dev/shmem);
                                                   the car's /mnt/hbuser (qnx6) renames.  Rewritten in place, logged. */
            fd = open(NAA_CONF, O_WRONLY | O_TRUNC);
            e = fd < 0 ? errno : write(fd, o, on) == on ? 0 : EIO;
            if (fd >= 0) close(fd);
            if (!e) LOG("CONF %s: no rename on this file system (RAM stand-in) -> rewritten in place", NAA_CONF);
        }
    }
    unlink(NAA_CONF ".tmp");
    return e;
}
static unsigned live_of(unsigned i, int busy)
{
    if (SET[i].when == W_LOGGING && busy) return (unsigned)g_sess_logging;     /* libcicaa's log follows at its next session */
    return (unsigned)FLD(&C, i);
}
static unsigned now_mask(unsigned i, int busy)
{
    unsigned all = (1u << SET[i].n) - 1;
    if (!busy || SET[i].when == W_NOW) return all;
    return 1u << live_of(i, busy);
}
static void settings_publish(int busy)
{
    AppSettings *st = &S->set; unsigned i, ch = 0;
    for (i = 0; i < NSET; i++) {
        AppSet *e = &st->s[i]; unsigned cur = (unsigned)FLD(&F, i), live = live_of(i, busy), m = now_mask(i, busy);
        if (e->cur != cur || e->live != live || e->now_mask != m) { e->cur = cur; e->live = live; e->now_mask = m; ch = 1; }
    }
    if (ch) st->gen++;
}
/* at start (after conf_load): what the page shows, from the file -- also right after a boot */
static void settings_declare(void)
{
    AppSettings *st = &S->set; unsigned i, v;
    st->version = 0; st->n = 0; __asm__ __volatile__("" ::: "memory");
    for (i = 0; i < NSET; i++) {
        AppSet *e = &st->s[i];
        snprintf(e->key, sizeof e->key, "%s", SET[i].key); snprintf(e->label, sizeof e->label, "%s", SET[i].label);
        e->type = SET[i].type; e->nval = SET[i].n;
        for (v = 0; v < APPSET_NVAL; v++) snprintf(e->vtext[v], sizeof e->vtext[v], "%s", v < SET[i].n ? SET[i].txt[v] : "");
        e->ack_seq = e->want_seq;               /* a choice a previous naad never took: dropped (the page showed it as not running) */
    }
    snprintf(st->note, sizeof st->note, "* from the next connection");
    st->err = 0; settings_publish(0);
    st->n = NSET; __asm__ __volatile__("" ::: "memory"); st->version = APPSET_VERSION;
    LOG("SETTINGS declared %u on the page", NSET);
}
/* a choice on the page: store it, then apply what can apply now (no session: everything, via conf_load) */
static void settings_poll(int busy)
{
    AppSettings *st = &S->set; unsigned i; int any = 0;
    for (i = 0; i < NSET; i++) {
        AppSet *e = &st->s[i]; unsigned seq = e->want_seq, v = e->want;
        if (seq == e->ack_seq) continue;
        __asm__ __volatile__("" ::: "memory");
        if (v < SET[i].n) {
            int r = conf_set(SET[i].key, SET[i].val[v]);
            st->err = (unsigned)r;
            if (r) LOG("SET %s = %s: naa.conf not written (%s) -> unchanged", SET[i].key, SET[i].val[v], strerror(r));
            else { any = 1; live_stale = 1; LOG("SET %s = %s: naa.conf written (%s)", SET[i].key, SET[i].val[v], (now_mask(i, busy) >> v & 1) ? "now" : "next phone session"); }
        }
        e->ack_seq = seq;
    }
    if (any) {
        g_quiet = 1; conf_read(&F); g_quiet = 0;
        if (!busy) conf_load();
        else {                                  /* a session runs: what it does not depend on applies now, the rest at the next one */
            C.autoconnect = F.autoconnect; C.dsp_patch = F.dsp_patch;
            if (C.logging != F.logging) { C.logging = F.logging; log_apply(); }
            g_dirty = 1;
        }
    }
    if (!busy && g_dirty) conf_load();          /* the session ended: the rest of the change now */
    settings_publish(busy);
}

/* ---------------- libcicaa ---------------- */
typedef int (*fn_int)(void); typedef const char *(*fn_str)(void); typedef int (*fn_in)(int, int, int); typedef void (*fn_void)(void);
static struct { fn_int start, busy, proj; fn_str status, result; fn_in input; fn_void project; } AA;
static int aa_load(void)
{
    void *h = dlopen(AAP_LIB, RTLD_NOW);
    if (!h) { LOG("libcicaa missing: %s", dlerror()); return -1; }
    AA.start = (fn_int)dlsym(h, "cicaa_start"); AA.busy = (fn_int)dlsym(h, "cicaa_busy");
    AA.status = (fn_str)dlsym(h, "cicaa_status"); AA.result = (fn_str)dlsym(h, "cicaa_result");
    AA.input = (fn_in)dlsym(h, "cicaa_input"); AA.proj = (fn_int)dlsym(h, "cicaa_projection"); AA.project = (fn_void)dlsym(h, "cicaa_project");
    /* speech is never played, the microphone never opened: both need an audio connection of the CIC that naad cannot ask for */
    { void (*f)(int); if ((f = (void (*)(int))dlsym(h, "cicaa_voice_connection"))) f(0); if ((f = (void (*)(int))dlsym(h, "cicaa_mic_connection"))) f(0); }
    if (!AA.start || !AA.busy || !AA.input || !AA.status) { LOG("libcicaa: symbols missing"); return -1; }
    return 0;
}

/* ---------------- route module ---------------- */
static int routed;                              /* 1 while naaroute's `set` is in force (restored on focus loss / exit) */
/* start a program with this daemon's stdin/stdout/stderr only.  Never with all its descriptors: libcicaa's thread opens and closes its own
   (io-usb, the log) meanwhile, and such a spawn was seen to fail */
static pid_t start(const char *path, char **av)
{
    struct inheritance inh; int fds[3] = { 0, 1, 2 };
    memset(&inh, 0, sizeof inh);
    return spawn(path, 3, fds, &inh, av, environ);
}
static int run_wait(const char *path, const char *a1, const char *a2)     /* one of the app's own programs; its exit code, -1 = not started */
{
    char *av[4]; int st = 0; pid_t p; long t = ms(); const char *n = strrchr(path, '/') + 1;
    av[0] = (char *)n; av[1] = (char *)a1; av[2] = (char *)a2; av[3] = 0;
    p = start(path, av);
    if (p <= 0) { LOG("%s %s: cannot start %s (%s)", n, a1, path, strerror(errno)); return -1; }
    while (waitpid(p, &st, 0) < 0 && errno == EINTR) ;
    st = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
    LOG("%s %s -> %d (%ld ms)", !strcmp(n, "naaroute") ? "route" : n, a1, st, ms() - t);
    return st;
}
/* whose is the video capture (caprec.h CAP_*)?  Any thread; two small reads once dev-videoctrl is found and checked */
static int cap_state(void)
{
    static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER; static int fd = -1, pid; static const Sig *sg; static long next;
    int st = CAP_ERR; char why[96];
    pthread_mutex_lock(&mx);
    if (fd < 0 && ms() >= next && (fd = find_checked(&sg, &pid, why, sizeof why)) < 0) { next = ms() + 1000; LOG("video: capture state unknown: %s", why); }
    if (fd >= 0 && (st = cap_owner(fd, sg)) == CAP_ERR) { close(fd); fd = -1; }
    pthread_mutex_unlock(&mx);
    return st;
}
/* The HMI opened its camera / PDC page over AA: the focus is gone and does not come back by itself.  Only when the camera itself is seen on
 * for CAM_SURE_MS without a break, starting within CAM_CAUSE_MS of the loss, was it the cause.  (naaroute's restore after every loss passes
 * through states that look like the camera, so nothing counts before it is done.)  Once the capture has been free for CAP_FREE_MS naad asks
 * to come on screen again (open_req, can_open_itself in app.conf), three times at most. */
#define CAM_CAUSE_MS 4000
#define CAM_SURE_MS 1000
#define CAM_ASK_MS 7000                         /* the supervisor needs up to 6 s to answer one request */
static int camera_on(void)                      /* 1 the camera, 0 not, -1 unknown.  Only this thread's own look at the capture */
{
    static int fd = -1, pid; static const Sig *sg; static long next; char why[96]; int32_t v[V_N];
    if (fd < 0 && ms() >= next && (fd = find_checked(&sg, &pid, why, sizeof why)) < 0) next = ms() + 1000;
    if (fd < 0) return -1;
    if (read_state(fd, sg, v)) { close(fd); fd = -1; return -1; }
    return v[V_DIRTY] ? -1 : cap_camera(v);
}
static void camera_return(int foc, int was, long now)
{
    static long lost, look, on_at, free_at; static int cause, asked; int cam;
    if (foc) { lost = 0; return; }
    if (was) { lost = now; cause = asked = 0; on_at = free_at = 0; }
    if (!lost || now - look < 100) return;
    look = now;
    cam = routed ? -1 : camera_on();
    if (cam == 1) {
        free_at = 0; asked = 0;
        if (!on_at) on_at = now;
        if (!cause && on_at - lost <= CAM_CAUSE_MS && now - on_at >= CAM_SURE_MS) { cause = 1; LOG("camera: it took the screen from AA"); }
        return;
    }
    on_at = 0;
    if (!cause) { if (now - lost > CAM_CAUSE_MS) lost = 0; }
    else if (cam) free_at = 0;
    else if (!free_at) free_at = now;
    else if (now - free_at >= CAP_FREE_MS + asked * (long)CAM_ASK_MS) {
        if (asked == 3) { lost = 0; return; }
        asked++; S->open_req++; LOG("camera: off again -> AA asks to come back (%d)", asked);
    }
}
static void route_release(void) { if (routed) { run_wait(NAA_ROUTE, "restore", 0); routed = 0; } }

/* ---------------- video: the car's DSP, fed by upstream's cicaalive ---------------- */
static pid_t live;                              /* cicaalive, 0 = not running */
static int live_status;                         /* how it ended (waitpid) */
#define LIVE_KEEP_MS 120000                     /* it goes on decoding this long while AA is not on screen: back at once, no new start.  Then
                                                   it lets go of the video DSP, which the CIC's own DVD player uses too */
/* the DSP can decode AA's 800 pixel wide video: V_ON, else why not.  At most one DSP restart per CIC boot (the link stays) */
#define HD_PATCH AAP_DIR "/cpldspload"         /* puts the decoder into the image */
#define HD_DSPLOAD AAP_DIR "/dspload_hd"      /* sizes up to 1280x720; the link, the DSP restart */
#define HD_IMG "/dev/shmem/dvd_dm642_hd5551.bin"
#define DSP_STOCK_SIZE 2363004                /* another size behind the car's path: an image with a decoder is linked */
static int dsp_stuck = 1;                       /* restart the chip before the next use */
static int dsp_ready_hd(void)                   /* the same for HD: the image also holds the c64avc decoder (h264blob.bin) */
{
    if (run_wait(HD_DSPLOAD, "linked", HD_IMG) == 0) {
        /* The chip runs our image, but may be stuck: it then answers no Start and only a restart of the chip helps (car, 2026-12-23;
           upstream's plugin does the same after cicaalive's exit 3, and its pull request 167).  Also at this naad's first use: the one
           before it may have left it so. */
        if (dsp_stuck) { if (run_wait(HD_DSPLOAD, "reboot", HD_IMG)) return V_FAIL; dsp_stuck = 0; LOG("video: chip restarted"); }
        return V_ON;
    }
    dsp_stuck = 0;                                  /* "on" below restarts it */
    if (!C.dsp_patch) { LOG("video: HD needs dsp_patch = on -> no picture"); return V_NOPATCH; }
    if (access(AAP_DIR "/h264blob.bin", R_OK)) { LOG("video: HD decoder missing (h264blob.bin)"); return V_FAIL; }
    if (run_wait(AAP_DSPLOAD, "linked", NAA_DSP_IMG) == 0) run_wait(AAP_DSPLOAD, "off", 0);      /* patched from the car's own image, not from the other copy */
    else { struct stat st; if (!stat(AAP_DSP_ORIG, &st) && st.st_size != DSP_STOCK_SIZE) run_wait(HD_DSPLOAD, "off", 0); }
    if (run_wait(HD_PATCH, "patch", HD_IMG) || run_wait(HD_DSPLOAD, "words", HD_IMG) || run_wait(HD_DSPLOAD, "hdwords", HD_IMG)) { unlink(HD_IMG); return V_FAIL; }
    return run_wait(HD_DSPLOAD, "on", HD_IMG) == 0 ? V_ON : V_FAIL;
}
static int dsp_ready(void)
{
    if (!access(HD_IMG, F_OK) && run_wait(HD_DSPLOAD, "linked", HD_IMG) == 0) run_wait(HD_DSPLOAD, "off", 0);
    if (run_wait(AAP_DSPLOAD, "linked", NAA_DSP_IMG) == 0) return V_ON;
    if (!C.dsp_patch) { LOG("video: the DSP image is the stock one and dsp_patch = off -> no picture"); return V_NOPATCH; }
    if (run_wait(AAP_DSPLOAD, "patch", NAA_DSP_IMG) != 0) return V_FAIL;
    return run_wait(AAP_DSPLOAD, "on", NAA_DSP_IMG) == 0 ? V_ON : V_FAIL;
}
static int live_start(const char *prog)
{
    char *av[4]; pid_t p;
    unlink(AAP_STOP);
    av[0] = (char *)prog; av[1] = "live"; av[2] = C.logging ? AAP_LOGDIR "/cicaalive.log" : ""; av[3] = 0;
    p = start(prog, av);
    if (p <= 0) { LOG("video: cannot start %s (%s)", prog, strerror(errno)); return -1; }
    live = p; LOG("video: cicaalive pid=%d", (int)p);
    return 0;
}
static int live_gone(void)
{
    int st = 0;
    if (!live || waitpid(live, &st, WNOHANG) != live) return 0;
    LOG("video: cicaalive ended (status 0x%x)", st); live = 0; live_status = st;
    return 1;
}
static void live_stop(void)                     /* it closes the DSP (Stop command) and exits; killed only if it hangs */
{
    int i;
    if (!live) return;
    put_txt(AAP_STOP, "");
    for (i = 0; live && i < 250; i++) { if (live_gone()) break; nap_ms(20); }
    if (live) { LOG("video: cicaalive does not stop -> killed"); kill(live, SIGKILL); waitpid(live, 0, 0); live = 0; dsp_stuck = 1; }
    unlink(AAP_STOP);
}
static ring_hdr *ring_map(void)                 /* libcicaa's ring, only looked at (frame count, stream size) */
{
    int fd = shm_open(RING_NAME, O_RDONLY, 0); struct stat st; void *m;
    if (fd < 0) return 0;
    m = fstat(fd, &st) || st.st_size < (off_t)sizeof(ring_hdr) ? MAP_FAILED : mmap(0, sizeof(ring_hdr), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    return m == MAP_FAILED ? 0 : m;
}
/* Screen = HD (hdview.h): one step of the video thread.  The video capture is not used at all.  Returns the ms to wait */
static volatile int hd;                         /* 1 while the HD chain is in charge */
static int hd_step(long now, int foc)
{
    static long retry, hidden; static int was; int n;
    if (!hd) { live_stop(); route_release(); hd = 1; g_video = V_OFF; retry = hidden = 0; was = 0; LOG("video: HD"); }
    if (was && !foc) { hidden = now; LOG("video: HD hidden (%u shown, %u late)", hd_shown, hd_late); }
    if (foc && !was) retry = 0;
    was = foc;
    if (live && live_gone()) {
        static unsigned shown; static int failed;
        if (hd_shown - shown > 30) failed = 0;      /* it worked in between */
        shown = hd_shown; g_video = V_OFF; retry = now;
        if (live_status) { dsp_stuck = 1; if (++failed >= 3) { failed = 0; g_video = V_FAIL; retry = now + 30000; } }
    }
    if (live && !foc && (live_stale || now - hidden > LIVE_KEEP_MS)) { LOG("video: stopped in the background"); live_stop(); }
    if (foc && !live && now >= retry && g_video != V_NOPATCH) {
        int v = dsp_ready_hd();
        live_stale = 0;
        if (v == V_ON && (hd_surfaces() || live_start(AAP_DIR "/cicaalive_hd"))) v = V_FAIL;
        if (v != V_ON) retry = ms() + 30000;
        g_video = v;
    }
    n = hd_pump(foc && live);
    if (foc && live) S->screen_owned = hd_shown > 0;
    return n > 0 ? 0 : foc && live ? 2 : 20;
}
static void hd_leave(void) { hd_pump(0); live_stop(); hd = 0; g_video = V_OFF; }
/* follows the focus: DSP image, route, cicaalive.  Its own thread: the steps take seconds, naad's heartbeat must not wait */
static void *video_thread(void *arg)
{
    ring_hdr *r = 0; unsigned seq = ~0u; uint32_t n = 0; long retry = 0, last_stat = ms(), look = 0, busy_at = 0, hidden = 0;
    (void)arg;
    while (!g_stop) {
        long now = ms(); int foc = S->focus, wait = 20;
        wait = hd_step(now, foc); seq = S->focus_seq; goto frames;      /* (what follows is the old decoder's way: goes with its files) */
        if (hd) { hd_leave(); retry = 0; }
        if (S->focus_seq != seq) {              /* (a lost and regained focus between two looks counts as both) */
            seq = S->focus_seq; retry = 0;
            if (g_video == V_ON) LOG("video: focus -> off");
            route_release(); hidden = now;
            if (foc || g_video == V_ON || g_video == V_TAKEN) g_video = V_OFF;    /* a failure stays on the page's status line until the next Open */
        }
        if ((g_video == V_ON || g_video == V_TAKEN) && now - look >= CAP_LOOK_MS) {
            int st = cap_state(); look = now;
            if (st != CAP_FREE) busy_at = now;
            if (g_video == V_ON && st == CAP_HMI) {
                g_video = V_TAKEN;
                LOG("video: the HMI took the video capture (camera) -> picture off");
                route_release(); busy_at = ms();
            } else if (g_video == V_TAKEN && now - busy_at >= CAP_FREE_MS) { LOG("video: the capture is free again"); g_video = V_OFF; retry = 0; }
        }
        if (live && g_video != V_ON) {
            if (live_gone()) ;
            else if (!foc && (live_stale || now - hidden > LIVE_KEEP_MS)) { LOG("video: stopped in the background"); live_stop(); }
        }
        if (foc && g_video == V_OFF && now >= retry) {
            if (live && live_stale) live_stop();
            live_stale = 0;
            int v = cap_state() == CAP_HMI ? V_TAKEN : dsp_ready(), rc = 0;
            if (v == V_ON) {
                if (!routed && (rc = run_wait(NAA_ROUTE, "set", 0)) == 0) routed = 1;
                if (rc == 5) v = V_TAKEN;
                else if (!routed) { LOG("video: route refused -> no picture (AA keeps running)"); v = V_FAIL; }
                else if (live) LOG("video: goes on (cicaalive pid=%d)", (int)live);
                else if (live_start(AAP_LIVE)) { route_release(); v = V_FAIL; }
            }
            if (v == V_TAKEN) { LOG("video: the HMI uses the video capture (camera) -> no picture until it is free"); busy_at = ms(); }
            g_video = v;
        }
        if (g_video == V_ON && live_gone()) { route_release(); g_video = V_OFF; retry = now + 3000; }
    frames:
        if (!r && (r = ring_map())) n = r->frames_in;
        if (r && r->frames_in != n) {
            if (!g_frames) LOG("video: first frame from the phone (%ux%u)", (unsigned)r->width, (unsigned)r->height);
            g_frames += r->frames_in - n; n = r->frames_in;
        }
        if (g_video == V_ON && now - last_stat > 10000) {
            last_stat = now; if (hd) LOG("STAT HD shown=%u late=%u", hd_shown, hd_late); LOG("STAT frames=%u ring_in=%u ring_drop=%u", g_frames, r ? (unsigned)r->frames_in : 0, r ? (unsigned)r->frames_drop : 0);
        }
        if (wait) nap_ms(wait);
    }
    if (hd) hd_leave();
    live_stop(); route_release(); g_video = V_OFF;
    return 0;
}

/* ---------------- input ---------------- */
static void input_drain(void)
{
    while (S->ridx != S->widx) {
        CicEv e = S->ev[S->ridx % CICAPPS_NEV]; S->ridx++;
        if (e.code == 13 || e.code == 14) {
            int v = e.code == 13 ? (int)e.steps : -(int)e.steps;
            AA.input(CICAA_IN_REL, 65536, v); LOG("KEY rotary %+d", v);
        } else if (e.code < 16 && C.keymap[e.code]) {
            AA.input(CICAA_IN_KEY, C.keymap[e.code], e.down ? 1 : 0); LOG("KEY %u -> android %u %s", e.code, C.keymap[e.code], e.down ? "down" : "up");
        }
    }
}

/* ---------------- the video displayable: place and visible set (main thread only: a layermanager connection belongs to its thread) ----
 * Every call that changes something is made right after a look at the capture, and not at all unless the capture is ours or unused
 * (cap_free): the rear-view camera shows the same displayable. */
static int lm_up, lm_moved;                     /* connected; the displayable is not at its registered place */
static int lm_ok(void) { if (!lm_up) lm_up = lmgrComponentConnect() == 0; return lm_up; }
static int cap_free(void) { return cap_state() == CAP_FREE; }
static int lm_place(int x, int y, int w, int h)         /* as Root's setScreenViewPort: size first, then position.  0 = both calls made */
{
    int a, b;
    if (!lm_ok()) { LOG("video: no layermanager"); return 0; }
    if (!cap_free()) return -1;
    a = lmgrResizeDisplayable(VIDEO_CID, w, h); lm_moved = 1;
    if (!cap_free()) return -1;
    b = lmgrSetDestinationViewport(VIDEO_CID, x, y, w, h, 0);
    lm_moved = x || y || w != 1280 || h != 480;
    LOG("video: place %d,%d %dx%d -> %d %d", x, y, w, h, a, b);
    return 0;
}
static int lm_video(void)                       /* the picture under the HMI, or alone */
{
    static int last = -1; int c = VIDEO_CID, rc;        /* topmost first: the layermanager walks its layers downwards */
    if (!lm_ok()) return 0;
    if (!cap_free()) return -1;
    rc = lmgrShowDisplayables(&c, 1, 0);
    if (rc != last) { last = rc; LOG("video: show -> %d", rc); }
    return 0;
}
/* the picture is off: the HMI's displayable alone, the video displayable back in place.  Whatever the capture's state does not allow
   now is left out (the HMI has shown its own set) or done at a later call (an update under way; the place, once the camera is off) */
static void lm_give_back(void)
{
    int c = HMI_CID, st;
    if (S->screen_owned) {
        st = cap_state();
        if (st == CAP_BUSY || st == CAP_ERR) return;
        if (st == CAP_HMI) LOG("video: the HMI uses the video capture (camera) -> nothing shown or moved");
        else if (lm_ok()) lmgrShowDisplayables(&c, 1, 0);
        S->screen_owned = 0;
    }
    if (lm_moved) lm_place(0, 0, 1280, 480);
}

/* the status line of the app's page (the shim shows "Status: <text>") */
static void status_set(const char *t)
{
    if (!strncmp(S->status, t, sizeof S->status)) return;
    snprintf((char *)S->status, sizeof S->status, "%s", t); S->status_seq++;
}
static void status_update(void)
{
    if (g_sess != SESS_NOLIB && g_video == V_NOPATCH && !C.dsp_patch) { status_set("no picture: video patch is off"); return; }
    if (g_sess != SESS_NOLIB && g_video == V_FAIL) { status_set("no picture: video chip error"); return; }
    status_set(g_sess == SESS_VIDEO ? "connected" : g_sess == SESS_RUNNING || g_sess == SESS_STARTING ? "connecting"
               : g_sess == SESS_NOLIB ? "AA library missing" : "waiting for phone");
}
/* this app's slot of the shared memory, from the supervisor's environment; 0 = found */
static int slot_map(void)
{
    const char *e = getenv("CICAPP_SLOT"); int f, slot = e ? atoi(e) : -1;
    if (slot < 0 || slot >= CICAPPS_MAX || (f = shm_open(CICAPPS_SHM, O_RDWR, 0)) < 0) { printf("NAAD-FAIL no slot (run by the supervisor)\n"); return -1; }
    P = mmap(0, sizeof(CicAppsShm), PROT_READ | PROT_WRITE, MAP_SHARED, f, 0); close(f);
    if (P == MAP_FAILED || !CICAPPS_VALID(P)) { printf("NAAD-FAIL shm layout\n"); return -1; }
    S = &P->app[slot];
    return 0;
}
/* `naad --restore`: what a dead daemon leaves behind besides the route (naaroute restore, run before this): the visible set and the
   video displayable's place.  With the camera up both are the HMI's: nothing is called, and screen_owned = 0 keeps the supervisor
   from showing the HMI's displayable over it.  cicaalive notices that its parent is gone, closes the DSP and detaches itself */
static int restore(void)
{
    int i;
    if (slot_map()) return 1;
    lm_moved = 1;
    for (i = 0; lm_ok() && i < 25 && (S->screen_owned || lm_moved); i++) { if (i) nap_ms(20); lm_give_back(); }
    S->screen_owned = 0;
    printf("NAAD restore: video displayable %s\n", !lm_moved ? "back in place" : !lm_up ? "untouched (no layermanager)" : "untouched (the HMI uses the capture, or its state is unknown)");
    return 0;
}

/* `naad --settings` / `naad --set KEY=VALUE` (the supervisor, while naad does not run: app.conf settings=naad): publish the page's
   settings from naa.conf into the slot, or store one choice (VALUE = a value name or its index on the page) atomically and publish.
   Nothing else: no session, no route module, no video, no derived files; the stored value takes effect at the next Open. */
static int settings_mode(int set, const char *kv)
{
    int r = 0; unsigned i, v;
    if (slot_map()) return 2;
    if (set) {
        char k[32]; const char *val = kv ? strchr(kv, '=') : 0; int n = val ? (int)(val - kv) : 0;
        if (!val || n <= 0 || n >= (int)sizeof k) { LOG("SETTINGS --set %s: expected KEY=VALUE", kv ? kv : ""); return 2; }
        memcpy(k, kv, n); k[n] = 0; val++;
        for (i = 0; i < NSET && !lc_eq(k, SET[i].key); i++) ;
        if (i == NSET) { LOG("SETTINGS --set: unknown key '%s'", k); return 2; }
        for (v = 0; v < SET[i].n && !lc_eq(val, SET[i].val[v]); v++) ;
        if (v == SET[i].n && *val >= '0' && *val <= '9') v = (unsigned)atoi(val);
        if (v >= SET[i].n) { LOG("SETTINGS --set %s: '%s' is not a value of it", k, val); return 2; }
        r = conf_set(SET[i].key, SET[i].val[v]);
        if (S->set.version == APPSET_VERSION) S->set.err = (unsigned)r;
        if (r) LOG("SET %s = %s: naa.conf not written (%s) -> unchanged", SET[i].key, SET[i].val[v], strerror(r));
        else LOG("SET %s = %s: naa.conf written (naad not running: from the next Open)", SET[i].key, SET[i].val[v]);
    }
    g_quiet = 1; conf_read(&F); g_quiet = 0; C = F;
    if (S->set.version == APPSET_VERSION && S->set.n == NSET) settings_publish(0);
    else settings_declare();
    return r ? 1 : 0;
}

int main(int argc, char **argv)
{
    int f, loaded, fresh = 1, slot; long t_restart = 0, t_re = 0, t_shown = 0, backoff = 3000; unsigned last_sess = ~0u, was = 0; pthread_t vt; pthread_attr_t at; short at_geo[4];
    const char *e = getenv("CICAPP_SLOT");
    t0 = ms();
    setvbuf(stdout, 0, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "--restore")) return restore();
    if (argc > 1 && !strcmp(argv[1], "--settings")) return settings_mode(0, 0);
    if (argc > 1 && !strcmp(argv[1], "--set")) return settings_mode(1, argc > 2 ? argv[2] : 0);
    for (f = 3; f < 256; f++) close(f);
    setprio(0, NAA_PRIO);                       /* threads created below inherit it */
    signal(SIGTERM, on_sig); signal(SIGINT, on_sig); signal(SIGHUP, SIG_IGN); signal(SIGPIPE, SIG_IGN);
    slot = e ? atoi(e) : -1;
    if (slot < 0 || slot >= CICAPPS_MAX) { printf("NAAD-FAIL no CICAPP_SLOT: naad is started by the platform supervisor (Open on its page)\n"); return 2; }
    f = shm_open(CICAPPS_SHM, O_RDWR, 0);
    if (f < 0) { printf("NAAD-FAIL shm %s\n", CICAPPS_SHM); return 2; }
    P = mmap(0, sizeof(CicAppsShm), PROT_READ | PROT_WRITE, MAP_SHARED, f, 0); close(f);
    if (P == MAP_FAILED || !CICAPPS_VALID(P)) { printf("NAAD-FAIL shm layout (not platform version %d)\n", CICAPPS_VERSION); return 2; }
    S = &P->app[slot];
    S->ridx = S->widx; S->app_want = WANT_BACK; g_sess = SESS_IDLE; g_frames = 0; S->screen_owned = 0;
    hd_screen(&g_scr_w, &g_scr_h);
    conf_load();
    settings_declare();
    LOG("UP pid=%d prio=%d slot=%d", getpid(), getprio(0), slot);
    loaded = aa_load() == 0;
    if (!loaded) g_sess = SESS_NOLIB;
    status_update();
    pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64 * 1024);
    if (pthread_create(&vt, &at, video_thread, 0) != 0) { LOG("video thread failed"); return 1; }
    while (!g_stop) {
        long now = ms(); unsigned foc = S->focus, busy = 0;
        S->app_beat++;
        if (loaded) busy = AA.busy();
        settings_poll(busy);                                    /* choices from the page (shim) -> naa.conf + what applies now */
        if (loaded) {
            if (!busy && (foc || C.autoconnect) && now >= t_restart) {   /* (re)start a session while the user is on the AA page
                                                                            (autoconnect=on: also in the background, from boot on when the user set "Starts at boot") */
                if (!fresh && (conf_changed() || g_dirty)) conf_load();  /* naa.conf edited: takes effect at this session */
                fresh = 0; g_sess_logging = C.logging;
                g_frames = 0;                                   /* counted per session: "connected" = pictures of this one */
                AA.start(); g_sess = SESS_STARTING; t_restart = now + backoff; LOG("session start");
                busy = AA.busy();                               /* (re-read: the state below must not see the pre-start value) */
            }
            if (busy && g_sess == SESS_STARTING && g_frames) g_sess = SESS_VIDEO;
            if (!busy && (g_sess == SESS_STARTING || g_sess == SESS_VIDEO)) {
                g_sess = SESS_ENDED; LOG("session ended: %s", AA.result ? AA.result() : "");
                backoff = g_frames ? 3000 : (backoff < 30000 ? backoff * 2 : 30000);    /* a phone that never answers is not hammered */
            }
            if (g_sess != last_sess) { last_sess = g_sess; LOG("session state %u (%s)", g_sess, AA.status()); }
            if (foc && g_video != V_TAKEN) input_drain();        /* without the focus the keys are the HMI's, never ours; */
            else S->ridx = S->widx;                              /* while the camera is on nobody sees what they do on the phone */
            if (AA.proj) {                                       /* the phone's Exit button, once per press, in a running session only */
                static int shown = 1; int p = AA.proj();
                if (g_sess != SESS_VIDEO) S->app_want &= ~(unsigned)WANT_LEAVE;
                else if (!p && shown) { S->app_want |= WANT_LEAVE; LOG("phone went native -> leave"); }
                shown = p;
            }
        }
        if (foc && !was) {
            LOG("focus gained");
            if (loaded && AA.proj && AA.project && !AA.proj()) AA.project();
            S->app_want &= ~(unsigned)WANT_LEAVE;
        } else if (!foc && was) { LOG("focus lost"); S->app_want &= ~(unsigned)WANT_LEAVE; }
        camera_return(foc, was, now);
        /* screen mode changed while shown (a re-read), or the video thread switched the picture: place / show / give back */
        if (hd) ;                                       /* the video thread shows and closes the window */
        else if (foc && g_video == V_ON) {
            if (!S->screen_owned || memcmp(at_geo, &g_geo[4], sizeof at_geo)) {
                if (!lm_place(g_geo[4], g_geo[5], g_geo[6], g_geo[7]) && !lm_video()) {
                    memcpy(at_geo, &g_geo[4], sizeof at_geo); S->screen_owned = 1; t_re = t_shown = now;
                }
            } else if (now - t_shown < REASSERT_MS && now - t_re >= 500) { lm_video(); t_re = now; }
        } else if (g_video == V_TAKEN && foc) S->screen_owned = 0;          /* the screen is the HMI's already */
        else if (S->screen_owned || (lm_moved && now - t_re >= 200)) { t_re = now; lm_give_back(); }
        status_update();
        was = foc;
        nap_ms(foc ? 5 : 20);
    }
    for (f = 0; f < 25 && (S->screen_owned || lm_moved); f++) { if (f) nap_ms(20); lm_give_back(); }
    S->screen_owned = 0;
    pthread_join(vt, 0);
    LOG("EXIT clean");
    return 0;
}

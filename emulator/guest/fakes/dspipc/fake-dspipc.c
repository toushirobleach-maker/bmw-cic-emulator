/* fake-dspipc.c -- EMULATOR stand-in for the car's DM642 video DSP and its driver (/bin/dev-dspipc -d dm642 -> /dev/dspipc/dm642.0).
 *
 * Purpose: the program that feeds the DSP on the car runs UNCHANGED in the emulator, through the car's own /lib/libdspipc.so.
 *
 * Driver interface, proven from the car's libdspipc.so (2008/09/17 build; addresses = file offsets), names as opened there:
 *   ctrl                     0x40100501 get version, 16 B, word 0 must be 2 (0x21e8)
 *                            0xc0500503 alloc, 80 B: in {size, prot 0x300|0xb00}; out name at +8 (shm_open), id at +72 (0x2fa2)
 *                            0x80080504 free, 8 B {id} (0x3132)          0x8004050c reboot the DSP, 4 B (dspipc_reboot)
 *   command_%08Xo  host->DSP 0x81280505, 0x128 B {1, .., size at +16, .., block at +40} (0x248e)
 *   stream_%08Xo   host->DSP 0x82100507, 0x210 B {n, seq, flags, .., n x 32 B {id at +16, off at +32, size at +36}} (0x28e2)
 *   *_%08Xi        DSP->host 0xc2200506, 0x220 B: {count, .., type at +8, ..} then for type 1 a 0x118 B message (size at +16, block at
 *                  +40), for type 4 the returned buffer (the 0x210 B of its senddata at +16).  EAGAIN / EBUSY = ask again (0x330e)
 *                            0x8008050a drain, 8 B; the library also uses it to wake its reader before a close (0x3ab2)
 * What the DSP does with it (packet layout, commands, events): docs/research/DSP-WRITER-PLAN.md sections 3-4.
 *
 * Decoder: the H.264 elementary stream goes to the host (video cic-hostpipe, emulator/aahost/vidsink.py), whose pictures QEMU shows
 * as the SM501 host overlay; bit 0 of QO_CTRL = "the DSP drives its video port".
 * The picture size limit is the loaded DSP image's: the image file is read at start and at every reboot, through the path manager, so a
 * path link to a patched copy counts exactly as it does for the car's driver.  Stock image: 720 pixels wide.
 *
 * Test aid: creating TEST_ERROR makes the DSP report one decode error, as its patched image does (cicaalive must then ask for a new
 * key frame); the file is removed.
 *
 * NOT modelled: DSP load and timing, audio output (audio is accepted and dropped).  ASSUMED, no evidence: AUDIO_FULL, the amount of
 * audio that starts the clock; which command channel an event arrives on (0x15).
 * EMULATOR ONLY.  usage: dev-dspipc [-v]   (installed under the car's name) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <pthread.h>
#include <devctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#define IMAGE_FILE "/mnt/EFS_RO/DSP/DM642/dvd_dm642.bin"
#define TEST_ERROR "/dev/shmem/dsp-decode-error"
#define AUDIO_FULL 0x8000
#define MAX_MBS    1620
#define RX         0x220
#define ES_MAX     (1 << 20)

static int verbose;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static void say(const char *f, ...) { va_list a; printf("DSP "); va_start(a, f); vprintf(f, a); va_end(a); printf("\n"); fflush(stdout); }
static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000u + t.tv_nsec / 1000u; }

/* ---------------- endpoints ---------------- */
enum { K_DIR, K_CTRL, K_CMD, K_STREAM };
#define QN 64
typedef struct ep {
    iofunc_attr_t attr;                         /* first: ocb->attr is the endpoint */
    int kind, chan, in, opens;
    int wait_id;                                /* rcvid of a blocked 0xc2200506, 0 = none */
    unsigned qr, qw; unsigned char (*q)[RX];
    struct ep *next;
} ep;
static ep *eps;
static resmgr_connect_funcs_t cf; static resmgr_io_funcs_t iof;

static ep *ep_get(int kind, int chan, int in)
{
    ep *e;
    for (e = eps; e; e = e->next) if (e->kind == kind && e->chan == chan && e->in == in) return e;
    if (!(e = calloc(1, sizeof *e))) return 0;
    iofunc_attr_init(&e->attr, (kind == K_DIR ? S_IFDIR | 0755 : S_IFCHR | 0666), 0, 0);
    e->kind = kind; e->chan = chan; e->in = in;
    if (in && !(e->q = calloc(QN, RX))) { free(e); return 0; }
    e->next = eps; eps = e;
    return e;
}
static void rx_reply(int rcvid, const unsigned char *d)
{
    static struct { io_devctl_t h; unsigned char d[RX]; } r;
    memset(&r.h, 0, sizeof r.h);
    r.h.o.nbytes = RX; memcpy(_DEVCTL_DATA(r.h.o), d, RX);
    MsgReply(rcvid, EOK, &r, sizeof r.h.o + RX);
}
static void push(ep *e, const unsigned char *d)                 /* mu held */
{
    if (!e || !e->opens) return;
    if (e->wait_id) { int id = e->wait_id; e->wait_id = 0; rx_reply(id, d); return; }
    if (e->qw - e->qr >= QN) { say("message lost: nobody reads channel 0x%x", e->chan); return; }
    memcpy(e->q[e->qw++ % QN], d, RX);
}
static void message(unsigned id, uint32_t type, const void *body, unsigned n)   /* DSP -> host, mu held */
{
    unsigned char d[RX]; uint32_t v;
    if (n > 0xe0) n = 0xe0;
    memset(d, 0, sizeof d);
    v = 1; memcpy(d, &v, 4); memcpy(d + 8, &v, 4);
    v = (0x10 + n + 3) & ~3u; memcpy(d + 16, &v, 4);
    d[42] = d[43] = 0xff; d[44] = 0xad; d[46] = (unsigned char)id; d[48] = 2; d[50] = (unsigned char)(n + 4);
    memcpy(d + 40 + 0x0c, &type, 4); memcpy(d + 40 + 0x10, body, n);
    push(ep_get(K_CMD, 0x15, 1), d);
}
static void event(uint32_t type, uint32_t code) { message(0xe7, type, &code, 4); }
static void text(const char *s) { message(0x81, 0, s, strlen(s) + 1); }

/* ---------------- shared memory ---------------- */
#define NMEM 16
static struct { int used; unsigned size; unsigned char *p; char name[32]; } mem[NMEM];
static int mem_new(unsigned size, char *name)
{
    int i, fd;
    for (i = 0; i < NMEM && mem[i].used; i++) ;
    if (i == NMEM || !size || size > (4u << 20)) return 0;
    snprintf(mem[i].name, sizeof mem[i].name, "/dspipc_dm642_%d", i + 1);
    shm_unlink(mem[i].name);
    if ((fd = shm_open(mem[i].name, O_RDWR | O_CREAT, 0666)) < 0) return 0;
    if (ftruncate(fd, size) || (mem[i].p = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED) { close(fd); shm_unlink(mem[i].name); return 0; }
    close(fd); mem[i].used = 1; mem[i].size = size; strcpy(name, mem[i].name);
    return i + 1;
}
static void mem_del(int id)
{
    if (id < 1 || id > NMEM || !mem[id - 1].used) return;
    munmap(mem[id - 1].p, mem[id - 1].size); shm_unlink(mem[id - 1].name); mem[id - 1].used = 0;
}

/* ---------------- picture output ---------------- */
#define HP_PHYS 0x04B00000ul
#define HP_SIZE 0x30000
#define HP_WIN  0x10000
#define HR(o)   (*(volatile uint32_t *)(hp + (o)))
enum { HP_MAGIC = 0x00, HP_STATUS = 0x08, HP_RX_AVAIL = 0x0c, HP_TX_LEN = 0x10, HP_RX_REQ = 0x14,
       HP_RX_GOT = 0x18, HP_GEN = 0x20, HP_TX_TOTAL = 0x24 };
#define QL_PHYS 0x13ef0000ul
#define QO(o)   (*(volatile uint32_t *)(ql + (o)))
enum { QO_CTRL = 0x40, QO_KICK = 0x60 };
static volatile unsigned char *hp, *ql;
static void output(int on) { if (ql) { QO(QO_CTRL) = on ? QO(QO_CTRL) | 1 : QO(QO_CTRL) & ~1u; if (on) QO(QO_KICK) = 1; } }
static int host_send(const unsigned char *b, unsigned n)
{
    while (n) {
        uint32_t k = n > HP_WIN ? HP_WIN : n, before;
        if (!hp || !(HR(HP_STATUS) & 1)) return -1;
        before = HR(HP_TX_TOTAL); memcpy((void *)(hp + HP_WIN), b, k); HR(HP_TX_LEN) = k;
        if (HR(HP_TX_TOTAL) - before != k) return -1;
        b += k; n -= k;
    }
    return 0;
}

/* ---------------- the DSP ---------------- */
static struct {
    int max_w, started, sel, vhdr, refused, showing, clock;
    unsigned w, h, afull; uint32_t vpts, gen;
    uint64_t clk_us; unsigned long packets, frames, abytes;
    unsigned es; uint32_t ring;                 /* ES bytes waiting for a complete NAL; position in the 1 MiB video ring */
    struct { uint32_t pts; } show[256]; unsigned sr, sw; uint32_t shown;
} D;
static unsigned char es[ES_MAX];

/* ---------------- HD c64avc: the host decoder's pictures come back over the hostpipe RX ring ----------------
 * cicaalive_hd sends the 1280x720 stream to us as before (we forward it to vidsink).  On HD the car's c64avc would
 * decode it and write RGBA5551 into the three 1280x480 surfaces that hdview gave cicaalive in /dev/shmem/aap.l1.
 * vidsink now sends the decoded RGB5551 pictures back (hdr {HDF1, seq, w, h} + pixels); this thread copies them to
 * a surface, then exposes a flip in cicaalive_hd's CPR mailbox.  cicaalive_hd and hdview are the car's unmodified
 * consumers of that mailbox; only the producer (c64avc on the DM642) is modelled here. */
#define HDW 1280
#define HDH 480
#define HDFRAME (HDW * HDH * 2)
#define HD_MBX_MAGIC 0x48525043u
#define HD_DSP_MAGIC 0x44525043u
#define HD_HDR_MAGIC 0x31464448u
#define HD_MBX "/cicaa_mbx"
static struct {
    volatile uint32_t *m;
    unsigned char *fr, *map[3];
    uint32_t session, cfg, seq, decoded, gen;
} H;
static unsigned char hd_frame[HDFRAME];

static int hd_map_surfaces(void)
{
    FILE *f = fopen("/dev/shmem/aap.l1", "r");
    unsigned n, st, a[3]; int i;
    if (!f) return -1;
    if (fscanf(f, "AAL1 %u %x %x %x %x", &n, &st, &a[0], &a[1], &a[2]) != 5 || n != 3 || st != HDW * 2u || !a[0] || !a[1] || !a[2]) {
        fclose(f); return -1;
    }
    fclose(f);
    if (H.map[0]) return 0;
    for (i = 0; i < 3; i++) {
        H.map[i] = mmap_device_memory(0, HDFRAME, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, a[i]);
        if (H.map[i] == MAP_FAILED) { H.map[i] = 0; say("HD surface %d paddr %08x map failed", i, a[i]); return -1; }
    }
    say("HD surfaces mapped: %08x %08x %08x", a[0], a[1], a[2]);
    return 0;
}

/* read exactly n bytes from the hostpipe RX FIFO; the guest RX window is at hp + 0x20000 */
static int hd_take(unsigned char *d, unsigned n)
{
    unsigned done = 0;
    while (done < n) {
        unsigned av = HR(HP_RX_AVAIL), k = av;
        if (!k) { usleep(200); continue; }
        if (k > n - done) k = n - done;
        if (k > HP_WIN) k = HP_WIN;
        HR(HP_RX_REQ) = k;
        if (HR(HP_RX_GOT) != k) return -1;
        memcpy(d + done, (const void *)(hp + 2 * HP_WIN), k);
        done += k;
    }
    return 0;
}

static void *hd_thread(void *u)
{
    unsigned char hdr[16]; unsigned hgot = 0, pg = 0; int bad = 0;
    (void)u;
    for (;;) {
        volatile uint32_t *m = H.m;
        if (!m) {
            int fd = shm_open(HD_MBX, O_RDWR, 0); void *p;
            if (fd < 0) { usleep(10000); continue; }
            p = mmap(0, 4096, PROT_READ | PROT_WRITE | PROT_NOCACHE, MAP_SHARED, fd, 0); close(fd);
            if (p == MAP_FAILED) { usleep(10000); continue; }
            H.m = m = p; H.gen = HR(HP_GEN); say("HD mailbox mapped");
        }
        if (m[0] != HD_MBX_MAGIC || !m[3] || m[4] != 0x20u || m[5] != HDW || m[6] != HDH || m[7] != HDW * 2u) {
            usleep(2000); continue;
        }
        if (m[11] != H.session) {
            if (hd_map_surfaces()) { say("HD no surfaces in /dev/shmem/aap.l1 (yet)"); usleep(20000); continue; }
            H.session = m[11]; H.cfg = m[2]; H.seq = H.decoded = 0; H.gen = HR(HP_GEN);
            say("HD session %08x, cfg %u: waiting for host pixels", m[11], m[2]);
        }
        if (HR(HP_GEN) != H.gen) { H.gen = HR(HP_GEN); hgot = pg = 0; say("HD hostpipe reconnect"); }
        if (HR(HP_STATUS) & 2) { if (!bad) say("HD hostpipe RX overflow"); bad = 1; } else bad = 0;
        if (hgot < 16) {
            unsigned av = HR(HP_RX_AVAIL); if (!av) { usleep(300); continue; }
            if (hd_take(hdr + hgot, 16 - hgot)) { usleep(1000); continue; }
            hgot = 16;
            if (*(uint32_t *)hdr != HD_HDR_MAGIC || *(uint32_t *)(hdr + 8) != HDW || *(uint32_t *)(hdr + 12) != HDH) {
                /* garbage after a lost/partial frame: slide one byte and look for the next HDF1 */
                memmove(hdr, hdr + 1, 15); hgot = 15; continue;
            }
            pg = 0;
        } else {
            unsigned av = HR(HP_RX_AVAIL); if (!av) { usleep(200); continue; }
            if (hd_take(H.fr + pg, HDFRAME - pg)) { usleep(1000); continue; }
            pg = HDFRAME;
        }
        if (hgot == 16 && pg == HDFRAME) {
            uint32_t b = H.seq % 3, *d = (uint32_t *)(H.m + 16);
            memcpy(H.map[b], H.fr, HDFRAME);
            __asm__ __volatile__("" : : : "memory");
            d[0] = HD_DSP_MAGIC; d[10] = H.session; d[11] = H.cfg; d[14] = 0x20u; d[15] = 2;
            H.decoded++;
            H.m[0x70 / 4] = H.decoded; H.m[0x74 / 4] = 0;
            d[2] = b;
            __asm__ __volatile__("" : : : "memory");
            H.seq++;
            d[1] = H.seq;
            if (H.decoded == 1) say("HD first picture: seq %u buffer %u %dx%d", H.seq, b, HDW, HDH);
            hgot = 0; pg = 0;
        }
    }
    return 0;
}

static void image_load(void)
{
    static const struct { long at; unsigned char stock[4], wide[4]; } P[2] = {
        { 0x094518, { 0x02, 0x01, 0x68, 0x29 }, { 0x02, 0x01, 0x90, 0x29 } },      /* decoder width check 720 -> 800 */
        { 0x1ddcfc, { 0x02, 0x80, 0x17, 0x28 }, { 0x02, 0x80, 0x19, 0xa8 } } };    /* SPS width in macroblocks 46 -> 51 */
    int i, wide = 0, stock = 0; unsigned char b[4]; FILE *f = fopen(IMAGE_FILE, "rb");
    D.max_w = 0;
    if (!f) { say("no DSP image %s: nothing will decode", IMAGE_FILE); return; }
    for (i = 0; i < 2; i++)
        if (!fseek(f, P[i].at, SEEK_SET) && fread(b, 1, 4, f) == 4) { wide += !memcmp(b, P[i].wide, 4); stock += !memcmp(b, P[i].stock, 4); }
    fclose(f);
    D.max_w = wide == 2 ? 800 : stock ? 720 : 0;
    if (!D.max_w) {                          /* HD (c64avc) image: dspload_hd links our 1280x720 picture decoder */
        char ln[256]; int n = readlink(IMAGE_FILE, ln, sizeof ln - 1);
        if (n > 0) {
            ln[n] = 0;
            if (strstr(ln, "hd5551") || strstr(ln, "hd")) {
                D.max_w = 1280; say("image loaded: HD c64avc image %s, pictures up to 1280x720", ln); return;
            }
        }
    }
    if (D.max_w) say("image loaded: %s, pictures up to %d wide", wide == 2 ? "patched" : "stock", D.max_w);
    else say("unknown DSP image: nothing will decode");
}
static void dsp_stop(void)
{
    int w = D.max_w;
    if (D.packets) say("stopped: %lu packets, %lu pictures, %lu audio bytes", D.packets, D.frames, D.abytes);
    output(0); memset(&D, 0, sizeof D); D.max_w = w;
}
static void fail(const char *why) { say("error: %s", why); text(why); event(3, 1); D.refused = 1; output(0); }
static int params(const unsigned char *c, unsigned n)           /* avcC -> SPS/PPS as Annex-B */
{
    static const unsigned char SC[4] = { 0, 0, 0, 1 }; unsigned p = 6, k, i, l;
    if (n < 7 || c[0] != 1) return -1;
    for (k = 0, i = c[5] & 31; k < 2; k++) {
        for (; i; i--) {
            if (p + 2 > n) return -1;
            l = c[p] << 8 | c[p + 1]; p += 2;
            if (p + l > n || host_send(SC, 4) || host_send(c + p, l)) return -1;
            p += l;
        }
        if (!k) { if (p >= n) return -1; i = c[p++]; }
    }
    return 0;
}
static void nals(void)                          /* send the complete NAL units waiting in es[] */
{
    static const unsigned char AUD[6] = { 0, 0, 0, 1, 9, 0xf0 }, SC[4] = { 0, 0, 0, 1 }; unsigned o = 0, sent = 0;
    while (o + 4 <= D.es) {
        uint32_t l = (uint32_t)es[o] << 24 | es[o + 1] << 16 | es[o + 2] << 8 | es[o + 3];
        if (!l || l > ES_MAX - 4) { fail("bad NAL length in the video stream"); D.es = 0; return; }
        if (o + 4 + l > D.es) break;
        if ((es[o + 4] & 31) != 12) {           /* 12 = filler, ignored by decoders */
            if ((D.ring & 0xfffff) + 4 + l > 0x100000) say("note: a NAL unit crosses the 1 MiB video ring (decoded wrongly on the car)");
            if (host_send(SC, 4) || host_send(es + o + 4, l)) { fail("picture output lost"); D.es = 0; return; }
            sent = 1;
        }
        D.ring += 4 + l; o += 4 + l;
    }
    memmove(es, es + o, D.es -= o);
    if (sent && !D.es) {                        /* a whole picture: the decoder shows it at its time stamp */
        host_send(AUD, 6);
        D.show[D.sw++ % 256].pts = D.vpts;
        if (!D.frames++) say("first picture %ux%u", D.w, D.h);
        if (!D.showing) { D.showing = 1; output(1); }
    }
}
static void video(const unsigned char *b, unsigned n)
{
    if (D.refused) return;
    if (D.vhdr == 1) {                          /* 92-byte format block: width and height at +0x1c */
        char s[80];
        if (n < 92) { fail("short video format block"); return; }
        D.w = b[0x1c] | b[0x1d] << 8; D.h = b[0x1e] | b[0x1f] << 8; D.vhdr = 2;
        if (!D.w || !D.h || (int)D.w > D.max_w ||
            ((D.w + 15) / 16) * ((D.h + 15) / 16) > (D.max_w >= 1280 ? 3600u : MAX_MBS)) {
            snprintf(s, sizeof s, "Unsupported picture size %ux%u (image allows %d wide)", D.w, D.h, D.max_w); fail(s);
        }
        return;
    }
    if (D.vhdr == 2) { D.vhdr = 3; D.es = 0; D.ring += n; if (params(b, n)) fail("bad avcC or no decoder"); return; }
    if (D.vhdr != 3) return;                    /* pictures before a stream header */
    if (D.es + n > ES_MAX) { fail("picture too large"); D.es = 0; return; }
    memcpy(es + D.es, b, n); D.es += n;
}
static void audio(unsigned n)
{
    D.abytes += n;
    if (D.clock) return;
    D.afull += n;
    if (D.afull < AUDIO_FULL) return;
    text("Audio Pipe ES buffer is Full"); text("AVPipeReady"); text("StartRefClk Audio");
    D.clock = 1; D.clk_us = now_us(); say("clock started");
}
static int packet(const unsigned char *p, unsigned psize, const unsigned char *x, unsigned xsize)   /* data region, entry region */
{
    uint32_t dlen, cap, n, i, v, t;
    if (psize < 8 || xsize < 0x24 || memcmp(p, "MPEG", 4)) return -1;
    memcpy(&dlen, p + 4, 4); memcpy(&cap, x + 0x0c, 4); memcpy(&n, x + 0x10, 4);
    if (dlen > psize - 8 || n > cap || 0x24 + 8 * cap > xsize) return -1;
    for (i = 0; i < n; i++) {
        memcpy(&v, x + 0x24 + 8 * i, 4); memcpy(&t, x + 0x28 + 8 * i, 4);
        if (t & 0x80000000u) {
            unsigned type = t >> 24 & 0x7f, sub = t & 0xffffff;
            if (type == 121 && (sub == 3 || sub == 4)) D.sel = sub;
            else if (type == 121 && sub == 0x20 && D.sel == 3) { D.vhdr = 1; D.refused = 0; }
            else if (type == 121 && sub == 0x21 && D.sel == 3 && v != 0x41564331u) fail("video format is not AVC1");
            else if (type == 14) D.vpts = v;
        } else {
            if (v > dlen || t > dlen - v) return -1;
            if (D.sel == 3) video(p + 8 + v, t); else if (D.sel == 4) audio(t);
        }
    }
    D.packets++;
    if (D.vhdr == 3 && !D.refused && D.es) nals();
    return 0;
}
static void command(const unsigned char *c, unsigned size)
{
    unsigned id, len, i, al; uint32_t sum = 0, w;
    if (size < 0x10 || c[4] != 0xad) { say("command without its marker (%u bytes) ignored", size); return; }
    id = c[6] | c[7] << 8; len = c[10] | c[11] << 8; al = (len + 3) & ~3u;
    if (al + 0x10 > size) { say("command 0x%x: length %u does not fit", id, len); return; }
    for (i = 0; i < al + 12; i += 4) { memcpy(&w, c + i, 4); sum += w; }
    memcpy(&w, c + 12 + al, 4);
    if (w != sum) { say("command 0x%x: bad checksum, ignored", id); return; }
    if (verbose) say("command 0x%x len %u", id, len);
    switch (id) {
    case 0x80: text(D.max_w == 800 ? "emulated DM642, patched image" : "emulated DM642, stock image"); break;       /* GetBinInfo */
    case 0xe1: D.started = 1; D.gen = hp ? HR(HP_GEN) : 0; say("start"); event(4, 0); break;
    case 0xe2: dsp_stop(); event(5, 0); break;
    case 0x82: case 0xa2: case 0xa3: case 0xa4: case 0xe8: case 0xed: break;     /* debug level, mute x3, resume, play speed */
    default: say("command 0x%x is not one we know: ignored", id);
    }
}
static void *ticker(void *u)                    /* the DSP's time reports: time stamp of the picture on screen, 45 kHz (~20/s) */
{
    (void)u;
    for (;;) {
        struct timespec t = { 0, 50000000 }; nanosleep(&t, 0);
        pthread_mutex_lock(&mu);
        if (D.started && hp && HR(HP_GEN) != D.gen) { D.gen = HR(HP_GEN); if (D.frames && !D.refused) fail("host decoder restarted"); }
        if (D.clock) {
            uint32_t el = (uint32_t)(now_us() - D.clk_us), b[2] = { 0, 0 };
            while (D.sr != D.sw && D.show[D.sr % 256].pts <= el) D.shown = D.show[D.sr++ % 256].pts;
            b[1] = (uint32_t)((uint64_t)D.shown * 45u / 1000u);
            if (b[1]) message(0xe7, 1, b, 8);
        }
        if (D.showing && ql) QO(QO_KICK) = 1;
        if (D.clock && !unlink(TEST_ERROR)) { say("test: decode error reported"); text("Video Decode Error=0x1: emulator test"); }
        pthread_mutex_unlock(&mu);
    }
    return 0;
}

/* ---------------- resource manager ---------------- */
static int dsp_open(resmgr_context_t *ctp, io_open_t *msg, RESMGR_HANDLE_T *h, void *extra)
{
    const char *p = msg->connect.path; unsigned ch; char dir, tail; ep *e; int rc;
    (void)h;
    while (*p == '/') p++;
    pthread_mutex_lock(&mu);
    if (!*p) e = ep_get(K_DIR, 0, 0);
    else if (!strcmp(p, "ctrl")) e = ep_get(K_CTRL, 0, 0);
    else if (sscanf(p, "command_%8X%c%c", &ch, &dir, &tail) == 2 && (dir == 'i' || dir == 'o')) e = ep_get(K_CMD, ch, dir == 'i');
    else if (sscanf(p, "stream_%8X%c%c", &ch, &dir, &tail) == 2 && (dir == 'i' || dir == 'o')) e = ep_get(K_STREAM, ch, dir == 'i');
    else { pthread_mutex_unlock(&mu); return ENOENT; }
    if (!e) rc = ENOMEM;
    else if ((e->kind == K_CMD || e->kind == K_STREAM) && e->opens) rc = EBUSY;          /* one client per channel */
    else if ((rc = iofunc_open_default(ctp, msg, &e->attr, extra)) == EOK) { e->opens++; e->qr = e->qw = 0; }
    pthread_mutex_unlock(&mu);
    return rc;
}
static int dsp_close(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    ep *e = (ep *)ocb->attr;
    pthread_mutex_lock(&mu);
    if (e->opens) e->opens--;
    if (e->wait_id) { MsgError(e->wait_id, EINTR); e->wait_id = 0; }
    if (e->kind == K_STREAM && !e->in && D.started) { say("client gone without Stop"); dsp_stop(); }
    if (e->kind == K_CTRL && !e->opens) { int i; for (i = 1; i <= NMEM; i++) mem_del(i); }
    pthread_mutex_unlock(&mu);
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}
static int dsp_unblock(resmgr_context_t *ctp, io_pulse_t *msg, RESMGR_OCB_T *ocb)
{
    ep *e = (ep *)ocb->attr; int rc = iofunc_unblock_default(ctp, msg, ocb), id;
    if (rc != _RESMGR_DEFAULT) return rc;
    pthread_mutex_lock(&mu);
    id = e->wait_id; e->wait_id = 0;
    pthread_mutex_unlock(&mu);
    if (id) MsgError(id, EINTR);
    return _RESMGR_NOREPLY;
}
static int dsp_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    ep *e = (ep *)ocb->attr; int rc = iofunc_devctl_default(ctp, msg, ocb), n = msg->i.nbytes, out = 0; unsigned char *d = _DEVCTL_DATA(msg->i);
    uint32_t a[2];
    if (rc != (int)_RESMGR_DEFAULT) return rc;
    if (((unsigned)msg->i.dcmd >> 16 & 0x3fff) != (unsigned)n) return EINVAL;
    if (((unsigned)msg->i.dcmd & 0x80000000u) && ctp->info.msglen < (int)(sizeof msg->i + n)) return EBADMSG;
    rc = EOK;
    pthread_mutex_lock(&mu);
    switch ((unsigned)msg->i.dcmd) {
    case 0x40100501: if (e->kind != K_CTRL) { rc = EINVAL; break; } memset(d, 0, 16); d[0] = 2; out = 16; break;
    case 0xc0500503: {
        char name[32]; int id; uint32_t size;
        if (e->kind != K_CTRL) { rc = EINVAL; break; }
        memcpy(&size, d, 4); id = mem_new(size, name);
        if (!id) { rc = ENOMEM; break; }
        strcpy((char *)d + 8, name); memcpy(d + 72, &id, 4); out = 80; break; }
    case 0x80080504: if (e->kind != K_CTRL) { rc = EINVAL; break; } memcpy(a, d, 4); mem_del((int)a[0]); break;
    case 0x8004050c: if (e->kind != K_CTRL) { rc = EINVAL; break; } say("reboot"); dsp_stop(); image_load(); break;
    case 0x81280505:
        if (e->kind != K_CMD || e->in) { rc = EINVAL; break; }
        memcpy(a, d + 16, 4); if (a[0] > 0x100) { rc = EINVAL; break; }
        if (e->chan == 0x14) command(d + 40, a[0]);
        break;
    case 0x82100507: {
        unsigned char r[RX]; uint32_t cnt, id[2], off[2], sz[2]; int i, bad = 0;
        if (e->kind != K_STREAM || e->in) { rc = EINVAL; break; }
        memcpy(&cnt, d, 4); if (cnt != 2) { say("a buffer of %u ranges is not one we know", (unsigned)cnt); rc = EINVAL; break; }
        for (i = 0; i < 2; i++) {
            memcpy(&id[i], d + 32 * i + 16, 4); memcpy(&off[i], d + 32 * i + 32, 4); memcpy(&sz[i], d + 32 * i + 36, 4);
            if (id[i] < 1 || id[i] > NMEM || !mem[id[i] - 1].used || off[i] > mem[id[i] - 1].size || sz[i] > mem[id[i] - 1].size - off[i]) bad = 1;
        }
        if (bad) { rc = EINVAL; break; }
        if (!D.started) say("packet before Start: dropped");
        else if (packet(mem[id[0] - 1].p + off[0], sz[0], mem[id[1] - 1].p + off[1], sz[1])) fail("malformed MPEG packet");
        memset(r, 0, 16); r[0] = 1; r[8] = 4; memcpy(r + 16, d, 0x210);                 /* the buffer is the host's again */
        push(ep_get(K_STREAM, e->chan, 1), r);
        break; }
    case 0xc2200506:
        if (!e->in) { rc = EINVAL; break; }
        if (e->qr != e->qw) { memcpy(d, e->q[e->qr++ % QN], RX); out = RX; break; }
        if (e->wait_id) { rc = EBUSY; break; }
        e->wait_id = ctp->rcvid; pthread_mutex_unlock(&mu);
        return _RESMGR_NOREPLY;
    case 0x8008050a:                              /* packets are consumed when they arrive: nothing left to wait for */
        if (e->wait_id) { MsgError(e->wait_id, EAGAIN); e->wait_id = 0; }
        break;
    default: say("devctl 0x%x is not one we know", (unsigned)msg->i.dcmd); rc = ENOTTY;
    }
    pthread_mutex_unlock(&mu);
    if (rc != EOK) return rc;
    memset(&msg->o, 0, sizeof msg->o); msg->o.nbytes = out;
    return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + out);
}
int main(int argc, char **argv)
{
    dispatch_t *dpp; resmgr_attr_t ra; dispatch_context_t *ctp; void *m; pthread_t th, hth;
    verbose = argc > 1 && !strcmp(argv[1], "-v");
    setvbuf(stdout, 0, _IOLBF, 0);
    m = mmap_device_memory(0, HP_SIZE, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, HP_PHYS);
    if (m != MAP_FAILED && *(volatile uint32_t *)m == 0x50495048) hp = m; else say("no video cic-hostpipe: nothing will decode");
    m = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, QL_PHYS);
    if (m != MAP_FAILED && *(volatile uint32_t *)m == 0x514c4159u) ql = m; else say("no SM501 host overlay window");
    image_load();
    if (!(dpp = dispatch_create())) { perror("dispatch_create"); return 1; }
    memset(&ra, 0, sizeof ra); ra.nparts_max = 1; ra.msg_max_size = 2048;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &iof);
    cf.open = dsp_open; iof.devctl = dsp_devctl; iof.close_ocb = dsp_close; iof.unblock = dsp_unblock;
    if (resmgr_attach(dpp, &ra, "/dev/dspipc/dm642.0", _FTYPE_ANY, _RESMGR_FLAG_DIR, &cf, &iof, 0) == -1) { perror("resmgr_attach"); return 1; }
    if (pthread_create(&th, 0, ticker, 0)) { perror("pthread_create"); return 1; }
    H.fr = hd_frame;
    if (pthread_create(&hth, 0, hd_thread, 0)) { perror("pthread_create HD"); return 1; }
    say("up pid=%d", getpid());
    ctp = dispatch_context_alloc(dpp);
    for (;;) { if (!(ctp = dispatch_block(ctp))) { perror("dispatch_block"); return 1; } dispatch_handler(ctp); }
}

/* devg-qsm501.c -- display driver for the CIC's io-display (QNX 6.3.2 SP2 "GF" devg ABI) on QEMU's SM501.
 *
 * WHY THIS EXISTS (M3a finding, proven): the SDK's devg-smi5xx.so is a Photon-era (6.3.0SP1) driver; the car's
 * io-display (630SP2) rejects it ("graphics driver does not support required functionality": its miscfuncs table has
 * no slot at +60 = attach_external) and the modefuncs/miscfuncs/memfuncs layouts differ.  The 630SP2 table layouts
 * used here were recovered from the car's own devg-carmine.so (docs/research/emulator/m3-notes/sm501.md has the slot maps).
 * We therefore write our own driver against that ABI and keep the car's io-display and libgf unmodified.
 *
 * Scope: one display (dispno 0), up to 8 layers (Carmine gf layer indices 0-7), 8/16/32 bpp, fixed modes.
 * Layers are composed by the HOST: our QEMU SM501 model has a layer compositor register window (SM501_QLAYERS at
 * rbase + 0xF0000, QEMU patch 0022; not on a real SM501); this driver only writes layer state there.
 * No IRQ (QEMU's SM501 model raises none); vsync is emulated by a 16 ms sleep.  2D drawing is the software
 * libffb path (the car's libffb.so.2), like devg-flat.
 *
 * Everything here that touches register layout is INFERRED from the SM501 data sheet semantics as implemented by
 * QEMU hw/display/sm501.c -- never run on a real SM501.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <stdint.h>
#include <sys/mman.h>
#include <pthread.h>
/* the SDK headers declare the (Photon-era) prototypes of our exported entry points; rename those declarations away */
#define devg_get_modefuncs hdr_devg_get_modefuncs
#define devg_get_memfuncs hdr_devg_get_memfuncs
#define devg_get_miscfuncs hdr_devg_get_miscfuncs
#define devg_get_corefuncs hdr_devg_get_corefuncs
#define devg_get_contextfuncs hdr_devg_get_contextfuncs
#define devg_get_vcapfuncs hdr_devg_get_vcapfuncs
#include <graphics/display.h>
/* The SDK's disp_surface_t has a 32-bit paddr (Photon era).  The 630SP2 surface struct (proven from the car's
 * carmine_alloc_surface -> disp_vm_alloc_surface: size field = 88, flags@28, width@32, height@36) has a 64-bit paddr. */
typedef struct {
    int size; unsigned pixel_format; unsigned offset; unsigned char *vidptr; uint64_t paddr;
    unsigned stride; unsigned flags; int width; int height; void *palette; int palette_valid_entries;
    void *adapter; unsigned pad[9];
} qsurf_t;
typedef char chk_qsurf_size[(sizeof(qsurf_t) == 88) ? 1 : -1];
#define disp_surface_t qsurf_t
#undef devg_get_modefuncs
#undef devg_get_memfuncs
#undef devg_get_miscfuncs
#undef devg_get_corefuncs
#undef devg_get_contextfuncs
#undef devg_get_vcapfuncs

/* ---------------------------------------------------------------- trace log (shared memory file)
 * One open/write/close per line (the file cannot stay open: io-display closes its descriptors after probing the driver tables,
 * proven: with a cached descriptor its lines after devg_get_miscfuncs were lost).  A line costs ~1 ms of guest time, so calls that
 * repeat on every frame of an HMI animation log only what CHANGES (layer setters, layer_update_end) or only their first
 * FRAME_TRACE calls (LOGN); before, a frame cost ~10 lines and the file grew ~400 bytes per frame for as long as the HMI ran
 * (docs/research/emulator/m1-notes/transition-fps.md). */
static void LOG(const char *fmt, ...)
{
    char b[256]; va_list ap; int n, fd;
    n = snprintf(b, 24, "[%d] ", (int)getpid());
    va_start(ap, fmt); n += vsnprintf(b + n, sizeof b - 2 - n, fmt, ap); va_end(ap);
    b[n++] = '\n';
    fd = open("/dev/shmem/qsm501.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) { write(fd, b, n); close(fd); }
}
#ifndef FRAME_TRACE
#define FRAME_TRACE 64
#endif
#define LOGN(cnt, ...) do { static int cnt; if (cnt < FRAME_TRACE) { cnt++; LOG(__VA_ARGS__); } } while (0)
static int lay_logged;            /* a layer setter logged a change since the last layer_update_end */
#define LOGC(...) do { lay_logged = 1; LOG(__VA_ARGS__); } while (0)

/* ---------------------------------------------------------------- SM501 registers (offsets from rbase) */
#define R_SYSCTRL      0x000000
#define R_IRQ_MASK     0x000030
#define R_CURGATE      0x000038
#define R_CURCLOCK     0x00003C
#define R_PM0_GATE     0x000040
#define R_PM0_CLOCK    0x000044
#define R_PM_CTRL      0x000054
#define R_DEVID        0x000060
#define DC             0x080000
#define PNL_CTRL       (DC + 0x000)
#define PNL_FB_ADDR    (DC + 0x00C)
#define PNL_FB_OFFSET  (DC + 0x010)
#define PNL_FB_WIDTH   (DC + 0x014)
#define PNL_FB_HEIGHT  (DC + 0x018)
#define PNL_TL         (DC + 0x01C)
#define PNL_BR         (DC + 0x020)
#define PNL_HTOT       (DC + 0x024)
#define PNL_HSYNC      (DC + 0x028)
#define PNL_VTOT       (DC + 0x02C)
#define PNL_VSYNC      (DC + 0x030)
/* host layer compositor (QEMU extension, emulator/qemu/patches/0022; register meanings in hw/display/sm501.c SM501_QLAYERS) */
#define QL             0x0F0000
#define QL_ID          (QL + 0x000)
#define QL_ID_VALUE    0x514c4159u
#define QL_CTRL        (QL + 0x004)
#define QL_COMMIT      (QL + 0x008)
#define QL_ORDER       (QL + 0x00C)
#define QL_LAYER(n)    (QL + 0x100 + (n) * 0x40)
#define Q2_ALLOC       0x010              /* offsets inside the QL window (client mapping starts at QL) */
#define Q2_BANK(n)     (0x2000 + (n) * 0x40)
#define QL_WINDOW      0x4000
enum { QL_FMT_ARGB8888, QL_FMT_RGBA8888, QL_FMT_RGB565, QL_FMT_ARGB1555, QL_FMT_RGB888, QL_FMT_GREY8 };

/* ---------------------------------------------------------------- driver state (one adapter) */
#define NLAY 8                    /* Carmine gf layer indices 0-7 */
#define MAXSURF 64
#define SURF_BASE 0x1000u        /* surfaces start just above 0; the boot-time panel buffer at 0 is dead once a layer is enabled (3 full-HD-ish buffers must fit 8 MB) */
typedef struct {
    volatile uint32_t *regs;
    uint8_t *vram;
    uint32_t rbase, vbase, vsize;
    uint32_t alloc_next;                       /* top of the allocated region; space below it is reused through the free list */
    int mode_set, cur_mode, xres, yres, bpp, pitch;
    int nlayers, mainlayer;                    /* opts layers=N (1..8, default 1), mainlayer=K (default 0) */
    uint32_t alloc_limit;                      /* = vsize: the host composes, no scan-out buffers in VRAM */
    disp_surface_t *surfs[MAXSURF];
    int inited;
} QCtx;
static QCtx Q;

static void wr(uint32_t off, uint32_t v) { Q.regs[off / 4] = v; }
static uint32_t rd(uint32_t off) { return Q.regs[off / 4]; }

static void parse_opts(char *s)
{
    /* "rbase=0x13e00000,vbase=0x10000000,vsize=0x800000" or a file name containing that (first non-comment line) */
    char buf[512] = "";
    if (s && s[0] == '/') {
        FILE *f = fopen(s, "r");
        if (f) { char l[256]; while (fgets(l, sizeof l, f)) { if (l[0] == '#' || l[0] == '\n') continue; strncat(buf, l, sizeof buf - strlen(buf) - 1); } fclose(f); }
    } else if (s) strncpy(buf, s, sizeof buf - 1);
    { char *p = buf;
      while (*p) {
        char *k = p, *v;
        while (*p && *p != ',' && *p != '\n') p++;
        if (*p) *p++ = 0;
        v = strchr(k, '=');
        if (!v) continue; *v++ = 0;
        if (!strcmp(k, "rbase")) Q.rbase = strtoul(v, 0, 0);
        else if (!strcmp(k, "vbase")) Q.vbase = strtoul(v, 0, 0);
        else if (!strcmp(k, "vsize")) Q.vsize = strtoul(v, 0, 0);
        else if (!strcmp(k, "layers")) Q.nlayers = (int)strtoul(v, 0, 0);
        else if (!strcmp(k, "mainlayer")) Q.mainlayer = (int)strtoul(v, 0, 0);
      } }
}

static int hw_map(void)
{
    if (Q.inited) return 0;
    if (!Q.rbase) Q.rbase = 0x13e00000u;
    if (!Q.vbase) Q.vbase = 0x10000000u;
    if (!Q.vsize) Q.vsize = 0x800000u;
    if (Q.nlayers < 1) Q.nlayers = 1;
    if (Q.nlayers > NLAY) Q.nlayers = NLAY;
    if (Q.mainlayer < 0 || Q.mainlayer >= Q.nlayers) Q.mainlayer = 0;
    Q.regs = mmap(0, 0x200000, PROT_READ | PROT_WRITE | PROT_NOCACHE, MAP_SHARED | MAP_PHYS, NOFD, Q.rbase);
    Q.vram = mmap(0, Q.vsize, PROT_READ | PROT_WRITE | PROT_NOCACHE, MAP_SHARED | MAP_PHYS, NOFD, Q.vbase);
    if (Q.regs == (void *)MAP_FAILED || Q.vram == (void *)MAP_FAILED) { LOG("mmap failed errno=%d", errno); return -1; }
    LOG("mapped regs=%p vram=%p devid=%08x ql_id=%08x", (void *)Q.regs, (void *)Q.vram, rd(R_DEVID), rd(QL_ID));
    if (rd(QL_ID) != QL_ID_VALUE) { LOG("no host layer compositor (QEMU without emulator/qemu/patches/0022)"); return -1; }
    Q.inited = 1;
    return 0;
}

/* ---------------------------------------------------------------- mode table */
typedef struct { int x, y; } Res;
static const Res res_tab[] = { {1280, 480}, {800, 480}, {640, 480} };
#define NRES (int)(sizeof res_tab / sizeof res_tab[0])
/* mode number = (bits per pixel << 8) | resolution index; 32bpp = ARGB8888, 16bpp = RGB565 */
static int mode_ok(int mode) { int b = mode >> 8, i = mode & 255; return (b == 32 || b == 16) && i < NRES; }
static unsigned mode_fmt(int mode) { return (mode >> 8) == 32 ? DISP_SURFACE_FORMAT_ARGB8888 : DISP_SURFACE_FORMAT_RGB565; }
static int fmt_bytes(unsigned fmt) { return (int)((fmt + 0x07000000u) >> 27); }

/* ---------------------------------------------------------------- modefuncs */
static void module_info(disp_adapter_t *a, disp_module_info_t *info)
{
    memset(info, 0, sizeof *info);
    info->ddk_version_major = 1; info->ddk_version_minor = 2; info->driver_rev = 1;
    info->description = "QEMU SM501 (CIC emulation)";
}

static int m_init(disp_adapter_t *a, char *opt)
{
    LOG("mode.init adapter=%p opt=%s size=%d", (void *)a, opt ? opt : "(null)", a ? a->size : -1);
    parse_opts(opt);
    if (hw_map()) return -1;
    a->ms_ctx = &Q; a->mm_ctx = &Q; a->gd_ctx = &Q;
    /* adapter fields beyond gd/ms/mm_ctx are NOT touched: the SDK header's layout (32-bit paddr in the pci union) differs from 630SP2's */
    /* power gates on: memory, display, 2D; mode 0 */
    wr(R_PM0_GATE, 0x00000fffu);
    wr(R_PM_CTRL, 0);
    return 0;
}
static void m_fini(disp_adapter_t *a) { LOG("mode.fini"); }

static int m_get_modelist(disp_adapter_t *a, int dispno, disp_mode_t *list, int index, int size)
{
    int i, n = 0; disp_mode_t all[16];
    for (i = 0; i < NRES; i++) { all[n++] = (disp_mode_t)(0x2000 | i); all[n++] = (disp_mode_t)(0x1000 | i); }
    LOG("get_modelist dispno=%d index=%d size=%d", dispno, index, size);
    for (i = 0; index + i < n && i < size - 1; i++) list[i] = all[index + i];
    list[i] = DISP_MODE_LISTEND;
    return 0;
}

static int m_get_modeinfo(disp_adapter_t *a, int dispno, disp_mode_t mode, void *info)
{
    unsigned char b[92]; int req = *(short *)info;
    LOG("get_modeinfo dispno=%d mode=0x%x infosize=%d", dispno, mode, req);
    if (!mode_ok(mode)) return -1;
    memset(b, 0, sizeof b);
    *(short *)(b + 0) = 92; *(short *)(b + 2) = (short)mode;
    *(int *)(b + 4) = res_tab[mode & 255].x; *(int *)(b + 8) = res_tab[mode & 255].y;
    *(unsigned *)(b + 12) = mode_fmt(mode);
    *(unsigned *)(b + 16) = 0;                                  /* flags */
    *(unsigned *)(b + 20) = Q.vbase;                            /* fb_addr (obsolete) */
    *(int *)(b + 24) = res_tab[mode & 255].x * fmt_bytes(mode_fmt(mode));
    *(unsigned *)(b + 28) = Q.vsize;
    *(unsigned *)(b + 32) = 16;                                 /* crtc_start_gran (pixels) */
    *(unsigned *)(b + 36) = 1 /*SET_DISPLAY_OFFSET*/ | 4 /*DPMS*/;
    *(short *)(b + 40) = 60;                                    /* refresh[0] */
    *(unsigned *)(b + 72) = fmt_bytes(mode_fmt(mode));          /* as carmine: bytes per pixel */
    *(unsigned *)(b + 76) = 4096; *(unsigned *)(b + 80) = 4096;
    if (req <= 0 || req > 92) req = 92;
    *(short *)b = (short)req;
    memcpy(info, b, req);
    return 0;
}

static void program_panel(uint32_t fb_off)
{
    int bytes = Q.bpp / 8, w = Q.xres, h = Q.yres;
    uint32_t pitch = Q.pitch;
    wr(PNL_FB_ADDR, fb_off & 0x03fffff0u);
    wr(PNL_FB_OFFSET, (pitch << 16) | pitch);       /* window width bytes / fb pitch bytes */
    wr(PNL_FB_WIDTH, ((uint32_t)w << 16) | (uint32_t)w);
    wr(PNL_FB_HEIGHT, ((uint32_t)h << 16) | (uint32_t)h);
    wr(PNL_TL, 0); wr(PNL_BR, ((uint32_t)(h - 1) << 16) | (uint32_t)(w - 1));
    wr(PNL_HTOT, ((uint32_t)(w + 40 - 1) << 16) | (uint32_t)(w - 1));
    wr(PNL_HSYNC, ((uint32_t)32 << 16) | (uint32_t)(w + 8));
    wr(PNL_VTOT, ((uint32_t)(h + 20 - 1) << 16) | (uint32_t)(h - 1));
    wr(PNL_VSYNC, ((uint32_t)3 << 16) | (uint32_t)(h + 4));
    wr(PNL_CTRL, (1u << 27) | (1u << 26) | (1u << 25) | (1u << 24) | (1u << 2) |
                 (bytes == 4 ? 2u : bytes == 2 ? 1u : 0u));      /* FPEN BIAS DATA VDD | EN | bpp */
}

static void dumpw(const char *tag, const void *p, int n)
{
    const uint32_t *w = p; char b[200]; int i, k = 0;
    for (i = 0; i < n && k < 180; i++) k += snprintf(b + k, sizeof b - k, "%08x ", w[i]);
    LOG("  %s@%p: %s", tag, p, b);
}
static int m_set_mode(disp_adapter_t *a, int dispno, disp_mode_t mode, disp_crtc_settings_t *st, disp_surface_t *surf, unsigned flags)
{
    if (st) dumpw("arg4", st, 20);
    if (surf) dumpw("arg5", surf, 20);
    LOG("set_mode dispno=%d mode=0x%x st=%p surf=%p flags=0x%x", dispno, mode, (void *)st, (void *)surf, flags);
    if (st) LOG("  crtc %dx%d@%d clk=%u htot=%d vtot=%d", st->xres, st->yres, st->refresh, st->pixel_clock, st->h_total, st->v_total);
    if (!mode_ok(mode)) return -1;
    Q.cur_mode = mode; Q.xres = res_tab[mode & 255].x; Q.yres = res_tab[mode & 255].y; Q.bpp = (mode >> 8);
    Q.pitch = Q.xres * (Q.bpp / 8); Q.mode_set = 1;
    if (surf) { LOG("  surf off=%u pitch=%u fmt=%08x %dx%d", surf->offset, surf->stride, surf->pixel_format, surf->width, surf->height); Q.pitch = surf->stride ? (int)surf->stride : Q.pitch; }
    program_panel(surf ? surf->offset : 0);
    return 0;
}
static int m_wait_vsync(disp_adapter_t *a, int dispno) { usleep(16000); return 0; }
static int m_set_dpms(disp_adapter_t *a, int dispno, int mode) { LOG("set_dpms %d", mode); return 0; }
static int m_set_display_offset(disp_adapter_t *a, int dispno, unsigned offset, int wait)
{
    LOG("set_display_offset %u wait=%d", offset, wait);
    if (Q.mode_set) wr(PNL_FB_ADDR, offset & 0x03fffff0u);
    if (wait) usleep(16000);
    return 0;
}
static int m_set_palette(disp_adapter_t *a, int dispno, int index, int count, disp_color_t *pal)
{
    int i; LOG("set_palette %d %d", index, count);
    for (i = 0; i < count; i++) Q.regs[(DC + 0x400) / 4 + index + i] = pal[i] & 0xffffff;
    return 0;
}

/* ---------------------------------------------------------------- layers (composed by the host)
 * N layers (opts "layers=N", default 1, max 8 = Carmine's gf indices 0-7; "mainlayer=K" marks the layer libgf reports as main).
 * Each layer has its own surface, src/dst viewport (inclusive corners, no scaling: the Carmine driver has no scaler either),
 * enable, blend (mode, m1, m2) and chroma key.  State set by the layer_* calls is PENDING; layer_update_end(mask) commits the
 * masked layers' pending state and writes the committed state of all layers to the host compositor (QL_* registers + QL_COMMIT).
 * z-order = zorder[] bottom to top (set by layer_set_order; the layermanager log calls its layersOrder "from bottom to top";
 * default 0..N-1).  The host scans the layer surfaces live (like a hardware plane): drawing into a displayed surface shows on
 * the next display refresh, no update call needed.  Pixel format per layer surface (ARGB8888, RGBA8888, RGB565, ARGB1555,
 * RGB888; PAL8 as grey).  Composed output: black, then each enabled layer bottom to top. */
typedef struct {
    int en; disp_surface_t *surf;
    int sx1, sy1, sx2, sy2, dx1, dy1, dx2, dy2;
    unsigned bmode; int m1, m2;                 /* blend: DISP_BLEND_SRC_*|DST_*, 0 = off (opaque); constants M1/M2 are 0..255 */
    unsigned cmode; unsigned c0, c1, cmask;     /* chroma key: DISP_CHROMA_OP_* (0 = off), colour range, mask */
} Lay;
static Lay pend[NLAY], comm[NLAY];
static int zorder[NLAY] = { 0, 1, 2, 3, 4, 5, 6, 7 };
static pthread_mutex_t comp_mx = PTHREAD_MUTEX_INITIALIZER;

static int layer_ok(int l) { return l >= 0 && l < Q.nlayers && l < NLAY; }

static int l_query(disp_adapter_t *a, int dispno, int layer, int fmt_idx, void *infop)
{
    unsigned char b[120]; int req = *(int *)infop;
    static const unsigned fmts[] = { DISP_LAYER_FORMAT_ARGB8888, DISP_LAYER_FORMAT_RGB565, DISP_LAYER_FORMAT_ARGB1555 };
    LOG("layer_query disp=%d layer=%d fmt_idx=%d size=%d", dispno, layer, fmt_idx, req);
    if (!layer_ok(layer) || fmt_idx < 0 || fmt_idx >= 3) return -1;
    memset(b, 0, sizeof b);
    *(int *)(b + 0) = 120;
    *(unsigned *)(b + 4) = fmts[fmt_idx];
    *(unsigned *)(b + 8) = (layer == Q.mainlayer ? DISP_LAYER_CAP_MAIN_DISPLAY : 0) | DISP_LAYER_CAP_PAN_SOURCE;
    *(int *)(b + 24) = 4096; *(int *)(b + 28) = 4096;                /* src max h/w */
    *(int *)(b + 32) = 4096; *(int *)(b + 36) = 4096;                /* src max viewport */
    *(int *)(b + 40) = Q.yres ? Q.yres : 480; *(int *)(b + 44) = Q.xres ? Q.xres : 1280;   /* dst max h/w */
    *(int *)(b + 48) = 1; *(int *)(b + 52) = 1;                      /* dst min */
    *(int *)(b + 56) = 1; *(int *)(b + 60) = 1; *(int *)(b + 64) = 1; *(int *)(b + 68) = 1;
    if (req <= 0 || req > 120) req = 120;
    *(int *)b = req;
    memcpy(infop, b, req);
    return 0;
}
/* the setters log a value only when it differs from the pending one (the HMI repeats the whole state on every frame; a flip
 * between a layer's two buffers is not a change: set_surface logs a surface that is neither the pending nor the previous one) */
static disp_surface_t *prev_surf[NLAY];
static int l_enable(disp_adapter_t *a, int d, int l) { if (!layer_ok(l) || !pend[l].en) LOGC("layer_enable %d", l); if (layer_ok(l)) pend[l].en = 1; return 0; }
static int l_disable(disp_adapter_t *a, int d, int l) { if (!layer_ok(l) || pend[l].en) LOGC("layer_disable %d", l); if (layer_ok(l)) pend[l].en = 0; return 0; }
static int l_set_surface(disp_adapter_t *a, int d, int l, int si, void *s)
{
    disp_surface_t *ns = s ? ((disp_surface_t **)s)[0] : 0;
    if (!layer_ok(l) || (pend[l].surf != ns && prev_surf[l] != ns)) LOGC("layer_set_surface layer=%d arg4=%d surfs=%p -> %p", l, si, s, (void *)ns);
    if (layer_ok(l) && pend[l].surf != ns) prev_surf[l] = pend[l].surf;
    /* 5th argument is a pointer to an ARRAY of surface pointers (630SP2; proven from carmine_layer_set_surface: r7 = *p);
     * the 4th argument (4 in our run) is not a surface index as in the Photon-era header. */
    if (layer_ok(l)) pend[l].surf = s ? ((disp_surface_t **)s)[0] : 0;
    return 0;
}
static int l_src(disp_adapter_t *a, int d, int l, int x1, int y1, int x2, int y2)
{ if (!layer_ok(l) || pend[l].sx1 != x1 || pend[l].sy1 != y1 || pend[l].sx2 != x2 || pend[l].sy2 != y2) LOGC("layer_src %d: %d,%d,%d,%d", l, x1, y1, x2, y2);
  if (layer_ok(l)) { pend[l].sx1 = x1; pend[l].sy1 = y1; pend[l].sx2 = x2; pend[l].sy2 = y2; } return 0; }
static int l_dst(disp_adapter_t *a, int d, int l, int x1, int y1, int x2, int y2)
{ if (!layer_ok(l) || pend[l].dx1 != x1 || pend[l].dy1 != y1 || pend[l].dx2 != x2 || pend[l].dy2 != y2) LOGC("layer_dst %d: %d,%d,%d,%d", l, x1, y1, x2, y2);
  if (layer_ok(l)) { pend[l].dx1 = x1; pend[l].dy1 = y1; pend[l].dx2 = x2; pend[l].dy2 = y2; } return 0; }
static int l_blend(disp_adapter_t *a, int d, int l, unsigned m, int m1, int m2)
{ if (!layer_ok(l) || pend[l].bmode != m || pend[l].m1 != (m1 & 255) || pend[l].m2 != (m2 & 255)) LOGC("layer_blend %d: mode=%x m1=%d m2=%d", l, m, m1, m2);
  if (layer_ok(l)) { pend[l].bmode = m; pend[l].m1 = m1 & 255; pend[l].m2 = m2 & 255; } return 0; }
static int l_chroma(disp_adapter_t *a, int d, int l, unsigned m, disp_color_t c0, disp_color_t c1, disp_color_t mask)
{ if (!layer_ok(l) || pend[l].cmode != m || pend[l].c0 != c0 || pend[l].c1 != c1 || pend[l].cmask != mask) LOGC("layer_chroma %d: mode=%x c0=%x c1=%x mask=%x", l, m, c0, c1, mask);
  if (layer_ok(l)) { pend[l].cmode = m; pend[l].c0 = c0; pend[l].c1 = c1; pend[l].cmask = mask; } return 0; }
static int l_bsc(disp_adapter_t *a, int d, int l, int v) { LOG("layer_bsc %d", v); return 0; }
static int l_flags(disp_adapter_t *a, int d, int l, unsigned m, unsigned v) { LOG("layer_flags %x %x", m, v); return 0; }
static void l_update_begin(disp_adapter_t *a, int d, int l) { LOGN(nb, "layer_update_begin mask=%x", l); }

/* effective rectangles of a layer: returns 0 when nothing is visible.  Output: panel rect (x0,y0,w,h) and the source origin */
static int layer_rect(const Lay *L, int *x0, int *y0, int *w, int *h, int *sx, int *sy)
{
    const disp_surface_t *s = L->surf; int dw, dh, sw, sh, ddx, ddy;
    if (!s) return 0;
    sw = L->sx2 - L->sx1 + 1; sh = L->sy2 - L->sy1 + 1;
    if (!(L->sx1 | L->sy1 | L->sx2 | L->sy2)) { sw = s->width; sh = s->height; }               /* viewport never set: whole surface */
    dw = L->dx2 - L->dx1 + 1; dh = L->dy2 - L->dy1 + 1;
    if (!(L->dx1 | L->dy1 | L->dx2 | L->dy2)) { dw = sw; dh = sh; }                            /* ditto: at the origin, unscaled */
    if (sw > dw) sw = dw; if (sh > dh) sh = dh;
    if (sw > (int)s->width - L->sx1) sw = s->width - L->sx1;
    if (sh > (int)s->height - L->sy1) sh = s->height - L->sy1;
    *x0 = L->dx1; *y0 = L->dy1; *sx = L->sx1; *sy = L->sy1; *w = sw; *h = sh;
    ddx = 0; ddy = 0;
    if (*x0 < 0) { ddx = -*x0; } if (*y0 < 0) { ddy = -*y0; }
    *x0 += ddx; *sx += ddx; *w -= ddx; *y0 += ddy; *sy += ddy; *h -= ddy;
    if (*x0 + *w > Q.xres) *w = Q.xres - *x0;
    if (*y0 + *h > Q.yres) *h = Q.yres - *y0;
    return *w > 0 && *h > 0 && *sx >= 0 && *sy >= 0;
}

static int ql_fmt(unsigned f)
{
    switch (f) {
    case DISP_SURFACE_FORMAT_ARGB8888: return QL_FMT_ARGB8888;
    case DISP_SURFACE_FORMAT_RGBA8888: return QL_FMT_RGBA8888;
    case DISP_SURFACE_FORMAT_RGB565: return QL_FMT_RGB565;
    case DISP_SURFACE_FORMAT_ARGB1555: return QL_FMT_ARGB1555;
    case DISP_SURFACE_FORMAT_RGB888: return QL_FMT_RGB888;
    case DISP_SURFACE_FORMAT_PAL8: return QL_FMT_GREY8;
    default: return -1;
    }
}
/* Video capture (vcap) -> video layer, as devg-carmine.so (devg_get_vcapfuncs 0xa0a0, set_props 0xa400, bind_layer 0xab60).  Two
 * clients program the one capture on the car, and here: dev-videoctrl its input side (source, crop, input size, flags, on/off), the
 * layermanager its output size and its layer: showing the video displayable (cid 28) makes it bind the capture to gf layer 6
 * (layermanager.elf 0x80535f4), whose destination viewport is the place on the screen.  The captured picture is the SM501 host overlay
 * (QEMU 0025/0026/0032): this driver writes all its registers but bit 0 of QO_CTRL, the video DSP's output (guest/fakes/dspipc). */
#define VIDEO_LAYER 6
#define QO_CTRL  (QL + 0x40)
#define QO_SRC   (QL + 0x44)
#define QO_SSIZE (QL + 0x48)
#define QO_DST   (QL + 0x4c)
#define QO_DSIZE (QL + 0x50)
#define QO_DEPTH (QL + 0x54)
#define SRC_DSP  1                  /* the DSP642 input: what the car's dev-videoctrl passes for its input 1 (logged from naaroute set; input 0 = 0) */
static struct { int bound, on; int p[10]; uint32_t dst, size, src, ssize, fl; } vcap;   /* p: flags, source, input w h, crop x1 y1 x2 y2, output w h */
static void vcap_commit(void)               /* caller holds comp_mx */
{
    const Lay *L = &comm[VIDEO_LAYER]; const int *p = vcap.p; uint32_t dst = 0, size = 0, src = 0, ssize = 0, fl = 0;
    if (!Q.mode_set) return;
    if (Q.nlayers > VIDEO_LAYER && vcap.bound && L->en && p[8] > 0 && p[9] > 0) {
        dst = (uint16_t)L->dx1 | (uint32_t)(uint16_t)L->dy1 << 16; size = (uint16_t)p[8] | (uint32_t)(uint16_t)p[9] << 16;
    }
    if (vcap.on && p[1] == SRC_DSP && p[6] > p[4] && p[7] > p[5]) {     /* the other source, the analogue inputs, has no signal here */
        src = (uint16_t)p[4] | (uint32_t)(uint16_t)p[5] << 16; ssize = (uint16_t)(p[6] - p[4] + 1) | (uint32_t)(uint16_t)(p[7] - p[5] + 1) << 16;
        fl = (uint32_t)(p[0] & 7) << 1;
    }
    if (dst == vcap.dst && size == vcap.size && src == vcap.src && ssize == vcap.ssize && fl == vcap.fl) return;
    vcap.dst = dst; vcap.size = size; vcap.src = src; vcap.ssize = ssize; vcap.fl = fl;
    wr(QO_DEPTH, VIDEO_LAYER); wr(QO_DST, dst); wr(QO_DSIZE, size); wr(QO_SRC, src); wr(QO_SSIZE, ssize); wr(QO_CTRL, (rd(QO_CTRL) & 1) | fl);
    LOG("video layer: %d,%d %dx%d of %d,%d %dx%d flags %x", (int)(dst & 0xffff), (int)(dst >> 16), (int)(size & 0xffff), (int)(size >> 16),
        (int)(src & 0xffff), (int)(src >> 16), (int)(ssize & 0xffff), (int)(ssize >> 16), fl >> 1);
}
static int v_init(disp_adapter_t *a, char *opts) { LOG("vcap_init"); return 1; }
static void v_fini(disp_adapter_t *a) { }
static int v_set_props(disp_adapter_t *a, int idx, const int *p)
{
    if (idx) return -1;
    if (memcmp(vcap.p, p, sizeof vcap.p))
        LOGC("vcap_set_props flags=%x src=%d in=%dx%d crop=%d,%d,%d,%d out=%dx%d", p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9]);
    pthread_mutex_lock(&comp_mx); memcpy(vcap.p, p, sizeof vcap.p); vcap_commit(); pthread_mutex_unlock(&comp_mx);
    return 0;
}
static int v_adjust(disp_adapter_t *a, int idx, const int *p) { return idx ? -1 : 0; }
static int v_bind(disp_adapter_t *a, int idx, int d, int l)
{
    LOGC("vcap_bind %d -> display %d layer %d", idx, d, l);
    if (idx || d || (l != -1 && l != VIDEO_LAYER)) return -1;
    pthread_mutex_lock(&comp_mx); vcap.bound = l == VIDEO_LAYER; vcap_commit(); pthread_mutex_unlock(&comp_mx);
    return 0;
}
static int v_enable(disp_adapter_t *a, int idx, int on)
{
    if (idx) return -1;
    if (vcap.on != !!on) LOGC("vcap_enable %d", on);
    pthread_mutex_lock(&comp_mx); vcap.on = !!on; vcap_commit(); pthread_mutex_unlock(&comp_mx);
    return 0;
}
static int v_wait(disp_adapter_t *a, int idx) { return 0; }

/* The Carmine's I2C master (modefuncs 140/144/148, carmine_i2c_read/write/writeread): on the car's bus, the ADV7180 video decoder at 0x40
 * that dev-videoctrl sets up.  Here a register file with the chip's identity (0x11) and no video lock (status 0x10 = 0). */
#define ADV_ADDR 0x40
static unsigned char adv[256] = { [0x11] = 0x1c };
static unsigned char adv_reg;
static int i2c_w(disp_adapter_t *a, int bus, int addr, const unsigned char *b, int n)
{
    int i;
    if ((addr & 0xfe) != ADV_ADDR || n < 1) { LOG("i2c write addr=%02x n=%d: nobody answers", addr, n); return -1; }
    adv_reg = b[0];
    for (i = 1; i < n; i++, adv_reg++) if (adv_reg != 0x10 && adv_reg != 0x11) adv[adv_reg] = b[i];
    return 0;
}
static int i2c_r(disp_adapter_t *a, int bus, int addr, unsigned char *b, int n)
{
    int i;
    if ((addr & 0xfe) != ADV_ADDR) { LOG("i2c read addr=%02x n=%d: nobody answers", addr, n); return -1; }
    for (i = 0; i < n; i++) b[i] = adv[adv_reg++];
    return 0;
}
static int i2c_wr(disp_adapter_t *a, int bus, int addr, const unsigned char *w, int wn, unsigned char *r, int rn)
{ return i2c_w(a, bus, addr, w, wn) ? -1 : i2c_r(a, bus, addr, r, rn); }

/* write the committed state of every layer to the host compositor and latch it (caller holds comp_mx) */
static void ql_commit(void)
{
    int i, n = 0; unsigned ord = 0;
    if (!Q.mode_set) return;
    for (i = 0; i < NLAY; i++) {
        const Lay *L = &comm[i]; const disp_surface_t *s = L->surf; uint32_t r = QL_LAYER(i);
        int x0, y0, w, h, sx, sy, f = s ? ql_fmt(s->pixel_format) : -1;
        if (!layer_ok(i) || !L->en || f < 0 || !layer_rect(L, &x0, &y0, &w, &h, &sx, &sy)) { wr(r + 0x00, 0); continue; }
        wr(r + 0x04, (uint32_t)f); wr(r + 0x08, s->offset); wr(r + 0x0C, s->stride);
        wr(r + 0x10, (uint32_t)sx | ((uint32_t)sy << 16)); wr(r + 0x14, (uint32_t)w | ((uint32_t)h << 16));
        wr(r + 0x18, (uint32_t)x0 | ((uint32_t)y0 << 16));
        wr(r + 0x1C, L->bmode); wr(r + 0x20, (uint32_t)L->m1 | ((uint32_t)L->m2 << 8));
        wr(r + 0x24, L->cmode); wr(r + 0x28, L->c0); wr(r + 0x2C, L->c1); wr(r + 0x30, L->cmask);
        wr(r + 0x00, 1); n++;
    }
    for (i = 0; i < Q.nlayers; i++) ord |= (unsigned)(zorder[i] & 7) << (4 * i);
    for (; i < NLAY; i++) ord |= (unsigned)i << (4 * i);
    wr(QL_ORDER, ord); wr(QL_COMMIT, 1); wr(QL_CTRL, 1); vcap_commit();
    { static int ln = -1; static unsigned lo; if (n != ln || ord != lo) { ln = n; lo = ord; LOG("compose(host): %d layers order=%08x", n, ord); } }
}
static void l_update_end(disp_adapter_t *a, int d, int l, int x)
{
    /* arg 3 is a layer MASK (bit i = gf layer i): the layermanager's update of layer 0 arrives as 1 (proven, M3b trace) */
    unsigned mask = (unsigned)l; int i;
    if (lay_logged) { lay_logged = 0; LOG("layer_update_end mask=%x x=%d", mask, x); } else LOGN(ne, "layer_update_end mask=%x x=%d", mask, x);
    pthread_mutex_lock(&comp_mx);
    for (i = 0; i < Q.nlayers; i++) if (mask & (1u << i)) comm[i] = pend[i];
    ql_commit();
    pthread_mutex_unlock(&comp_mx);
}
static void l_reset(disp_adapter_t *a, int d, int l) { LOG("layer_reset %d", l); if (layer_ok(l)) { memset(&pend[l], 0, sizeof pend[l]); } }
static int l_set_order(disp_adapter_t *a, int d, int *order, int n)
{
    int i, seen = 0, ok = 1; char b[160]; int k = 0;
    for (i = 0; i < 8 && order; i++) k += snprintf(b + k, sizeof b - k, "%d ", order[i]);
    LOG("layer_set_order n=%d order=%s", n, order ? b : "(null)");
    n = Q.nlayers;                                              /* the 4th libgf argument arrives as 0 (not a count): take Q.nlayers entries */
    if (!order) return 0;
    for (i = 0; i < n; i++) { if (order[i] < 0 || order[i] >= Q.nlayers || (seen & (1 << order[i]))) ok = 0; else seen |= 1 << order[i]; }
    if (!ok) return -1;
    pthread_mutex_lock(&comp_mx);
    for (i = 0; i < n; i++) zorder[i] = order[i];
    pthread_mutex_unlock(&comp_mx);
    return 0;
}

/* ---------------------------------------------------------------- memfuncs */
#define MAXFREE 1024
static struct { uint32_t off, size; } fl[MAXFREE];
static int nfl;
static pthread_mutex_t alloc_mx = PTHREAD_MUTEX_INITIALIZER;
static int mem_init(disp_adapter_t *a, char *opt)
{
    LOG("mem.init opt=%s", opt ? opt : "(null)");
    if (hw_map()) return -1;
    a->mm_ctx = &Q;
    Q.alloc_next = SURF_BASE;
    Q.alloc_limit = Q.vsize;
    LOG("surfaces below %u (layers=%d mainlayer=%d vsize=%u)", Q.alloc_limit, Q.nlayers, Q.mainlayer, Q.vsize);
    return 0;
}
static void mem_fini(disp_adapter_t *a) { LOG("mem.fini"); }
static int mem_reset(disp_adapter_t *a, disp_surface_t *s) { LOG("mem.reset"); Q.alloc_next = SURF_BASE; nfl = 0; return 0; }

/* VRAM allocator: first fit over a sorted list of free extents below alloc_next, else bump at alloc_next.  Freed surfaces go back
 * to the list (neighbours coalesced; an extent ending at alloc_next lowers it).  The former pure bump allocator never reused freed
 * space: HmiMain allocates and frees surfaces on every screen change (each gf surface create is an alloc pair, one freed at once), so
 * after a few screens (Navigation's start screen alone: ~9 MB of freed-but-lost space) VRAM ran out, libgf fell back to client-heap
 * surfaces that the host 2D and the texture byte-order handling do not cover, and the HMI drew yellow bars and slowed to a crawl
 * (proven, docs/research/emulator/m4-notes/hmi-fidelity.md). */
static uint32_t va_alloc(uint32_t size)
{
    int i; uint32_t off;
    for (i = 0; i < nfl; i++) if (fl[i].size >= size) {
        off = fl[i].off; fl[i].off += size; fl[i].size -= size;
        if (!fl[i].size) { memmove(&fl[i], &fl[i + 1], (nfl - i - 1) * sizeof fl[0]); nfl--; }
        return off;
    }
    off = Q.alloc_next;
    if (off + size > Q.alloc_limit) return 0;
    Q.alloc_next = off + size;
    return off;
}
static void va_free(uint32_t off, uint32_t size)
{
    int i = 0;
    while (i < nfl && fl[i].off < off) i++;
    if (i > 0 && fl[i - 1].off + fl[i - 1].size == off) { i--; fl[i].size += size; }
    else {
        if (nfl == MAXFREE) { LOG("free list full: %u bytes at %u lost", size, off); return; }
        memmove(&fl[i + 1], &fl[i], (nfl - i) * sizeof fl[0]); nfl++; fl[i].off = off; fl[i].size = size;
    }
    if (i + 1 < nfl && fl[i].off + fl[i].size == fl[i + 1].off) {
        fl[i].size += fl[i + 1].size; memmove(&fl[i + 1], &fl[i + 2], (nfl - i - 2) * sizeof fl[0]); nfl--;
    }
    if (fl[i].off + fl[i].size == Q.alloc_next) { Q.alloc_next = fl[i].off; nfl--; }   /* always the last extent */
}
static uint32_t surf_bytes(const disp_surface_t *s) { return (s->stride * (uint32_t)s->height + 4095) & ~4095u; }

static disp_surface_t *do_alloc(int w, int h, unsigned fmt, unsigned sflags, const char *who)
{
    int bytes = fmt_bytes(fmt), i; uint32_t pitch, size, off; disp_surface_t *s;
    if (bytes < 1 || bytes > 4 || w <= 0 || h <= 0) return 0;
    pitch = ((uint32_t)w * bytes + 127) & ~127u;
    size = (pitch * (uint32_t)h + 4095) & ~4095u;
    pthread_mutex_lock(&alloc_mx);
    off = va_alloc(size);
    pthread_mutex_unlock(&alloc_mx);
    if (!off) { LOG("%s: out of vram (%u bytes; top %u, limit %u, %d free extents)", who, size, Q.alloc_next, Q.alloc_limit, nfl); return 0; }
    s = calloc(1, sizeof *s);
    s->size = sizeof *s; s->pixel_format = fmt; s->offset = off; s->vidptr = Q.vram + off; s->paddr = Q.vbase + off;
    s->stride = pitch; s->width = w; s->height = h;
    s->flags = (sflags & DISP_SURFACE_CAPS_MASK) | DISP_SURFACE_DISPLAYABLE | DISP_SURFACE_CPU_LINEAR_READABLE |
               DISP_SURFACE_CPU_LINEAR_WRITEABLE | DISP_SURFACE_2D_READABLE | DISP_SURFACE_2D_TARGETABLE |
               DISP_SURFACE_NON_CACHEABLE | DISP_SURFACE_PHYS_CONTIG;
    for (i = 0; i < MAXSURF; i++) if (!Q.surfs[i]) { Q.surfs[i] = s; break; }
    LOG("%s: %dx%d fmt=%08x sflags=%x -> off=%u pitch=%u size=%u surf=%p top=%u", who, w, h, fmt, sflags, off, pitch, size, (void *)s, Q.alloc_next);
    return s;
}
static disp_surface_t *mem_alloc(disp_adapter_t *a, int w, int h, unsigned fmt, unsigned sflags, unsigned hint)
{ return do_alloc(w, h, fmt, sflags, "alloc_surface"); }
static int mem_free(disp_adapter_t *a, disp_surface_t *s)
{
    int i; LOG("free_surface %p", (void *)s);
    if (!s) return 0;
    for (i = 0; i < MAXSURF; i++) if (Q.surfs[i] == s) Q.surfs[i] = 0;
    for (i = 0; i < NLAY; i++) if (prev_surf[i] == s) prev_surf[i] = 0;
    if (s->vidptr == Q.vram + s->offset && s->offset >= SURF_BASE && s->offset < Q.alloc_limit) {   /* one of ours */
        pthread_mutex_lock(&alloc_mx); va_free(s->offset, surf_bytes(s)); pthread_mutex_unlock(&alloc_mx);
    }
    free(s); return 0;
}
static unsigned long mem_avail(disp_adapter_t *a, unsigned sflags)
{
    unsigned long n = Q.alloc_limit - Q.alloc_next; int i;
    for (i = 0; i < nfl; i++) n += fl[i].size;
    return n;
}
/* 630SP2 alloc_layer_surface (recovered from carmine fn 0x14620 = memfuncs slot 28; args after the adapter):
 *   r5 = int cnt[nlayers]   (per layer: must be <= 1, 0 here)
 *   r6 = int layer[nlayers] (layer index; carmine rejects 7 - layer > 7)
 *   r7 = nlayers, s0 = format index (position in the layer's layer_query format list; carmine maps 0/1/4/6 -> pal8/rgb565/argb8888/..),
 *   s1 = must be <= 0 (carmine fails if > 0), s2 = width, s3 = height, s4 = sflags (carmine ORs in 1).
 * The older SDK header (dispno, w, h, sflags, hint, layer, fmt_idx, surf_idx) is wrong for this ABI. */
static disp_surface_t *mem_alloc_layer(disp_adapter_t *a, int *cnt, int *layer, int nl, int fmt_idx, int s1, int w, int h, unsigned sflags)
{
    /* fmt_idx is a DISP_LAYER_FORMAT_* value (proven from carmine fn 0x14620: 0 PAL8, 1 ARGB1555, 2 RGB565, 3 RGB888, 4 ARGB8888) */
    static const unsigned f[] = { DISP_SURFACE_FORMAT_PAL8, DISP_SURFACE_FORMAT_ARGB1555, DISP_SURFACE_FORMAT_RGB565,
                                  DISP_SURFACE_FORMAT_RGB888, DISP_SURFACE_FORMAT_ARGB8888 };
    LOG("alloc_layer_surface nl=%d layer0=%d cnt0=%d fmt_idx=%d s1=%d %dx%d sflags=%x", nl, nl > 0 && layer ? layer[0] : -1, nl > 0 && cnt ? cnt[0] : -1, fmt_idx, s1, w, h, sflags);
    if (nl < 1 || fmt_idx < 0 || fmt_idx > 4 || s1 > 0) return 0;
    if (layer && !layer_ok(layer[0])) return 0;
    return do_alloc(w, h, f[fmt_idx], sflags | 1, "alloc_layer_surface");
}
/* new in 630SP2: describe the physical apertures clients/io-display may map (40-byte records, like carmine) */
static int mem_query_apertures(disp_adapter_t *a, void *out)
{
    uint32_t *r = out; memset(r, 0, 40);
    r[0] = Q.vbase; r[1] = 0; r[2] = Q.vsize; r[4] = 1;
    LOG("query_apertures -> 1 (base=%x size=%x)", Q.vbase, Q.vsize);
    return 1;
}
static int mem_query_surface(disp_adapter_t *a, disp_surface_t *s, uint32_t *out)
{
    out[0] = 0; out[1] = s->offset;               /* aperture index, offset inside it */
    LOGN(nq, "query_surface %p -> ap0 off=%u", (void *)s, s->offset);
    return 0;
}
static int mem_get_alloc_info(disp_adapter_t *a, int w, int h, unsigned fmt, unsigned sflags, unsigned hint, uint32_t *out)
{
    int bytes = fmt_bytes(fmt); uint32_t pitch = ((uint32_t)w * bytes + 31) & ~31u;
    LOG("get_alloc_info %dx%d fmt=%08x sflags=%x hint=%x", w, h, fmt, sflags, hint);
    out[0] = 32; out[1] = 1; out[2] = pitch; out[3] = (uint32_t)-1; out[4] = 32; out[5] = 0x300; out[6] = 0; out[7] = 0x10000 | (sflags & 0xffffff);
    return 0;
}
static int mem_get_alloc_layer_info(disp_adapter_t *a) { LOG("get_alloc_layer_info"); return -1; }

/* ---------------------------------------------------------------- miscfuncs */
extern int ffb_get_corefuncs(disp_adapter_t *, unsigned, void *, int);
extern int ffb_get_contextfuncs(disp_adapter_t *, void *, int);
extern int ffb_get_2d_caps(disp_adapter_t *, disp_surface_t *, void *);

static int x_init(disp_adapter_t *a, char *opt) { LOG("misc.init (draw_init) opt=%s", opt ? opt : "(null)"); return hw_map(); }
static void x_fini(disp_adapter_t *a) { LOG("misc.fini"); }
/* ---- slot tracing wrappers over libffb's corefuncs (30 slots) and contextfuncs (24 slots).  Every call is logged (first
 * TRACE_MAX calls per slot) with its first 8 argument words, then forwarded with 12 words (the callee ignores extras). */
#define TRACE_MAX 12
typedef int (*anyfn)(int, int, int, int, int, int, int, int, int, int, int, int);
static anyfn core_orig[32], ctx_orig[32];
static int core_dump = 0, cx_dump = 0;
/* TEXTURE BYTE ORDER (root cause of the "A,B,G,R" surfaces, proven by VRAM dumps + the blit trace of an HmiMain run, see
 * docs/research/emulator/m4-notes/menu-composition.md): HmiMain creates its image surfaces with sflags 0x02000000 (every one of its 32 bpp image
 * surfaces carries it; layer surfaces and the m3c test surfaces do not) and fills them by CPU in memory order A,B,G,R (word 0xRRGGBBAA).
 * Everything libgf/libffb draws is a word 0xAARRGGBB (bytes B,G,R,A): gf_context_set_fgcolor(0xAARRGGBB) stores the word unchanged and
 * libffb supports only that layout (get_corefuncs_sw(RGBA8888) fails).  On the car the Carmine 2D engine reads such texture-flagged
 * surfaces in the RGBA layout (inferred; its colour-register code rotates the word by 8).  Here the blit wrappers convert a
 * texture-flagged 32 bpp source (and destination) to the libffb layout for the duration of the call and back afterwards (rotate by
 * 8 on the touched rectangle), so libffb sees consistent ARGB words and non-texture surfaces (layers) always hold plain ARGB words:
 * the compositor needs no special case. */
static const unsigned core_iscore = 1, cx_iscore = 0;
static int tex_slot(int core, int i) { return core ? (i == 9 || i == 10 || i == 14) : (i == 3 || i == 9); }
static const unsigned core_fix = (1u << 9) | (1u << 10) | (1u << 14);   /* corefuncs: blit1, blit2, scaled_blit (libffb 0x7160/0x7540/0x77a0) */
static const unsigned cx_fix = (1u << 3) | (1u << 9);                    /* contextfuncs: ffb_ctx_blit (0x3e80), ffb_ctx_scaled_blit (0x4be0) */
static int core_cnt[32], ctx_cnt[32];
/* HOST-SURFACE BLIT FIX (root cause of the M3b "blit from a host surface writes nothing" gap, proven by this trace):
 * when our alloc_surface fails (VRAM full) libgf falls back to client-heap memory and hands the driver a surface struct with
 * size=0, vidptr=<client heap>, flags=0x10000 ("driver is not the owner") -- WITHOUT the CPU-linear bits.  libffb's blit
 * (ffb_core_blit2 @0x7540: `if (!(src->flags & 2) || (dst->flags & 4)==0) goto generic`; the fast path is a plain CPU copy)
 * takes its slow generic path for such a surface, which does nothing here.  (gf_surface_attach'ed client memory carries
 * flags 0x10006 and works.)  The surface IS directly CPU accessible (vidptr is valid in the calling process: core and context
 * funcs run in the client), so the blit-family slots mark src and dst CPU-linear readable/writeable for the duration of the call. */
static inline unsigned rol8(unsigned v) { return (v << 8) | (v >> 24); }
static inline unsigned ror8(unsigned v) { return (v >> 8) | (v << 24); }
#define CTX_MARK 0x10000000u
#define SURF_TEXTURE 0x02000000u    /* disp_surface_t.flags bit set by libgf for the sflags HmiMain passes when it creates its image surfaces */
/* convert (dir 0: memory A,B,G,R word 0xRRGGBBAA -> libffb ARGB word 0xAARRGGBB; dir 1 back) a rectangle of a 32 bpp surface struct */
static void swz_rect(unsigned *sf, int x0, int y0, int w, int h, int dir)
{
    unsigned char *vid = (unsigned char *)sf[3]; unsigned stride = sf[6]; int sw = (int)sf[8], sh = (int)sf[9], x, y;
    if (x0 < 0) { w += x0; x0 = 0; } if (y0 < 0) { h += y0; y0 = 0; }
    if (x0 + w > sw) w = sw - x0; if (y0 + h > sh) h = sh - y0;
    for (y = 0; y < h; y++) { unsigned *p = (unsigned *)(vid + (size_t)(y0 + y) * stride) + x0; for (x = 0; x < w; x++) p[x] = dir ? rol8(p[x]) : ror8(p[x]); }
}
#define SF_CPU_RW 0x6u
static unsigned fix_surf(void *p, unsigned *old)
{
    unsigned *w = p; *old = 0;
    if ((unsigned)p < 0x1000 || ((unsigned)p & 3)) return 0;
    if (w[3] && (w[7] & SF_CPU_RW) != SF_CPU_RW) { *old = w[7]; w[7] |= SF_CPU_RW; return 1; }   /* vidptr@12, flags@28 */
    return 0;
}

/* ---- alpha-lane model.  libffb's alpha lane in blend mode is not Carmine's (proven, gfalpha GFB/GFM: the "1-M1" destination factor is
 * applied to the SOURCE alpha instead of the destination alpha, so a transparent source pixel punches alpha 0 holes into opaque
 * content).  HmiMain composes translucent objects in two passes: planemask 0xff000000 (alpha lane only) with mode ..602, then planemask
 * 0x00ffffff (colour lanes only) with mode ..102 -- planemask SET bits are the WRITABLE lanes (the only reading under which the pair is
 * the standard "over" operator).  libffb's colour math is right but its planemask is inverted in blend mode (set bits protect), and its
 * alpha math is wrong, so the alpha-only pass is computed here and the colour-only pass runs in libffb with the mask inverted. */
static unsigned alpha_fac(unsigned k, int src, unsigned m1, unsigned m2)       /* alpha-lane blend factor 0..255 */
{
    switch (k & 15) {
    case 0: case 9: case 11: case 12: case 14: return 0;
    case 1: return m1;
    case 2: return 255 - m1;
    case 3: return src ? 255 - m2 : 255 - m1;                                   /* 1mD (src factor) uses M2, 1mS (dst factor) uses M1 */
    case 4: return m2;
    case 5: return src ? m2 : m1;
    case 8: return 255 - m2;
    default: return 255;                                                        /* 6, 7, 10, 13, 15 */
    }
}
static void ctx_clip(const unsigned *pc, const unsigned *ds, int *x1, int *y1, int *x2, int *y2)
{
    *x1 = 0; *y1 = 0; *x2 = (int)ds[8] - 1; *y2 = (int)ds[9] - 1;
    if (pc[61] & 4) { if ((int)pc[65] > *x1) *x1 = (int)pc[65]; if ((int)pc[66] > *y1) *y1 = (int)pc[66]; if ((int)pc[67] < *x2) *x2 = (int)pc[67]; if ((int)pc[68] < *y2) *y2 = (int)pc[68]; }
}
/* alpha-only pass for a w x h area at (dx,dy) of surface ds; src alpha from a source surface (ss, at sx,sy) or a constant */
static void alpha_pass(const unsigned *pc, unsigned *ss, int sx, int sy, unsigned *ds, int dx, int dy, int w, int h, unsigned constA)
{
    unsigned mode = pc[16], m1g = pc[17] & 255, m2g = (pc[17] >> 8) & 255; int cx1, cy1, cx2, cy2, x, y, a8 = ss && ss[1] == DISP_SURFACE_FORMAT_BYTES;
    ctx_clip(pc, ds, &cx1, &cy1, &cx2, &cy2);
    for (y = 0; y < h; y++) {
        int yy = dy + y; unsigned *dp; const unsigned *sp;
        if (yy < cy1 || yy > cy2) continue;
        dp = (unsigned *)((unsigned char *)ds[3] + (size_t)yy * ds[6]);
        sp = ss ? (const unsigned *)((unsigned char *)ss[3] + (size_t)(sy + y) * ss[6]) : 0;
        for (x = 0; x < w; x++) {
            int xx = dx + x; unsigned sA, dA, m1, m2, v;
            if (xx < cx1 || xx > cx2) continue;
            if (sp && (sx + x >= (int)ss[8] || sy + y >= (int)ss[9])) continue;
            sA = sp ? (a8 ? ((unsigned)((const unsigned char *)sp)[sx + x] * constA + 127) / 255 : sp[sx + x] >> 24) : constA; dA = dp[xx] >> 24;
            switch (mode & 0x00ff0000u) { case 0x00010000u: m1 = sA; break; case 0x00020000u: m1 = dA; break; default: m1 = m1g; break; }
            switch (mode & 0x0f000000u) { case 0x01000000u: m2 = sA; break; case 0x02000000u: m2 = dA; break; default: m2 = m2g; break; }
            v = (sA * alpha_fac((mode >> 8) & 15, 1, m1, m2) + dA * alpha_fac(mode & 15, 0, m1, m2) + 127) / 255; if (v > 255) v = 255;
            dp[xx] = (dp[xx] & 0x00ffffffu) | (v << 24);
        }
    }
}

/* Rectangle fill whose M1 comes from an alpha MAP (mode bit 0x80000; HmiMain draws all its text this way: fill rect with fg colour,
 * map = glyph atlas).  libffb implements the map for the colour lanes (text renders), but its alpha lane is wrong as above.  Done in two
 * libffb calls: (1) colour lanes only (libffb planemask: set bits protect -> protect alpha); (2) the alpha lane computed by libffb's
 * COLOUR math: the destination rectangle and the fg colour are rotated left by 8 so alpha sits in the lowest (blue) lane, all other
 * lanes are protected, the rectangle is rotated back.  Valid for modes whose blend factors are the same for every lane (the case for
 * HmiMain's 0x80102).  Planemask pairs (0xff000000 = alpha pass, 0x00ffffff = colour pass) are split the same way. */
static int map_fill(anyfn fn, int a, int b, int c, int d, int e, int f, int g, int h, int i2, int j, int k, int l)
{
    unsigned *pc = (unsigned *)a, *ds = (unsigned *)pc[22]; unsigned sfl = pc[4], sfg = pc[5], spm = pc[25]; int r = 0;
    int do_col = !((sfl & 0x2000) && spm == 0xff000000u), do_alpha = !((sfl & 0x2000) && spm == 0x00ffffffu);
    if (do_col) { pc[4] = sfl | 0x2000; pc[25] = (sfl & 0x2000) ? ~spm : 0xff000000u; r = fn(a, b, c, d, e, f, g, h, i2, j, k, l); }
    if (do_alpha) {
        swz_rect(ds, b, c, d - b + 1, e - c + 1, 1);
        pc[4] = sfl | 0x2000; pc[5] = rol8(sfg); pc[25] = 0xffffff00u; r = fn(a, b, c, d, e, f, g, h, i2, j, k, l);
        swz_rect(ds, b, c, d - b + 1, e - c + 1, 0);
    }
    pc[4] = sfl; pc[5] = sfg; pc[25] = spm;
    return r;
}
/* ---- host 2D copy (QEMU SM501_QLAYERS 2D banks).  The core/context funcs run in the CLIENT process (HmiMain, Doom, ...), which
 * never ran our init, so the register window is mapped lazily here.  A surface is usable when its physical address lies in VRAM. */
#define QV_BASE 0x10000000u
#define QV_SIZE 0x02000000u
#define SF_LAYER 0x01000000u        /* sflags bit libgf passes for layer surfaces (alloc_layer_surface), kept in disp_surface_t.flags */
#define SF_NOT_OWNER 0x00010000u    /* DISP_SURFACE_DRIVER_NOT_OWNER: attached client memory, host fallback */
static volatile uint32_t *q2w;
static int q2_map(void)
{
    if (!q2w) {
        void *p = mmap(0, QL_WINDOW, PROT_READ | PROT_WRITE | PROT_NOCACHE, MAP_SHARED | MAP_PHYS, NOFD, (Q.rbase ? Q.rbase : 0x13e00000u) + QL);
        if (p == MAP_FAILED) return -1;
        if (((volatile uint32_t *)p)[0] != QL_ID_VALUE) { munmap(p, QL_WINDOW); return -1; }
        q2w = p;
    }
    return 0;
}
static int surf_vram(const unsigned *sf, uint32_t *off)
{
    uint32_t pa = sf[4];
    if (sf[5] || pa < QV_BASE || pa >= QV_BASE + QV_SIZE) return 0;
    *off = pa - QV_BASE; return 1;
}
/* rectangle copy src(sx,sy) -> dst(dx,dy), w x h, conv 0 none / 1 word ror 8 / 2 word rol 8; 0 = done, -1 = caller must do it */
static int host_copy(const unsigned *ss, int sx, int sy, const unsigned *ds, int dx, int dy, int w, int h, int conv)
{
    uint32_t so, dof, n; int b = fmt_bytes(ss[1]); volatile uint32_t *r;
    if (ss[1] != ds[1] || (b != 1 && b != 2 && b != 4) || (conv && b != 4)) return -1;
    if (!surf_vram(ss, &so) || !surf_vram(ds, &dof)) return -1;
    if (w <= 0 || h <= 0) return 0;
    if (sx < 0 || sy < 0 || dx < 0 || dy < 0 || sx + w > (int)ss[8] || sy + h > (int)ss[9] || dx + w > (int)ds[8] || dy + h > (int)ds[9]) return -1;
    if (q2_map()) return -1;
    n = q2w[Q2_ALLOC / 4];
    if (n >= 64) return -1;
    r = q2w + Q2_BANK(n) / 4;
    r[0] = so + (uint32_t)sy * ss[6] + (uint32_t)sx * b; r[1] = ss[6];
    r[2] = dof + (uint32_t)dy * ds[6] + (uint32_t)dx * b; r[3] = ds[6];
    r[4] = (uint32_t)w | ((uint32_t)h << 16); r[5] = (uint32_t)(b - 1) | ((uint32_t)conv << 8);
    r[6] = 1;                                                    /* GO: executes and frees the bank */
    return r[6] ? -1 : 0;
}
/* pixel layout of a 32 bpp surface pair for a plain copy: texture surfaces (HmiMain images, sflags 0x02000000) hold the Carmine word
 * 0xRRGGBBAA, layer surfaces hold libffb's 0xAARRGGBB.  A driver-allocated image surface WITHOUT the texture flag (Doom's canvases,
 * gf_surface_create flags 8; HmiMain has none) is CPU-written in the Carmine layout too, which shows when it is copied into a layer
 * (the car displays it verbatim: Doom's RGBA words, PROVEN-HW); copies between such surfaces and anything but a layer stay verbatim
 * (the m3c tests, attached client memory).  Returns the conversion for host_copy. */
static int copy_conv(const unsigned *ss, const unsigned *ds)
{
    int ts, td;
    if (ss[1] != DISP_SURFACE_FORMAT_ARGB8888 || ds[1] != DISP_SURFACE_FORMAT_ARGB8888) return 0;
    ts = (ss[7] & SURF_TEXTURE) != 0; td = (ds[7] & SURF_TEXTURE) != 0;
    if (ts != td) return ts ? 1 : 2;
    if (!ts && !(ss[7] & (SF_NOT_OWNER | SF_LAYER)) && (ds[7] & SF_LAYER)) return 1;
    return 0;
}
#define CTX_PLAIN(pc) (((pc)[4] & 0xffff27ffu) == 0)    /* libffb ffb_ctx_blit: no ctx effect bits -> plain copy through corefuncs blit */
/* HmiMain's two-pass translucent blit (ctx flags blend 0x8 + planemask 0x2000; planemask 0xff000000 = alpha pass, 0x00ffffff = colour
 * pass, see the alpha-lane comment above) of a 32 bpp VRAM source into a 32 bpp VRAM destination, done by the host: op 2 (ALPHA) is
 * alpha_pass() below, op 1 (BLEND) is libffb's per-pixel path (ffb_process_pixel) for the colour lanes with the alpha lane kept.
 * ss = 0: the translucent solid fill (every source pixel = the foreground colour), which the HMI draws over the whole screen, twice per
 * frame, to dim it under a pop-up: 0.6 s per frame in software, slower than the messages that ask for the next one.
 * The rectangle is clipped like alpha_pass (ctx clip, source size).  0 = done, -1 = caller does it in software. */
static int host_blend(const unsigned *pc, const unsigned *ss, int sx, int sy, const unsigned *ds, int dx, int dy, int w, int h, int op)
{
    uint32_t so = 0, dof, n; int cx1, cy1, cx2, cy2, x0 = 0, y0 = 0, x1 = w, y1 = h; volatile uint32_t *r;
    if (ds[1] != DISP_SURFACE_FORMAT_ARGB8888 || !surf_vram(ds, &dof) || (ss && (ss[1] != DISP_SURFACE_FORMAT_ARGB8888 || !surf_vram(ss, &so)))) return -1;
    ctx_clip(pc, ds, &cx1, &cy1, &cx2, &cy2);
    if (x0 < cx1 - dx) x0 = cx1 - dx; if (x1 > cx2 - dx + 1) x1 = cx2 - dx + 1; if (ss && x1 > (int)ss[8] - sx) x1 = (int)ss[8] - sx;
    if (y0 < cy1 - dy) y0 = cy1 - dy; if (y1 > cy2 - dy + 1) y1 = cy2 - dy + 1; if (ss && y1 > (int)ss[9] - sy) y1 = (int)ss[9] - sy;
    if (x0 < -sx) x0 = -sx; if (y0 < -sy) y0 = -sy;
    if (x1 <= x0 || y1 <= y0) return 0;
    if (q2_map()) return -1;
    n = q2w[Q2_ALLOC / 4];
    if (n >= 64) return -1;
    r = q2w + Q2_BANK(n) / 4;
    if (ss) { r[0] = so + (uint32_t)(sy + y0) * ss[6] + (uint32_t)(sx + x0) * 4; r[1] = ss[6]; } else { r[0] = 0; r[1] = 0; r[11] = pc[5]; }
    r[2] = dof + (uint32_t)(dy + y0) * ds[6] + (uint32_t)(dx + x0) * 4; r[3] = ds[6];
    r[4] = (uint32_t)(x1 - x0) | ((uint32_t)(y1 - y0) << 16);
    r[5] = 3u | (ss && (ss[7] & SURF_TEXTURE) ? 1u << 8 : 0) | ((ds[7] & SURF_TEXTURE) ? 1u << 10 : 0) | ((uint32_t)(ss ? op : op + 4) << 12);
    r[7] = pc[16];
    if (op == 2) { r[8] = pc[17] & 255; r[9] = (pc[17] >> 8) & 255; }   /* the constants exactly as alpha_pass() reads them */
    else { r[8] = pc[17]; r[9] = pc[18]; r[10] = 0xff000000u; }        /* libffb: M1 = ctx word 17, M2 = word 18; keep the alpha lane */
    r[6] = 1;
    return r[6] ? -1 : 0;
}
/* HmiMain's text: rectangle fill with the foreground colour through an alpha map (mode 0x80102, map = glyph atlas, ctx word 21;
 * map origin = ctx words 19/20, tiled) -- what map_fill() below does with two libffb calls, done by the host.
 * Mode 0xc0102 (the map scaled by the constant M1: text during a fade, ~50 fills per animation frame, no planemask) never went
 * through map_fill(): it is a single plain libffb call, alpha lane included, and the host reproduces exactly that call.  keep = lanes left
 * untouched (map_fill's planemask split).  Rectangles whose top/left edge the clip would move are left to software (libffb starts the
 * map at the clipped corner).  0 = done, -1 = caller does it in software. */
static int host_fillmap(const unsigned *pc, int x1, int y1, int x2, int y2, unsigned keep)
{
    const unsigned *ds = (const unsigned *)pc[22], *ms = (const unsigned *)pc[21];
    uint32_t dof, mo, n; int cx1, cy1, cx2, cy2; volatile uint32_t *r;
    if ((unsigned)ms < 0x1000 || ((unsigned)ms & 3) || ms[1] != DISP_SURFACE_FORMAT_BYTES || !surf_vram(ms, &mo) || !surf_vram(ds, &dof)) return -1;
    if (pc[19] >= ms[8] || pc[20] >= ms[9]) return -1;
    ctx_clip(pc, ds, &cx1, &cy1, &cx2, &cy2);
    if (x1 < cx1 || y1 < cy1) return -1;
    if (x2 > cx2) x2 = cx2; if (y2 > cy2) y2 = cy2;
    if (x2 < x1 || y2 < y1) return 0;
    if (q2_map()) return -1;
    n = q2w[Q2_ALLOC / 4];
    if (n >= 64) return -1;
    r = q2w + Q2_BANK(n) / 4;
    r[0] = mo; r[1] = ms[6];
    r[2] = dof + (uint32_t)y1 * ds[6] + (uint32_t)x1 * 4; r[3] = ds[6];
    r[4] = (uint32_t)(x2 - x1 + 1) | ((uint32_t)(y2 - y1 + 1) << 16);
    r[5] = 3u | ((ds[7] & SURF_TEXTURE) ? 1u << 10 : 0) | (3u << 12);
    r[7] = pc[16]; r[8] = pc[17]; r[10] = keep; r[11] = pc[5];
    r[12] = pc[19] | (pc[20] << 16); r[13] = ms[8] | (ms[9] << 16);
    r[6] = 1;
    return r[6] ? -1 : 0;
}
/* Solid rectangle (corefuncs slot 4 = libffb ffb_draw_solid_rect_32(ctx, colour, x1, y1, x2, y2), inclusive corners, no clip, no
 * rop: a plain store of the colour word; the HMI clears its 400x480 panes with it on every animation frame) done by the host.  As in
 * libffb: only a CPU-writeable surface (flag 4) without the byte-swap flag (0x1000), and the draw hook ctx[3][0] is called first.
 * 0 = done, -1 = caller does it in software. */
static int host_fill(const unsigned *pc, unsigned colour, int x1, int y1, int x2, int y2)
{
    const unsigned *ds = (const unsigned *)pc[22]; uint32_t dof, n; volatile uint32_t *r;
    if ((unsigned)ds < 0x1000 || ((unsigned)ds & 3) || fmt_bytes(ds[1]) != 4 || (ds[7] & 0x1004u) != 4 || !surf_vram(ds, &dof)) return -1;
    if (x1 < 0 || y1 < 0 || x2 < x1 || y2 < y1 || x2 >= (int)ds[8] || y2 >= (int)ds[9] || pc[3] < 0x1000 || (pc[3] & 3)) return -1;
    if (q2_map()) return -1;
    n = q2w[Q2_ALLOC / 4];
    if (n >= 64) return -1;
    r = q2w + Q2_BANK(n) / 4;
    r[2] = dof + (uint32_t)y1 * ds[6] + (uint32_t)x1 * 4; r[3] = ds[6];
    r[4] = (uint32_t)(x2 - x1 + 1) | ((uint32_t)(y2 - y1 + 1) << 16); r[5] = 3u | (4u << 12); r[11] = colour;
    r[6] = 1;
    if (r[6]) return -1;
    ((void (*)(void *))((void **)pc[3])[0])((void *)pc);
    return 0;
}
#define CTX_HOSTFX(pc) (((pc)[4] & ~(0x2000u | 0x4000u | 0x8u)) == 0 && (pc)[11] == 0x00cc0000u)   /* only blend/planemask, rop copy */

#define WRAP(kind, tab, cnt, i) \
static int kind##_w##i(int a, int b, int c, int d, int e, int f, int g, int h, int i2, int j, int k, int l) \
{ int fx = (kind##_fix >> i) & 1, r, alpha_inv = 0; unsigned o1 = 0, o2 = 0, f1 = 0, f2 = 0; \
  unsigned *pc = (unsigned *)a, *ss = (unsigned *)b, *ds = (unsigned *)c; uint32_t vo; int tex = 0, tsrc = 0, tdst = 0, rx = 0, ry = 0, rw = 1 << 20, rh = 1 << 20, qx = 0, qy = 0; \
  if (cnt[i]++ < TRACE_MAX * 8) { LOG(#kind " slot %d: %x %x %x %x %x %x %x %x", i, a, b, c, d, e, f, g, h); \
    if (kind##_dump && (i == 10 || i == 21) && (unsigned)b > 0x1000) dumpw("   src-struct", (void *)b, 24); } \
  if (kind##_iscore == 1 && i == 4 && (unsigned)a >= 0x1000 && !((unsigned)a & 3) && pc[0] == 0xe8 && host_fill(pc, (unsigned)b, c, d, e, f) == 0) return 0; \
  if (kind##_iscore == 1 && i == 10 && (unsigned)a >= 0x1000 && !((unsigned)a & 3) && pc[0] == 0xe8 && \
      (unsigned)b >= 0x1000 && !((unsigned)b & 3) && (unsigned)c >= 0x1000 && !((unsigned)c & 3) && \
      host_copy(ss, d, e, ds, f, g, h, i2, (pc[4] & CTX_MARK) ? 0 : copy_conv(ss, ds)) == 0) return 0; \
  if (kind##_iscore == 0 && i == 3 && (unsigned)a >= 0x1000 && !((unsigned)a & 3) && pc[0] == 0xe8 && (pc[4] & 0x2008) == 0x2008 && \
      CTX_HOSTFX(pc) && (pc[25] == 0xff000000u || pc[25] == 0x00ffffffu) && \
      (unsigned)b >= 0x1000 && !((unsigned)b & 3) && (unsigned)c >= 0x1000 && !((unsigned)c & 3) && b != c && \
      host_blend(pc, ss, d, e, ds, f, g, h, i2, pc[25] == 0xff000000u ? 2 : 1) == 0) return 0; \
  if (fx) { f1 = fix_surf((void *)b, &o1); f2 = fix_surf((void *)c, &o2); } \
  if (fx && tex_slot(kind##_iscore, i) && (unsigned)a >= 0x1000 && !((unsigned)a & 3) && pc[0] == 0xe8 && !(pc[4] & CTX_MARK) && \
      (unsigned)b >= 0x1000 && !((unsigned)b & 3) && (unsigned)c >= 0x1000 && !((unsigned)c & 3) && b != c && \
      ss[1] == DISP_SURFACE_FORMAT_ARGB8888 && ds[1] == DISP_SURFACE_FORMAT_ARGB8888 && ss[3] && ds[3] && \
      !(kind##_iscore == 0 && i == 3 && CTX_PLAIN(pc) && surf_vram(ss, &vo) && surf_vram(ds, &vo))) { \
    tsrc = (ss[7] & SURF_TEXTURE) != 0; tdst = (ds[7] & SURF_TEXTURE) != 0; \
    if ((kind##_iscore == 0 && i == 3) || (kind##_iscore == 1 && i == 10)) { rx = d; ry = e; rw = h; rh = i2; qx = f; qy = g; } else { qx = 0; qy = 0; } \
    if (tsrc || tdst) { tex = 1; pc[4] |= CTX_MARK; if (tsrc) swz_rect(ss, rx, ry, rw, rh, 0); if (tdst) swz_rect(ds, qx, qy, rw, rh, 0); } } \
  if (kind##_iscore == 0 && i == 2 && (unsigned)a >= 0x1000 && !((unsigned)a & 3) && pc[0] == 0xe8 && (pc[4] & 0x2008) == 8 && pc[16] == 0xc0102u && CTX_HOSTFX(pc) && \
      pc[22] >= 0x1000 && !(pc[22] & 3) && ((unsigned *)pc[22])[1] == DISP_SURFACE_FORMAT_ARGB8888 && !(((unsigned *)pc[22])[7] & SURF_TEXTURE) && \
      host_fillmap(pc, b, c, d, e, 0) == 0) return 0; \
  if (kind##_iscore == 0 && i == 2 && (unsigned)a >= 0x1000 && !((unsigned)a & 3) && pc[0] == 0xe8 && (pc[4] & 8) && (pc[16] & 0x000f0000u) == 0x00080000u && pc[22] && \
      ((unsigned *)pc[22])[1] == DISP_SURFACE_FORMAT_ARGB8888 && ((unsigned *)pc[22])[3] && (!(pc[4] & 0x2000) || pc[25] == 0xff000000u || pc[25] == 0x00ffffffu)) { \
    if (pc[16] == 0x80102u && CTX_HOSTFX(pc) && \
        host_fillmap(pc, b, c, d, e, !(pc[4] & 0x2000) ? 0 : pc[25] == 0xff000000u ? 0x00ffffffu : 0xff000000u) == 0) { \
      if (f1) ((unsigned *)b)[7] = o1; if (f2) ((unsigned *)c)[7] = o2; \
      return 0; } \
    r = map_fill(tab[i], a, b, c, d, e, f, g, h, i2, j, k, l); \
    if (f1) ((unsigned *)b)[7] = o1; if (f2) ((unsigned *)c)[7] = o2; \
    return r; } \
  if (kind##_iscore == 0 && (unsigned)a >= 0x1000 && !((unsigned)a & 3) && pc[0] == 0xe8 && (pc[4] & 0x2008) == 0x2008 && (pc[25] == 0xff000000u || pc[25] == 0x00ffffffu) && (i == 2 || i == 3)) { \
    unsigned *dsf = (unsigned *)pc[22]; \
    if ((unsigned)dsf >= 0x1000 && !((unsigned)dsf & 3) && dsf[1] == DISP_SURFACE_FORMAT_ARGB8888 && dsf[3]) { \
      if (i == 2 && CTX_HOSTFX(pc) && !(dsf[7] & SURF_TEXTURE) && host_blend(pc, 0, 0, 0, dsf, b, c, d - b + 1, e - c + 1, pc[25] == 0xff000000u ? 2 : 1) == 0) return 0; \
      if (pc[25] == 0xff000000u) { \
        if (i == 3 && (ss[1] == DISP_SURFACE_FORMAT_ARGB8888 || ss[1] == DISP_SURFACE_FORMAT_BYTES)) alpha_pass(pc, ss, d, e, (unsigned *)c, f, g, h, i2, pc[5] >> 24); \
        else if (i == 2) alpha_pass(pc, 0, 0, 0, dsf, b, c, d - b + 1, e - c + 1, pc[5] >> 24); \
        if (tex) { if (tsrc) swz_rect(ss, rx, ry, rw, rh, 1); if (tdst) swz_rect(ds, qx, qy, rw, rh, 1); pc[4] &= ~CTX_MARK; } \
        return 0; } \
      alpha_inv = 1; pc[25] = ~pc[25]; } } \
  r = tab[i](a, b, c, d, e, f, g, h, i2, j, k, l); \
  if (alpha_inv) pc[25] = ~pc[25]; \
  if (tex) { if (tsrc) swz_rect(ss, rx, ry, rw, rh, 1); if (tdst) swz_rect(ds, qx, qy, rw, rh, 1); pc[4] &= ~CTX_MARK; } \
  if (f1) ((unsigned *)b)[7] = o1; if (f2) ((unsigned *)c)[7] = o2; \
  return r; }
#define N32(M, k, t, c) M(k,t,c,0) M(k,t,c,1) M(k,t,c,2) M(k,t,c,3) M(k,t,c,4) M(k,t,c,5) M(k,t,c,6) M(k,t,c,7) M(k,t,c,8) M(k,t,c,9) M(k,t,c,10) \
    M(k,t,c,11) M(k,t,c,12) M(k,t,c,13) M(k,t,c,14) M(k,t,c,15) M(k,t,c,16) M(k,t,c,17) M(k,t,c,18) M(k,t,c,19) M(k,t,c,20) M(k,t,c,21) \
    M(k,t,c,22) M(k,t,c,23) M(k,t,c,24) M(k,t,c,25) M(k,t,c,26) M(k,t,c,27) M(k,t,c,28) M(k,t,c,29) M(k,t,c,30) M(k,t,c,31)
#define WRAPN(k, t, c, i) WRAP(k, t, c, i)
N32(WRAPN, core, core_orig, core_cnt)
N32(WRAPN, cx, ctx_orig, ctx_cnt)
static anyfn core_w[32] = { (anyfn)core_w0, (anyfn)core_w1, (anyfn)core_w2, (anyfn)core_w3, (anyfn)core_w4, (anyfn)core_w5, (anyfn)core_w6, (anyfn)core_w7,
    (anyfn)core_w8, (anyfn)core_w9, (anyfn)core_w10, (anyfn)core_w11, (anyfn)core_w12, (anyfn)core_w13, (anyfn)core_w14, (anyfn)core_w15,
    (anyfn)core_w16, (anyfn)core_w17, (anyfn)core_w18, (anyfn)core_w19, (anyfn)core_w20, (anyfn)core_w21, (anyfn)core_w22, (anyfn)core_w23,
    (anyfn)core_w24, (anyfn)core_w25, (anyfn)core_w26, (anyfn)core_w27, (anyfn)core_w28, (anyfn)core_w29, (anyfn)core_w30, (anyfn)core_w31 };
static anyfn cx_w[32] = { (anyfn)cx_w0, (anyfn)cx_w1, (anyfn)cx_w2, (anyfn)cx_w3, (anyfn)cx_w4, (anyfn)cx_w5, (anyfn)cx_w6, (anyfn)cx_w7,
    (anyfn)cx_w8, (anyfn)cx_w9, (anyfn)cx_w10, (anyfn)cx_w11, (anyfn)cx_w12, (anyfn)cx_w13, (anyfn)cx_w14, (anyfn)cx_w15,
    (anyfn)cx_w16, (anyfn)cx_w17, (anyfn)cx_w18, (anyfn)cx_w19, (anyfn)cx_w20, (anyfn)cx_w21, (anyfn)cx_w22, (anyfn)cx_w23,
    (anyfn)cx_w24, (anyfn)cx_w25, (anyfn)cx_w26, (anyfn)cx_w27, (anyfn)cx_w28, (anyfn)cx_w29, (anyfn)cx_w30, (anyfn)cx_w31 };
static void wrap_table(void *t, int n, anyfn *orig, anyfn *w, const char *what, unsigned fn_off)
{
    void **tab = t; int i; char *base = (char *)ffb_get_corefuncs - fn_off;
    for (i = 0; i < n / 4 && i < 32; i++) if (tab[i]) LOG("%s table slot %d -> libffb+0x%x", what, i, (unsigned)((char *)tab[i] - base));
    for (i = 0; i < n / 4 && i < 32; i++) if (tab[i]) { orig[i] = (anyfn)tab[i]; tab[i] = (void *)w[i]; }
}
static int x_get_corefuncs_sw(disp_adapter_t *a, unsigned fmt, void *f, int n)
{
    int rc = ffb_get_corefuncs(a, fmt, f, n); LOG("get_corefuncs_sw fmt=%08x n=%d rc=%d", fmt, n, rc);
    if (rc >= 0 && fmt == DISP_SURFACE_FORMAT_ARGB8888) wrap_table(f, n, core_orig, core_w, "core", 0xa6c0);   /* one wrapper set: only the 32 bpp table */
    return rc;
}
static int x_get_contextfuncs_sw(disp_adapter_t *a, void *f, int n)
{
    int rc = ffb_get_contextfuncs(a, f, n); LOG("get_contextfuncs_sw n=%d rc=%d", n, rc);
    if (rc >= 0) wrap_table(f, n, ctx_orig, cx_w, "ctx", 0xa6c0);
    return rc;
}
static int x_get_2d_caps(disp_adapter_t *a, disp_surface_t *s, void *caps) { LOG("get_2d_caps"); return ffb_get_2d_caps(a, s, caps); }
static int x_end_of_draw(disp_adapter_t *a) { return 0; }
static int x_attach_external(disp_adapter_t *a, void *p, int q, int r)
{
    /* client-side attach (libgf gf_dev_attach): p -> libgf's description of the mapped apertures; word 2 = size, word 3 = the
     * client's virtual address of aperture 0 (inferred from carmine_attach_external and the logged struct) */
    LOG("attach_external p=%p q=%d r=%d", p, q, r); if (p) dumpw("ext", p, 24);
    return 0;
}
static int x_detach_external(disp_adapter_t *a, void *p) { LOG("detach_external"); return 0; }
static int x_recover(disp_adapter_t *a) { LOG("recover"); return 0; }
static int x_wait_idle(disp_adapter_t *a) { return 0; }
static int x_devctl(disp_adapter_t *a, void *p, void *q) { LOG("devctl"); return -1; }
static int x_set_memory_zone(disp_adapter_t *a, int z) { LOG("set_memory_zone %d", z); return 0; }

/* ---------------------------------------------------------------- tables */
#define SLOT(t, off, fn) do { if ((off) + 4 <= (unsigned)tabsize) *(void **)((char *)(t) + (off)) = (void *)(fn); } while (0)

int devg_get_modefuncs(disp_adapter_t *a, void *t, int tabsize)
{
    LOG("devg_get_modefuncs tabsize=%d", tabsize);
    SLOT(t, 0, m_init); SLOT(t, 4, m_fini); SLOT(t, 8, module_info);
    SLOT(t, 12, m_get_modeinfo); SLOT(t, 16, m_get_modelist); SLOT(t, 20, m_set_mode);
    SLOT(t, 28, m_wait_vsync); SLOT(t, 40, m_set_dpms); SLOT(t, 44, m_set_display_offset); SLOT(t, 48, m_set_palette);
    SLOT(t, 56, l_query); SLOT(t, 60, l_enable); SLOT(t, 64, l_disable); SLOT(t, 68, l_set_surface);
    SLOT(t, 72, l_src); SLOT(t, 76, l_dst); SLOT(t, 80, l_blend); SLOT(t, 84, l_chroma);
    SLOT(t, 88, l_bsc); SLOT(t, 92, l_bsc); SLOT(t, 96, l_bsc); SLOT(t, 100, l_flags);
    SLOT(t, 104, l_update_begin); SLOT(t, 108, l_update_end); SLOT(t, 112, l_reset); SLOT(t, 120, l_set_order);
    SLOT(t, 140, i2c_r); SLOT(t, 144, i2c_w); SLOT(t, 148, i2c_wr);
    return 0;
}
int devg_get_memfuncs(disp_adapter_t *a, void *t, int tabsize)
{
    LOG("devg_get_memfuncs tabsize=%d", tabsize);
    SLOT(t, 0, mem_init); SLOT(t, 4, mem_fini); SLOT(t, 8, module_info); SLOT(t, 12, mem_reset);
    SLOT(t, 16, mem_alloc); SLOT(t, 20, mem_free); SLOT(t, 24, mem_avail); SLOT(t, 28, mem_alloc_layer);
    SLOT(t, 36, mem_query_apertures); SLOT(t, 40, mem_query_surface); SLOT(t, 44, mem_get_alloc_info); SLOT(t, 48, mem_get_alloc_layer_info);
    return 0;
}
int devg_get_miscfuncs(disp_adapter_t *a, void *t, int tabsize)
{
    LOG("devg_get_miscfuncs tabsize=%d", tabsize);
    SLOT(t, 0, x_init); SLOT(t, 4, x_fini); SLOT(t, 8, module_info);
    SLOT(t, 40, x_get_2d_caps); SLOT(t, 44, x_get_corefuncs_sw); SLOT(t, 48, x_get_contextfuncs_sw);
    SLOT(t, 56, x_end_of_draw); SLOT(t, 60, x_attach_external); SLOT(t, 64, x_detach_external);
    SLOT(t, 68, x_recover); SLOT(t, 72, x_wait_idle); SLOT(t, 76, x_devctl); SLOT(t, 84, x_set_memory_zone);
    return 0;
}
int devg_get_vcapfuncs(disp_adapter_t *a, void *t, int tabsize)
{
    LOG("devg_get_vcapfuncs tabsize=%d", tabsize);
    SLOT(t, 0, v_init); SLOT(t, 4, v_fini); SLOT(t, 8, module_info); SLOT(t, 12, v_set_props);
    SLOT(t, 16, v_adjust); SLOT(t, 20, v_bind); SLOT(t, 24, v_enable); SLOT(t, 28, v_wait);
    return 0;
}
int devg_get_corefuncs(disp_adapter_t *a, unsigned fmt, void *t, int n) { LOG("devg_get_corefuncs fmt=%08x n=%d", fmt, n); return x_get_corefuncs_sw(a, fmt, t, n); }
int devg_get_contextfuncs(disp_adapter_t *a, void *t, int n) { LOG("devg_get_contextfuncs n=%d", n); return x_get_contextfuncs_sw(a, t, n); }

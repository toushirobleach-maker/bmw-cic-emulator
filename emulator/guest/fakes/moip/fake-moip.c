/*
 * fake-moip.c -- EMULATOR stand-in for the CIC's MOIP diagnosis service (127.0.0.1:10200).
 *
 * The car's CicHighEceUsaSecond serves MOIP 1.2 on loopback.  The emulator does not run that 34 MB
 * binary (fake-mtp replaces its MTP half); this process is the small, read-only teaching version.
 * It speaks the documented 1.2 handshake (version, network 04, registry 06/F4,F7,FA, REG_MODEL) and
 * the diagnostic channel FBlock 06 / FktID 0050:
 *   client -> [len][02 DB 00 00 06 tester 00 50 00 00 tester ECU][KWP/UDS request]
 *   reply  <- [len][02 DB 00 00 06 tester 00 50 0C 00 ECU tester][KWP/UDS reply]
 *
 * The diagnostic gateway below is deliberately visible: every request/reply is printed as a
 * synthetic CAN frame (ISO-TP single frame, ID 06F1 -> DDE, 06F9 <- DDE, and 06F1/06F9 for K-CAN
 * ECUs too) into the same log.  Those CAN IDs are assigned by this lab model; they are NOT claims
 * about BMW's production addressing.  The service is read-only: no DTC clear, no coding, no writes.
 *
 * Read-only replies: KWP 1A 80, UDS 22 F1 50, CUSTOM 22 F1 99 -> 62 F1 99 "OK" and the long
 * VIN-like answer 22 F1 90 -> 62 F1 90 + 17 chars (shown as FF/FC/CF ISO-TP segmentation).
 * MOIP 1.2 only: GMTP v1 (mtp03) is not implemented here.
 *
 * usage: fake-moip [-l LOGFILE]  (default log /dev/shmem/moip.log; stdout also gets every line)
 * EMULATOR ONLY.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <signal.h>
#include <ctype.h>
#include <strings.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define MOIP_PORT 10200
#define VCAN_PORT 10201
#define VCAN_SLOTS 16
#define MAXFRAME  4096
#define DDE       0x12
#define KOMBI     0x60
#define JBE       0x00
#define CAS       0x40
#define TESTER_F4 0xF4
#define TESTER_F7 0xF7
#define TESTER_FA 0xFA
#define CAN_REQ_ID 0x6F1
#define CAN_RSP_ID 0x6F9

static FILE *g_log;
static long g_t0;
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_vcan_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_vcan[VCAN_SLOTS];          /* monitor/injector connections on the virtual CAN text port */

static long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}
static void lg(const char *fmt, ...)
{
    va_list ap; char line[1024];
    va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
    pthread_mutex_lock(&g_log_mu);
    fprintf(stdout, "MOIP [%6ld] %s\n", now_ms() - g_t0, line); fflush(stdout);
    if (g_log) { fprintf(g_log, "%6ld %s\n", now_ms() - g_t0, line); fflush(g_log); }
    pthread_mutex_unlock(&g_log_mu);
}
static void hx(const unsigned char *p, unsigned n, char *o, unsigned cap)
{
    static const char h[] = "0123456789ABCDEF"; unsigned i, k = 0;
    for (i = 0; i < n && k + 3 < cap; i++) { o[k++] = h[p[i] >> 4]; o[k++] = h[p[i] & 15]; if (i + 1 < n) o[k++] = ' '; }
    if (cap) o[k] = 0;
}
/* send one text event to every connected vcan_lab monitor/injector (never logs by itself) */
static void vcan_broadcast(const char *text)
{
    char line[640]; int n = snprintf(line, sizeof line, "%s\n", text), i;
    if (n <= 0) return;
    pthread_mutex_lock(&g_vcan_mu);
    for (i = 0; i < VCAN_SLOTS; i++) {
        int off = 0, fd = g_vcan[i];
        if (fd < 0) continue;
        while (off < n) {
            int w = (int)send(fd, line + off, n - off, 0);
            if (w <= 0) { g_vcan[i] = -1; break; }
            off += w;
        }
    }
    pthread_mutex_unlock(&g_vcan_mu);
}
/* log a VCAN event and publish the same text on the virtual CAN text port */
static void vcan_event(const char *fmt, ...)
{
    char text[512]; va_list ap;
    va_start(ap, fmt); vsnprintf(text, sizeof text, fmt, ap); va_end(ap);
    lg("%s", text);
    vcan_broadcast(text);
}
static int send_all(int fd, const void *p, unsigned n)
{
    const unsigned char *b = p; unsigned done = 0;
    while (done < n) { int r = (int)send(fd, (const char *)b + done, n - done, 0); if (r <= 0) return -1; done += (unsigned)r; }
    return 0;
}
static int recv_all(int fd, void *p, unsigned n)
{
    unsigned char *b = p; unsigned done = 0;
    while (done < n) { int r = (int)recv(fd, (char *)b + done, n - done, 0); if (r <= 0) return -1; done += (unsigned)r; }
    return 0;
}
/* one frame: big-endian u16 length (includes the two length bytes) followed by the rest */
static int read_frame(int fd, unsigned char *b, unsigned cap)
{
    unsigned char hd[2]; unsigned len;
    if (recv_all(fd, hd, 2)) return 0;
    len = (unsigned)hd[0] << 8 | hd[1];
    if (len < 4 || len > cap) return -1;
    b[0] = hd[0]; b[1] = hd[1];
    if (recv_all(fd, b + 2, len - 2)) return 0;
    return (int)len;
}
static void send_version(int fd)
{
    static const unsigned char v[8] = {0,8,6,0xdb,0,1,0,2};   /* protocol 1.2 */
    send_all(fd, v, 8);
}
static void send_status_registry(int fd)
{
    static const unsigned char st[4] = {0,4,3,4};             /* network status 04 = on */
    static const unsigned char ts[3] = {0xF4,0xF7,0xFA};
    unsigned char b[64]; unsigned i = 2, k;
    b[i++]=2; b[i++]=0xdb; b[i++]=0; b[i++]=0; b[i++]=2; b[i++]=0;
    b[i++]=0x0a; b[i++]=1; b[i++]=0x0c; b[i++]=0;           /* snapshot, 06 registry */
    for (k = 0; k < 3; k++) { b[i++]=1; b[i++]=0; b[i++]=6; b[i++]=ts[k]; }
    b[0]=(unsigned char)(i >> 8); b[1]=(unsigned char)i;
    send_all(fd, st, 4); send_all(fd, b, i);
}

/* ---- virtual CAN: an ISO-TP message, single frame or segmented (FF -> FC -> CF) ----
 * Single frame: 0L + payload (L<=7).  Segmented: FF 1L<len> + first 6 bytes; the receiver
 * answers FC 30 00 00; then CF 21, 22, ... carry the remaining bytes.  Only the frame
 * encoding is printed here; the diag path still knows the whole reply synchronously. */
static void vcan_frame(const char *dir, unsigned id, const unsigned char *payload, unsigned n)
{
    unsigned char f[8]; char hs[64]; unsigned i, off = 0, seq = 1, k;
    if (n <= 7) {
        f[0] = (unsigned char)n; memcpy(f + 1, payload, n); k = n + 1;
        hx(f, k, hs, sizeof hs); vcan_event("VCAN %s id=%03X dlc=%u %s", dir, id, k, hs);
        return;
    }
    f[0] = (unsigned char)(0x10 | ((n >> 8) & 0x0f)); f[1] = (unsigned char)(n & 0xff);
    memcpy(f + 2, payload, 6); hx(f, 8, hs, sizeof hs);
    vcan_event("VCAN %s id=%03X dlc=8 %s  [FF len=%u]", dir, id, hs, n);
    /* Flow Control comes from the other side of the link: tester->ECU for a reply, ECU->tester for a request. */
    vcan_event("VCAN FC id=%03X dlc=3 30 00 00", id == CAN_RSP_ID ? CAN_REQ_ID : CAN_RSP_ID);
    off = 6;
    while (off < n) {
        k = n - off > 7 ? 7 : n - off;
        f[0] = (unsigned char)(0x20 | (seq & 0x0f)); memcpy(f + 1, payload + off, k);
        hx(f, k + 1, hs, sizeof hs); vcan_event("VCAN %s id=%03X dlc=%u %s  [CF %u]", dir, id, k + 1, hs, seq);
        off += k; seq++;
    }
    (void)i;
}
/* Read-only diagnostic replies of the virtual DDE (no routing / tester context). */
static unsigned dde_service(const unsigned char *q, unsigned n, unsigned char *r, unsigned cap)
{
    unsigned m = 0;
    if (n < 1) return 0;
    if (q[0] == 0x1a && n == 2 && q[1] == 0x80) {
        r[0]=0x5a; r[1]=0x80; memcpy(r+2, "EMU", 3); m=5;
    } else if (q[0] == 0x22 && n >= 3 && (n & 1u)) {
        if (n == 3 && q[1] == 0xf1 && q[2] == 0x50) {
            r[0]=0x62; r[1]=0xf1; r[2]=0x50; memcpy(r+3, "EMU", 3); m=6;
        } else if (n == 3 && q[1] == 0xf1 && q[2] == 0x99) {
            r[0]=0x62; r[1]=0xf1; r[2]=0x99; r[3]='O'; r[4]='K'; m=5;   /* CUSTOM DID */
        } else if (n == 3 && q[1] == 0xf1 && q[2] == 0x90) {
            r[0]=0x62; r[1]=0xf1; r[2]=0x90; memcpy(r+3, "WBAEMU00000000001", 17); m=20; /* long answer -> multi-frame */
        } else {
            r[0]=0x7f; r[1]=0x22; r[2]=0x31; m=3;
        }
    } else if (q[0] == 0x3e && n == 2 && (q[1] == 0x00 || q[1] == 0x80 || q[1] == 0x01 || q[1] == 0x02)) {
        r[0]=0x7e; r[1]=q[1]; m=2;
    } else {
        r[0]=0x7f; r[1]=q[0]; r[2]=0x11; m=3;          /* service not supported */
    }
    if (m > cap) m = cap;
    return m;
}
/* MOIP-level route: tester/ECU context -> PT-CAN/K-CAN -> virtual DDE -> reply. */
static unsigned gateway(unsigned tester, unsigned target, const unsigned char *q, unsigned n,
                        unsigned char *r, unsigned cap)
{
    unsigned m = 0; char hs[128];
    int kcan = (target == JBE || target == CAS || target == KOMBI);
    if (n < 1) return 0;
    /* measured routing: F7/FA reach DDE on PT-CAN; F4 reaches only JBE/CAS/KOMBI on K-CAN */
    if (target == DDE) { if (tester != TESTER_F7 && tester != TESTER_FA) return 0; }
    else if (!kcan) return 0;
    hx(q, n, hs, sizeof hs);
    lg("GW tester=%02X target=%02X bus=%s req=%s", tester, target, kcan ? "K-CAN" : "PT-CAN", hs);
    vcan_frame("TX", CAN_REQ_ID, q, n);
    m = dde_service(q, n, r, cap);
    if (m) {
        vcan_frame("RX", CAN_RSP_ID, r, m);
        hx(r, m, hs, sizeof hs); lg("GW reply %u bytes: %s", m, hs);
    }
    return m;
}
static void moip_diag(int fd, const unsigned char *b, unsigned n)
{
    unsigned tester, src, target, m, rn; unsigned char r[512]; char hs[512];
    if (n < 15 || b[6] != 6 || b[8] != 0 || b[9] != 0x50) return;
    if (b[10] != 0) { lg("MOIP diag op=%02X not a request - ignored", b[10]); return; }
    tester = b[7]; src = b[12]; target = b[13];
    if (src != tester) return;                          /* malformed: tester must be the source */
    hx(b + 14, n - 14, hs, sizeof hs);
    lg("MOIP RX tester=%02X source=%02X target=%02X request=%s", tester, src, target, hs);
    rn = gateway(tester, target, b + 14, n - 14, r, sizeof r);
    if (!rn) { lg("GW no route/answer for tester=%02X target=%02X (the client will time out)", tester, target); return; }
    m = 14 + rn;
    { unsigned char out[1024];
      out[0]=(unsigned char)(m >> 8); out[1]=(unsigned char)m;
      out[2]=2; out[3]=0xdb; out[4]=0; out[5]=0; out[6]=6; out[7]=(unsigned char)tester;
      out[8]=0; out[9]=0x50; out[10]=0x0c; out[11]=0; out[12]=(unsigned char)target; out[13]=(unsigned char)tester;
      memcpy(out + 14, r, rn);
      hx(out+14, rn, hs, sizeof hs);
      lg("MOIP TX tester=%02X reply=%s", tester, hs);
      send_all(fd, out, m);
    }
}
static void handle_client(int c)
{
    unsigned char b[MAXFRAME];
    for (;;) {
        int n = read_frame(c, b, sizeof b);
        if (n == 0) break;
        if (n < 0) { lg("MOIP malformed frame"); break; }
        if (n >= 4 && b[2] == 6) { send_version(c); lg("MOIP version offer -> 1.2"); continue; }
        if (n >= 4 && b[2] == 1 && b[3] == 9) { send_status_registry(c); lg("MOIP network 04 + registry 06/F4,F7,FA"); continue; }
        if (n >= 4 && b[2] == 1 && b[3] == 0) { lg("MOIP REG_MODEL tester=%02X", n > 6 ? b[6] : 0); continue; }
        if (n >= 4 && b[2] == 2 && b[3] == 0xdb) { moip_diag(c, b, (unsigned)n); continue; }
        { char hs[128]; hx(b, (unsigned)n, hs, sizeof hs); lg("MOIP unknown frame %s", hs); }
    }
}
/* ---- virtual CAN bus: text protocol on TCP 10201 (also reachable through the QEMU vcan hostfwd) ----
 * Any connected client is a monitor: it receives every VCAN event line.  A client can also send
 *   SEND <11-bit-id-hex> <data bytes hex, spaces allowed>
 * The injected frame is published to all monitors.  The virtual DDE listens for an ISO-TP single
 * frame on ID 06F1: 0L + KWP/UDS payload -> the same read-only dde_service() reply on 06F9.
 * It is a teaching bus: no arbitration, ACK, errors, retries or timing. */
static int vh(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static void vcan_cmd(int fd, const char *arg)
{
    const char *p = arg; char *end; unsigned long id; unsigned char data[8]; unsigned dlc = 0;
    char hs[64]; int hi = -1;
    while (*p == ' ' || *p == '\t') p++;
    errno = 0; id = strtoul(p, &end, 16);
    if (end == p || errno || id > 0x7ffu) { send_all(fd, "ERR bad id (11-bit hex, <= 7FF)\n", (unsigned)strlen("ERR bad id (11-bit hex, <= 7FF)\n")); return; }
    p = end;
    for (; *p; p++) {
        int d;
        if (isspace((unsigned char)*p)) continue;
        d = vh((unsigned char)*p);
        if (d < 0) { send_all(fd, "ERR data must be hex bytes\n", (unsigned)strlen("ERR data must be hex bytes\n")); return; }
        if (hi < 0) hi = d;
        else { if (dlc >= 8) { send_all(fd, "ERR max 8 data bytes\n", (unsigned)strlen("ERR max 8 data bytes\n")); return; } data[dlc++] = (unsigned char)((hi << 4) | d); hi = -1; }
    }
    if (hi >= 0) { send_all(fd, "ERR odd hex digit\n", (unsigned)strlen("ERR odd hex digit\n")); return; }
    hx(data, dlc, hs, sizeof hs);
    vcan_event("VCAN INJECT id=%03X dlc=%u %s", (unsigned)id, dlc, hs);
    if ((unsigned)id == CAN_REQ_ID && dlc >= 2 && (data[0] & 0xf0) == 0) {
        unsigned n = data[0], m; unsigned char r[512];          /* ISO-TP single frame: 0L + payload */
        if (n >= 1 && n <= 7 && n + 1 == dlc) {
            m = dde_service(data + 1, n, r, sizeof r);
            if (m) {
                lg("GW raw CAN 06F1 SF -> DDE (no MOIP socket): %u byte(s)", n);
                vcan_frame("RX", CAN_RSP_ID, r, m);
            }
        } else lg("VCAN 06F1 tail/length is not ISO-TP single-frame: ignored by DDE");
    }
    (void)dlc;
}
static int vcan_readline(int fd, char *out, int cap)
{
    int n = 0; char c;
    for (;;) {
        int r = (int)recv(fd, &c, 1, 0);
        if (r <= 0) return 0;
        if (c == '\n' || c == '\r') { if (!n) continue; out[n] = 0; return 1; }
        if (n < cap - 1) out[n++] = c;
    }
}
static void *vcan_client(void *arg)
{
    int fd = (int)(intptr_t)arg, i; char line[1024]; const char *help = "VCAN lab: SEND <idhex> <datahex...>  |  PING  (all events are broadcast)\n";
    send_all(fd, help, (unsigned)strlen(help));
    for (;;) {
        char *p;
        if (!vcan_readline(fd, line, sizeof line)) break;
        p = line; while (*p == ' ' || *p == '\t') p++;
        if (!strncasecmp(p, "SEND", 4) && (p[4] == ' ' || p[4] == '\t')) vcan_cmd(fd, p + 4);
        else if (!strcasecmp(p, "PING")) send_all(fd, "PONG\n", (unsigned)strlen("PONG\n"));
        else send_all(fd, "ERR use SEND <idhex> <datahex...> or PING\n", (unsigned)strlen("ERR use SEND <idhex> <datahex...> or PING\n"));
    }
    pthread_mutex_lock(&g_vcan_mu);
    for (i = 0; i < VCAN_SLOTS; i++) if (g_vcan[i] == fd) g_vcan[i] = -1;
    pthread_mutex_unlock(&g_vcan_mu);
    close(fd);
    lg("VCAN client disconnected");
    return 0;
}
static void *vcan_server(void *arg)
{
    int s, one = 1, i; struct sockaddr_in a;
    (void)arg;
    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("vcan socket"); return 0; }
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons(VCAN_PORT); a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) { perror("vcan bind :10201"); return 0; }
    if (listen(s, 8) != 0) { perror("vcan listen"); return 0; }
    lg("VCAN bus on tcp/%d: text SEND <idhex> <datahex...>; monitors get every VCAN event", VCAN_PORT);
    for (;;) {
        int c = accept(s, 0, 0), slot = -1;
        if (c < 0) { if (errno == EINTR || errno == ECONNABORTED || errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS) continue; perror("vcan accept"); break; }
        pthread_mutex_lock(&g_vcan_mu);
        for (i = 0; i < VCAN_SLOTS; i++) if (g_vcan[i] < 0) { slot = i; g_vcan[i] = c; break; }
        pthread_mutex_unlock(&g_vcan_mu);
        if (slot < 0) { send_all(c, "ERR no free VCAN slot\n", 22); close(c); continue; }
        lg("VCAN client connected (slot %d)", slot);
        { pthread_t th; if (pthread_create(&th, 0, vcan_client, (void *)(intptr_t)c) == 0) pthread_detach(th);
          else { perror("pthread_create vcan client"); g_vcan[slot] = -1; close(c); } }
    }
    return 0;
}
int main(int argc, char **argv)
{
    int s, one = 1, i; struct sockaddr_in a; const char *lf = "/dev/shmem/moip.log";
    g_t0 = now_ms();
    for (i = 0; i < VCAN_SLOTS; i++) g_vcan[i] = -1;
    signal(SIGPIPE, SIG_IGN);                         /* a client may reset between frames */
    if (argc > 2 && !strcmp(argv[1], "-l")) lf = argv[2];
    g_log = fopen(lf, "a");
    setvbuf(stdout, 0, _IOLBF, 0);
    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); return 1; }
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons(MOIP_PORT); a.sin_addr.s_addr = htonl(INADDR_ANY);   /* loopback for CIC clients; 169.254.199.99 for the QEMU hostfwd */
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) { perror("bind :10200"); return 1; }
    if (listen(s, 8) != 0) { perror("listen"); return 1; }
    lg("fake MOIP 1.2 up at 127.0.0.1:%d (read-only lab; virtual gateway+ECU)", MOIP_PORT);
    { pthread_t th; if (pthread_create(&th, 0, vcan_server, 0) == 0) pthread_detach(th); else perror("pthread_create vcan"); }
    for (;;) {
        int c = accept(s, 0, 0), rc;
        if (c < 0) {
            if (errno == EINTR || errno == ECONNABORTED || errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS) continue;
            perror("accept"); break;
        }
        lg("MOIP client connected");
        handle_client(c); close(c); lg("MOIP client disconnected"); (void)rc;
    }
    return 0;
}

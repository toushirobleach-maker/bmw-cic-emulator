/*
 * moip-query.c -- emulator-only MOIP 1.2 diagnostic client that runs INSIDE the CIC guest.
 *
 * It connects to the CIC's own loopback service (the emulator's fake-moip at 127.0.0.1:10200),
 * does the same offer/ready/registry/REG_MODEL handshake as a CFW plugin then sends read-only
 * KWP/UDS requests to one ECU.
 *
 * usage: moip-query [-t TESTER] ECU REQUEST [REQUEST...]     (hex, spaces allowed: 22F199)
 * example: moip-query 12 1A80 22F150 22F199
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define MOIP_PORT 10200
static int send_all(int fd, const void *p, unsigned n)
{
    const unsigned char *b = p; unsigned d = 0;
    while (d < n) { int r = (int)send(fd, (const char *)b + d, n - d, 0); if (r <= 0) return -1; d += (unsigned)r; }
    return 0;
}
static int recv_all(int fd, void *p, unsigned n)
{
    unsigned char *b = p; unsigned d = 0;
    while (d < n) { int r = (int)recv(fd, (char *)b + d, n - d, 0); if (r <= 0) return -1; d += (unsigned)r; }
    return 0;
}
static int read_frame(int fd, unsigned char *b, unsigned cap)
{
    unsigned char h[2]; unsigned n;
    if (recv_all(fd, h, 2)) return 0;
    n = (unsigned)h[0] << 8 | h[1];
    if (n < 4 || n > cap) return -1;
    b[0]=h[0]; b[1]=h[1];
    if (recv_all(fd, b + 2, n - 2)) return 0;
    return (int)n;
}
static int readable(int fd, int ms)
{
    fd_set r; struct timeval t;
    FD_ZERO(&r); FD_SET(fd, &r);
    t.tv_sec = ms / 1000; t.tv_usec = (ms % 1000) * 1000;
    return select(fd + 1, &r, 0, 0, &t);
}
static int hex(const char *s, unsigned char *o, int cap)
{
    int n = 0; unsigned v = 0; int has = 0;
    for (; *s; s++) {
        int d;
        if (*s == ' ' || *s == '\t') continue;
        d = (*s >= '0' && *s <= '9') ? *s - '0' : (*s >= 'a' && *s <= 'f') ? *s - 'a' + 10 :
            (*s >= 'A' && *s <= 'F') ? *s - 'A' + 10 : -1;
        if (d < 0) return -1;
        v = v * 16 + (unsigned)d; has++;
        if (has == 2) { if (n >= cap) return -1; o[n++] = (unsigned char)v; v = 0; has = 0; }
    }
    return has ? -1 : n;
}
static void ph(const unsigned char *p, unsigned n)
{
    static const char h[] = "0123456789ABCDEF"; unsigned i;
    for (i = 0; i < n; i++) { putchar(h[p[i] >> 4]); putchar(h[p[i] & 15]); }
}
int main(int argc, char **argv)
{
    unsigned tester = 0xF7, ecu = 0; int i, a, s, net = 0, snap = 0, rc = 1;
    unsigned char b[4096], req[1024];
    if (argc < 3) { fprintf(stderr, "usage: moip-query [-t TESTER] ECU REQUEST [REQUEST...]\n"); return 2; }
    a = 1;
    if (a < argc && !strcmp(argv[a], "-t")) {
        unsigned char t;
        a++;
        if (a >= argc || hex(argv[a], &t, 1) != 1) return 2;
        tester = t; a++;
    }
    if (a + 1 >= argc) { fprintf(stderr, "usage: moip-query [-t TESTER] ECU REQUEST [REQUEST...]\n"); return 2; }
    { unsigned char e; if (hex(argv[a], &e, 1) != 1) return 2; ecu = e; a++; }
    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); return 1; }
    { struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons(MOIP_PORT); a.sin_addr.s_addr = htonl(0x7f000001UL);
      if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) { perror("connect 127.0.0.1:10200"); close(s); return 1; } }
    { static const unsigned char hello[8] = {0,8,6,0xdb,0,1,0,2}, ready[4] = {0,4,1,9};
      send_all(s, hello, 8); send_all(s, ready, 4); }
    for (;;) {
        int k;
        if (readable(s, 5000) <= 0) { fprintf(stderr, "moip-query: no MOIP network/registry response\n"); goto out; }
        k = read_frame(s, b, sizeof b); if (k <= 0) { fprintf(stderr, "moip-query: connection closed in handshake\n"); goto out; }
        if (b[2] == 6 && k >= 8) { if (((b[4] << 8) | b[5]) != 1) { fprintf(stderr, "moip-query: unsupported MOIP version\n"); goto out; } }
        else if (b[2] == 3 && k == 4) net = (b[3] == 4);
        else if (b[2] == 2 && b[3] == 0xdb && b[6] == 2 && b[8] == 10 && b[9] == 1) snap = 1;
        if (net && snap) break;
    }
    { unsigned char m[8] = {0,8,1,0,5,6,0,0}; m[6] = (unsigned char)tester; send_all(s, m, 8); }
    for (i = a; i < argc; i++) {
        int n, k, got = 0;
        n = hex(argv[i], req, sizeof req); if (n <= 0) { fprintf(stderr, "bad hex request: %s\n", argv[i]); continue; }
        { unsigned char f[14 + 1024]; int len = 14 + n;
          f[0]=(unsigned char)(len >> 8); f[1]=(unsigned char)len; f[2]=2; f[3]=0xdb; f[4]=0; f[5]=0; f[6]=6;
          f[7]=(unsigned char)tester; f[8]=0; f[9]=0x50; f[10]=0; f[11]=0; f[12]=(unsigned char)tester; f[13]=(unsigned char)ecu;
          memcpy(f + 14, req, n); if (send_all(s, f, len)) break; }
        {
            int end = 3000;
            while (readable(s, end) > 0) {
                unsigned char *r;
                k = read_frame(s, b, sizeof b); if (k <= 0) break; r = b;
                if (k >= 15 && r[2] == 2 && r[3] == 0xdb && r[6] == 6 && r[7] == tester && r[9] == 0x50 &&
                    r[10] == 0x0c && r[12] == ecu && r[13] == tester) {
                    ph(req, n); printf(" -> "); ph(r + 14, k - 14); printf("\n"); fflush(stdout); got = 1; break;
                }
            }
        }
        if (!got) { ph(req, n); printf(" -> timeout/no answer\n"); fflush(stdout); }
    }
    rc = 0;
out:
    close(s);
    return rc;
}

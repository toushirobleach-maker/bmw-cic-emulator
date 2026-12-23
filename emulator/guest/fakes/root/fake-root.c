/* fake-root.c -- EMULATOR: the one thing CicHighEceUsaRoot does for video that others rely on.  Root does not run here.
 *
 * At boot Root registers the video displayable, cid 28, in the panel's mode (io-display's display.conf: 1280x480 or 800x480),
 * flag 1 = video (the car's sloginfo; makeVideoDisplayable 0x81b2230 in CicHighEceUsaRoot), and keeps its layermanager connection.
 * Whoever shows video moves and shows that displayable.
 * vctl (next to this file) plays Root's part on /dev/videoctrl in the tests.  usage: fake-root */
#include <stdio.h>
#include <unistd.h>
extern int lmgrComponentConnect(void);
extern int lmgrRegisterDisplayable(int cid, int w, int h, int flags);

/* The panel size the profile's display.conf gave io-display (the 6.5" narrow variant is 800x480). */
static void panel_size(int *w, int *h)
{
    FILE *f = fopen("/etc/system/config/display.conf", "r");
    char line[256];
    int x = 0, y = 0, v;
    if (f) {
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, " xres=%d", &v) == 1) x = v;
            else if (sscanf(line, " yres=%d", &v) == 1) y = v;
        }
        fclose(f);
    }
    if (x > 0 && y > 0) { *w = x; *h = y; }
}

int main(void)
{
    int w = 1280, h = 480, c, r;
    panel_size(&w, &h);
    c = lmgrComponentConnect(), r = c ? -1 : lmgrRegisterDisplayable(28, w, h, 1);
    printf("ROOT video displayable 28: connect %d register %d\n", c, r); fflush(stdout);
    if (c || r) return 1;
    for (;;) pause();
}

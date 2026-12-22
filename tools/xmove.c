/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Move the X pointer to (x, y) inside a window with XTest (no xdotool here).
 * usage: DISPLAY=:0.0 xmove <window-id> <x> <y> */
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "usage: %s window x y\n", argv[0]); return 2; }
    Display *d = XOpenDisplay(NULL);
    if (!d) { fprintf(stderr, "no display\n"); return 1; }
    Window w = (Window)strtoul(argv[1], NULL, 0), child;
    int rx = 0, ry = 0;
    XTranslateCoordinates(d, w, DefaultRootWindow(d), atoi(argv[2]), atoi(argv[3]), &rx, &ry, &child);
    XTestFakeMotionEvent(d, -1, rx, ry, CurrentTime);
    XFlush(d);
    printf("moved to %d,%d\n", rx, ry);
    XCloseDisplay(d);
    return 0;
}

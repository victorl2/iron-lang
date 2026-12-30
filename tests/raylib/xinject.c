/* xinject: send real keyboard and mouse input to the window of a program
 * under test, through the X server's XTEST extension, so the events take
 * the same path as a person's: X server, GLFW, raylib, the Iron binding.
 * The request is written by hand because libXtst is not a dependency of
 * anything else here; XTEST itself is part of every X server, Xvfb
 * included.
 *
 * Usage: xinject ACTION...
 *   wait-window        wait until a window is on screen (two minutes at
 *                      most: the limit ends a hang, a busy machine is not one)
 *   sleep MS           wait
 *   key NAME           press and release a key (X keysym name: a, space, Escape)
 *   keydown NAME / keyup NAME
 *   type TEXT          type UTF-8 text, one key press per character
 *   move X Y           move the pointer to X,Y inside the window
 *   click N            press and release mouse button N (1 left, 2 middle, 3 right)
 *   buttondown N / buttonup N
 *   wheel N            N wheel steps up (negative: down)
 *   by-frames          from here on wait for frames of the program, not for
 *                      a time (below)
 * Between a press and its release, and after each action, it waits so that
 * each lands in a frame of its own: HOLD_MS milliseconds (default 150), or,
 * after by-frames, until the program has drawn three more frames, however
 * long they take. The program keeps their number in the file that
 * IRON_RAYLIB_FRAME_COUNT names. A time is a guess: on a busy machine a
 * frame outlasts it, and the program sees a press and its release at once,
 * which is no press (#4011).
 */
#include <X11/Xlib.h>
#include <X11/Xlibint.h>
#include <X11/Xutil.h>
#include <X11/XKBlib.h>
#include <X11/keysym.h>
#include <X11/extensions/xtestconst.h>
#include <X11/extensions/xtestproto.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static Display *dpy;
static int xtest_opcode;
static Window target;
static int hold_ms = 150;

static void pause_ms(int ms) { usleep((useconds_t)ms * 1000); }

static int by_frames;

/* Frames the program has drawn, -1 before its window is open. */
static long frames_drawn(void) {
    const char *path = getenv("IRON_RAYLIB_FRAME_COUNT");
    long n = -1;
    FILE *f = path ? fopen(path, "r") : NULL;
    if (!f) return -1;
    if (fscanf(f, "%ld", &n) != 1) n = -1;
    fclose(f);
    return n;
}

static int window_gone(void) {
    XWindowAttributes a;
    return target != None && !XGetWindowAttributes(dpy, target, &a);
}

/* The window of a program that has ended is no error. */
static int on_error(Display *d, XErrorEvent *e) {
    if (e->error_code == BadWindow || e->error_code == BadDrawable) return 0;
    char text[128];
    XGetErrorText(d, e->error_code, text, sizeof(text));
    fprintf(stderr, "xinject: X error: %s\n", text);
    exit(1);
}

/* Until the program has drawn `more` frames than now, or is gone. Raylib
 * reads the input at the end of a frame. The frame in progress may have read
 * it before the event was sent; the next one reads it, and the one after
 * that acts on it. */
static void wait_frames(long more) {
    long start = frames_drawn();
    if (start < 0) start = 0;
    /* Fifteen minutes, the time limit of the program under run.sh: it ends
     * a hang, a busy machine is not one. */
    for (int i = 0; i < 450000; i++) {
        if (frames_drawn() >= start + more || window_gone()) return;
        pause_ms(2);
    }
    fprintf(stderr, "xinject: the program draws no frames\n");
    exit(1);
}

/* Between a press and its release, and after an action. */
static void settle(void) {
    if (by_frames) wait_frames(3);
    else pause_ms(hold_ms);
}

static void fake(int type, int detail, int x, int y) {
    xXTestFakeInputReq *req;
    LockDisplay(dpy);
    GetReq(XTestFakeInput, req);
    req->reqType = (CARD8)xtest_opcode;
    req->xtReqType = X_XTestFakeInput;
    req->type = (BYTE)type;
    req->detail = (BYTE)detail;
    req->time = 0;
    req->root = None;
    req->rootX = (INT16)x;
    req->rootY = (INT16)y;
    UnlockDisplay(dpy);
    SyncHandle();
    XSync(dpy, False);
}

static Window find_window(void) {
    Window root = DefaultRootWindow(dpy), parent, *kids = NULL;
    unsigned int n = 0;
    Window found = None;
    if (XQueryTree(dpy, root, &root, &parent, &kids, &n) && kids) {
        for (unsigned int i = 0; i < n && found == None; i++) {
            XWindowAttributes a;
            if (XGetWindowAttributes(dpy, kids[i], &a) && a.map_state == IsViewable &&
                a.class == InputOutput && a.width > 1 && a.height > 1) {
                found = kids[i];
            }
        }
        XFree(kids);
    }
    return found;
}

static int wait_window(void) {
    for (int i = 0; i < 2400; i++) {
        target = find_window();
        if (target != None) {
            /* No window manager runs under Xvfb, so nothing gives the
             * window the keyboard: do what a window manager would. */
            XSetInputFocus(dpy, target, RevertToPointerRoot, CurrentTime);
            XSync(dpy, False);
            pause_ms(300);
            return 0;
        }
        pause_ms(50);
    }
    fprintf(stderr, "xinject: no window appeared\n");
    return 1;
}

/* A keycode that produces `sym`: the one the keyboard map already has, or
 * the last keycode of the map rebound to it (how a character with no key
 * of its own is typed). */
static KeyCode keycode_for(KeySym sym, int *needs_shift) {
    *needs_shift = 0;
    KeyCode code = XKeysymToKeycode(dpy, sym);
    if (code != 0) {
        if (XkbKeycodeToKeysym(dpy, code, 0, 0) != sym &&
            XkbKeycodeToKeysym(dpy, code, 0, 1) == sym) {
            *needs_shift = 1;
        }
        return code;
    }
    int lo, hi;
    XDisplayKeycodes(dpy, &lo, &hi);
    KeySym pair[2] = { sym, sym };
    XChangeKeyboardMapping(dpy, hi, 2, pair, 1);
    XSync(dpy, False);
    pause_ms(100);
    return (KeyCode)hi;
}

static void key_event(KeySym sym, int down, int up) {
    int shift = 0;
    KeyCode code = keycode_for(sym, &shift);
    KeyCode shift_code = XKeysymToKeycode(dpy, XK_Shift_L);
    if (down) {
        if (shift) fake(KeyPress, shift_code, 0, 0);
        fake(KeyPress, code, 0, 0);
    }
    if (down && up) settle();
    if (up) {
        fake(KeyRelease, code, 0, 0);
        if (shift) fake(KeyRelease, shift_code, 0, 0);
    }
}

static KeySym keysym_named(const char *name) {
    KeySym sym = XStringToKeysym(name);
    if (sym == NoSymbol) {
        fprintf(stderr, "xinject: unknown key '%s'\n", name);
        exit(2);
    }
    return sym;
}

static void type_text(const char *text) {
    const unsigned char *p = (const unsigned char *)text;
    while (*p) {
        unsigned cp;
        int len;
        if (*p < 0x80) { cp = *p; len = 1; }
        else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; len = 2; }
        else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; len = 3; }
        else { cp = *p & 0x07; len = 4; }
        for (int i = 1; i < len; i++) cp = (cp << 6) | (p[i] & 0x3F);
        p += len;
        /* Latin-1 keysyms are the code points; the rest are 0x01000000 + cp. */
        KeySym sym = cp < 0x100 ? (KeySym)cp : (KeySym)(0x01000000u + cp);
        key_event(sym, 1, 1);
        settle();
    }
}

int main(int argc, char **argv) {
    dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "xinject: no display\n"); return 1; }
    XSetErrorHandler(on_error);
    int ev, err;
    if (!XQueryExtension(dpy, XTestExtensionName, &xtest_opcode, &ev, &err)) {
        fprintf(stderr, "xinject: the X server has no XTEST extension\n");
        return 1;
    }
    if (getenv("HOLD_MS")) hold_ms = atoi(getenv("HOLD_MS"));
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int left = argc - i - 1;
        if (by_frames && window_gone()) {
            fprintf(stderr, "xinject: the program ended before '%s'\n", a);
            return 1;
        }
        if (!strcmp(a, "wait-window")) {
            if (wait_window()) return 1;
            continue;
        } else if (!strcmp(a, "by-frames")) {
            if (!getenv("IRON_RAYLIB_FRAME_COUNT")) {
                fprintf(stderr, "xinject: by-frames needs IRON_RAYLIB_FRAME_COUNT\n");
                return 2;
            }
            by_frames = 1;
            settle();
            continue;
        } else if (!strcmp(a, "sleep") && left >= 1) {
            pause_ms(atoi(argv[++i]));
            continue;
        } else if (!strcmp(a, "key") && left >= 1) {
            key_event(keysym_named(argv[++i]), 1, 1);
        } else if (!strcmp(a, "keydown") && left >= 1) {
            key_event(keysym_named(argv[++i]), 1, 0);
        } else if (!strcmp(a, "keyup") && left >= 1) {
            key_event(keysym_named(argv[++i]), 0, 1);
        } else if (!strcmp(a, "type") && left >= 1) {
            type_text(argv[++i]);
            continue;
        } else if (!strcmp(a, "move") && left >= 2) {
            int x = atoi(argv[++i]), y = atoi(argv[++i]);
            XWindowAttributes wa;
            int rx = 0, ry = 0;
            Window child;
            if (target != None && XGetWindowAttributes(dpy, target, &wa)) {
                XTranslateCoordinates(dpy, target, wa.root, 0, 0, &rx, &ry, &child);
            }
            fake(MotionNotify, 0, rx + x, ry + y);
        } else if (!strcmp(a, "click") && left >= 1) {
            int b = atoi(argv[++i]);
            fake(ButtonPress, b, 0, 0);
            settle();
            fake(ButtonRelease, b, 0, 0);
        } else if (!strcmp(a, "buttondown") && left >= 1) {
            fake(ButtonPress, atoi(argv[++i]), 0, 0);
        } else if (!strcmp(a, "buttonup") && left >= 1) {
            fake(ButtonRelease, atoi(argv[++i]), 0, 0);
        } else if (!strcmp(a, "wheel") && left >= 1) {
            int n = atoi(argv[++i]);
            int b = n > 0 ? 4 : 5;
            for (int k = 0; k < abs(n); k++) {
                fake(ButtonPress, b, 0, 0);
                fake(ButtonRelease, b, 0, 0);
            }
        } else {
            fprintf(stderr, "xinject: unknown action '%s'\n", a);
            return 2;
        }
        settle();
    }
    XCloseDisplay(dpy);
    return 0;
}

/* A session in a window of its own, used inside zerodesk: the remote picture at its real size,
 * the real mouse, and the remote pointer shapes. The small-screen dialogs and the menu
 * (drawn for 320x170) appear enlarged on top of it, and their keys come from this window. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <fcntl.h>
#include <unistd.h>
#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xrender.h>
#include <X11/keysym.h>
#include "zr.h"

static Display *dpy;
static int scr, ww, wh, full;
static Window win;
static GC gc;
static Atom del, a_state, a_full;
static XImage *im;
static XShmSegmentInfo shm;
static XImage *ui;                  /* the enlarged 320x170 picture */
static Cursor shape;
static int overlay;                 /* a dialog is up: the mouse is not for the other side */
static int rw, rh, dx, dy, dw, dh;  /* remote size, and where it is shown */

static uint32_t rgb32(uint16_t v)
{
    return (v >> 11) * 0x21 >> 2 << 16 | (v >> 5 & 63) * 0x41 >> 4 << 8 | (v & 31) * 0x21 >> 2;
}

static void no_image(void)
{
    if (!im) return;
    XShmDetach(dpy, &shm);
    XSync(dpy, False);
    shmdt(shm.shmaddr);
    im->data = NULL;
    XDestroyImage(im);
    im = NULL;
}

static int new_image(void)
{
    no_image();
    im = XShmCreateImage(dpy, DefaultVisual(dpy, scr), DefaultDepth(dpy, scr), ZPixmap, NULL, &shm, ww, wh);
    if (!im) return -1;
    shm.shmid = shmget(IPC_PRIVATE, (size_t)im->bytes_per_line * wh, IPC_CREAT | 0600);
    shm.shmaddr = shm.shmid < 0 ? (char *)-1 : shmat(shm.shmid, NULL, 0);
    if (shm.shmaddr == (char *)-1) { im->data = NULL; XDestroyImage(im); im = NULL; return -1; }
    im->data = shm.shmaddr;
    XShmAttach(dpy, &shm);
    XSync(dpy, False);
    shmctl(shm.shmid, IPC_RMID, NULL);
    return 0;
}

static int x_open(const char *title)
{
    if (dpy) return 0;
    if (!(dpy = XOpenDisplay(NULL))) return -1;
    fcntl(ConnectionNumber(dpy), F_SETFD, FD_CLOEXEC);
    scr = DefaultScreen(dpy);
    if (!XShmQueryExtension(dpy) || DefaultDepth(dpy, scr) < 16) { XCloseDisplay(dpy); dpy = NULL; return -1; }
    int sw = DisplayWidth(dpy, scr), sh = DisplayHeight(dpy, scr);
    ww = sw > 1000 ? sw * 3 / 4 : sw;
    wh = sw > 1000 ? sh * 3 / 4 : sh;
    win = XCreateSimpleWindow(dpy, RootWindow(dpy, scr), 0, 0, ww, wh, 0, 0, 0);
    XSelectInput(dpy, win, KeyPressMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                           StructureNotifyMask | ExposureMask | FocusChangeMask);
    XSizeHints h = { .flags = PMinSize, .min_width = 320, .min_height = 200 };
    XSetWMNormalHints(dpy, win, &h);
    XWMHints wmh = { .flags = InputHint, .input = True };
    XSetWMHints(dpy, win, &wmh);
    XClassHint ch = { (char *)"zeroremote", (char *)"ZeroRemote" };
    XSetClassHint(dpy, win, &ch);
    XStoreName(dpy, win, title);
    XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_NAME", False), XInternAtom(dpy, "UTF8_STRING", False), 8,
                    PropModeReplace, (const unsigned char *)title, strlen(title));
    /* Alt+letters that zerodesk leaves to us; Alt+I and Alt+Y still reach it, and Alt+M and Alt+X
     * are needed for its keyboard mouse and zoom on the small screen */
    XChangeProperty(dpy, win, XInternAtom(dpy, "_ZERODESK_KEYS", False), XA_STRING, 8, PropModeReplace,
                    (const unsigned char *)".AEJRW", 6);
    a_state = XInternAtom(dpy, "_NET_WM_STATE", False);
    a_full = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
    Atom max[2] = { XInternAtom(dpy, "_NET_WM_STATE_MAXIMIZED_HORZ", False), XInternAtom(dpy, "_NET_WM_STATE_MAXIMIZED_VERT", False) };
    XChangeProperty(dpy, win, a_state, XA_ATOM, 32, PropModeReplace, (unsigned char *)max, 2);
    del = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(dpy, win, &del, 1);
    gc = XCreateGC(dpy, win, 0, NULL);
    XMapWindow(dpy, win);
    /* the window manager decides the size; the remote desktop is made to fit it */
    XEvent e;
    long end = now_ms() + 2500, quiet = end;
    while (now_ms() < quiet) {
        while (XPending(dpy)) {
            XNextEvent(dpy, &e);
            if (e.type == ConfigureNotify) { ww = e.xconfigure.width; wh = e.xconfigure.height; }
            if (e.type == Expose || e.type == ConfigureNotify) quiet = now_ms() + 300 < end ? now_ms() + 300 : end;
        }
        usleep(20000);
    }
    return new_image();
}

static void x_size(int *w, int *h) { *w = ww; *h = wh; }
static int x_fd(void) { return ConnectionNumber(dpy); }

static void place(void)         /* as large as fits, proportions kept */
{
    dw = rw; dh = rh;
    if (rw != ww || rh != wh) {
        double s = (double)ww / rw < (double)wh / rh ? (double)ww / rw : (double)wh / rh;
        if (s > .97 && s < 1.03 && rw <= ww && rh <= wh) s = 1;     /* a few pixels are not worth a blur */
        dw = rw * s; dh = rh * s;
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
    }
    dx = (ww - dw) / 2; dy = (wh - dh) / 2;
}

/* the part of the remote picture that changed */
static void x_picture(const uint16_t *px, int w, int h, int stride, int x0, int y0, int x1, int y1)
{
    if (!im || !px) return;
    if (overlay || w != rw || h != rh) {
        if (overlay && shape) XDefineCursor(dpy, win, shape);
        overlay = 0;
        rw = w; rh = h;
        place();
        memset(im->data, 0, (size_t)im->bytes_per_line * wh);
        XClearWindow(dpy, win);
        x0 = y0 = 0; x1 = w; y1 = h;
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    if (x1 <= x0 || y1 <= y0) return;
    int bpp32 = im->bits_per_pixel == 32, a = x0, b = y0, c = x1, d = y1;
    if (dw == rw && dh == rh) {
        for (int y = y0; y < y1; y++) {
            const uint16_t *s = px + (size_t)y * stride;
            char *o = im->data + (size_t)(y + dy) * im->bytes_per_line;
            if (bpp32) for (int x = x0; x < x1; x++) ((uint32_t *)o)[x + dx] = rgb32(s[x]);
            else memcpy(o + (x0 + dx) * 2, s + x0, (size_t)(x1 - x0) * 2);
        }
    } else {
        long fx = ((long)rw << 16) / dw, fy = ((long)rh << 16) / dh;
        a = (long)x0 * dw / rw - 1; b = (long)y0 * dh / rh - 1;
        c = (long)x1 * dw / rw + 2; d = (long)y1 * dh / rh + 2;
        if (a < 0) a = 0;
        if (b < 0) b = 0;
        if (c > dw) c = dw;
        if (d > dh) d = dh;
        for (int y = b; y < d; y++) {
            long sy = y * fy + fy / 2 - 32768;
            if (sy < 0) sy = 0;
            int iy = sy >> 16, v = sy >> 11 & 31;
            const uint16_t *s = px + (size_t)iy * stride, *t = iy + 1 < rh ? s + stride : s;
            char *o = im->data + (size_t)(y + dy) * im->bytes_per_line;
            for (int x = a; x < c; x++) {
                long sx = x * fx + fx / 2 - 32768;
                if (sx < 0) sx = 0;
                int ix = sx >> 16, u = sx >> 11 & 31, jx = ix + 1 < rw ? ix + 1 : ix;
#define SP(p) (((uint32_t)(p) | (uint32_t)(p) << 16) & 0x07e0f81f)
                uint32_t m = (SP(s[ix]) * (32 - u) + SP(s[jx]) * u) >> 5 & 0x07e0f81f;
                uint32_t n = (SP(t[ix]) * (32 - u) + SP(t[jx]) * u) >> 5 & 0x07e0f81f;
                m = (m * (32 - v) + n * v) >> 5 & 0x07e0f81f;
                uint16_t r = m | m >> 16;
                if (bpp32) ((uint32_t *)o)[x + dx] = rgb32(r); else ((uint16_t *)o)[x + dx] = r;
            }
        }
    }
    XShmPutImage(dpy, win, gc, im, a + dx, b + dy, a + dx, b + dy, c - a, d - b, False);
    XSync(dpy, False);              /* the server is done with the memory after this */
}

/* part of the small picture, enlarged; the window underneath keeps its content */
static void small(const uint16_t *px, int stride, int w, int h, int x, int y, int s)
{
    if (ui && (ui->width < w * s || ui->height < h * s)) { XDestroyImage(ui); ui = NULL; }
    if (!ui) {
        ui = XCreateImage(dpy, DefaultVisual(dpy, scr), DefaultDepth(dpy, scr), ZPixmap, 0, NULL, w * s, h * s, 32, 0);
        if (!ui) return;
        if (!(ui->data = malloc((size_t)ui->bytes_per_line * ui->height))) { XDestroyImage(ui); ui = NULL; return; }
    }
    for (int j = 0; j < h * s; j++) {
        const uint16_t *p = px + (size_t)(j / s) * stride;
        char *o = ui->data + (size_t)j * ui->bytes_per_line;
        for (int i = 0; i < w * s; i++)
            if (ui->bits_per_pixel == 32) ((uint32_t *)o)[i] = rgb32(p[i / s]); else ((uint16_t *)o)[i] = p[i / s];
    }
    XPutImage(dpy, win, gc, ui, 0, 0, x, y, w * s, h * s);
    XFlush(dpy);
}

static int scale(void)
{
    int s = ww / fb_w < wh / fb_h ? ww / fb_w : wh / fb_h;
    return s < 1 ? 1 : s > 3 ? 3 : s;
}

static void x_dialog(const uint16_t *px)    /* the whole small screen, from fb_flush() */
{
    int s = scale();
    overlay = 1;
    XUndefineCursor(dpy, win);
    small(px, fb_w, fb_w, fb_h, (ww - fb_w * s) / 2, (wh - fb_h * s) / 2, s);
}

static void x_note(const uint16_t *px, int w, int h)
{
    int s = wh > 500 ? 2 : scale();
    if (w * s > ww) s = 1;
    small(px, fb_w, w, h, (ww - w * s) / 2, wh - h * s - 8, s);
}

static void x_cursor(const uint32_t *argb, int w, int h, int hx, int hy)     /* NULL: the usual arrow */
{
    Cursor old = shape;
    shape = None;
    XRenderPictFormat *f = argb ? XRenderFindStandardFormat(dpy, PictStandardARGB32) : NULL;
    if (f && w > 0 && h > 0) {
        uint32_t *d = malloc((size_t)w * h * 4);
        if (d) for (int i = 0; i < w * h; i++) {    /* X wants the colours multiplied by alpha */
            uint32_t p = argb[i], al = p >> 24;
            d[i] = al << 24 | (p >> 16 & 255) * al / 255 << 16 | (p >> 8 & 255) * al / 255 << 8 | (p & 255) * al / 255;
        }
        XImage *m = d ? XCreateImage(dpy, NULL, 32, ZPixmap, 0, (char *)d, w, h, 32, 0) : NULL;
        if (m) {
            Pixmap pm = XCreatePixmap(dpy, win, w, h, 32);
            GC g = XCreateGC(dpy, pm, 0, NULL);
            XPutImage(dpy, pm, g, m, 0, 0, 0, 0, w, h);
            Picture pic = XRenderCreatePicture(dpy, pm, f, 0, NULL);
            shape = XRenderCreateCursor(dpy, pic, hx < w ? hx : w - 1, hy < h ? hy : h - 1);
            XRenderFreePicture(dpy, pic);
            XFreeGC(dpy, g);
            XFreePixmap(dpy, pm);
            XDestroyImage(m);
        } else free(d);
    }
    if (shape) XDefineCursor(dpy, win, shape); else XUndefineCursor(dpy, win);
    if (old) XFreeCursor(dpy, old);
}

static void x_fullscreen(void)
{
    XEvent e = {0};
    full = !full;
    e.xclient.type = ClientMessage;
    e.xclient.window = win;
    e.xclient.message_type = a_state;
    e.xclient.format = 32;
    e.xclient.data.l[0] = full;
    e.xclient.data.l[1] = a_full;
    e.xclient.data.l[3] = 1;
    XSendEvent(dpy, RootWindow(dpy, scr), False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
    XFlush(dpy);
}

static int key_of(XKeyEvent *e, int *mods)
{
    char s[16];
    KeySym k = NoSymbol;
    static const struct { KeySym s; int k; } t[] = {
        {XK_Return, '\r'}, {XK_KP_Enter, '\r'}, {XK_Tab, '\t'}, {XK_ISO_Left_Tab, '\t'}, {XK_Escape, 27}, {XK_BackSpace, 127},
        {XK_Up, K_UP}, {XK_Down, K_DOWN}, {XK_Left, K_LEFT}, {XK_Right, K_RIGHT}, {XK_Home, K_HOME}, {XK_End, K_END},
        {XK_Prior, K_PGUP}, {XK_Next, K_PGDN}, {XK_Insert, K_INS}, {XK_Delete, K_DEL}, {XK_Help, K_HELP},
        {XK_KP_Up, K_UP}, {XK_KP_Down, K_DOWN}, {XK_KP_Left, K_LEFT}, {XK_KP_Right, K_RIGHT}, {XK_KP_Home, K_HOME},
        {XK_KP_End, K_END}, {XK_KP_Prior, K_PGUP}, {XK_KP_Next, K_PGDN}, {XK_KP_Insert, K_INS}, {XK_KP_Delete, K_DEL},
        {XK_KP_Multiply, '*'}, {XK_KP_Add, '+'}, {XK_KP_Subtract, '-'}, {XK_KP_Divide, '/'}, {XK_KP_Decimal, '.'},
    };
    *mods = (e->state & ShiftMask ? M_SHIFT : 0) | (e->state & ControlMask ? M_CTRL : 0) | (e->state & Mod1Mask ? M_ALT : 0) |
            (e->state & Mod4Mask ? M_META : 0);
    if (e->keycode == 138 + 8) return K_HELP;
    e->state &= ~(ControlMask | Mod1Mask | Mod4Mask);
    XLookupString(e, s, sizeof s, &k, NULL);
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) if (t[i].s == k) return t[i].k;
    if (k >= XK_F1 && k <= XK_F12) return K_F1 + (int)(k - XK_F1);
    if (k >= XK_KP_0 && k <= XK_KP_9) return '0' + (int)(k - XK_KP_0);
    if ((k >= 0x20 && k < 0x7f) || (k >= 0xa0 && k < 0x100)) return (int)k;
    if (k > 0x01000000 && k < 0x01010000) return (int)(k & 0xffff);
    return K_NONE;
}

static void at(int x, int y, int *ox, int *oy)
{
    x = dw ? (x - dx) * rw / dw : 0;
    y = dh ? (y - dy) * rh / dh : 0;
    *ox = x < 0 ? 0 : x >= rw ? rw - 1 : x;
    *oy = y < 0 ? 0 : y >= rh ? rh - 1 : y;
}

/* handles what is waiting; the keys go to out */
static int x_events(struct keyev *out, int max)
{
    static int held;
    int n = 0, moved = 0, mx = 0, my = 0, x, y;
    while (n < max && XPending(dpy)) {
        XEvent e;
        XNextEvent(dpy, &e);
        if (e.type != MotionNotify && moved) { moved = 0; if (!overlay) sess_mouse(mx, my, held, 0); }
        switch (e.type) {
        case KeyPress: {
            int mods, k = key_of(&e.xkey, &mods);
            if (k) out[n++] = (struct keyev){ .key = k, .mods = mods, .val = 1 };
            break;
        }
        case MotionNotify: at(e.xmotion.x, e.xmotion.y, &mx, &my); moved = 1; break;    /* only the last one counts */
        case ButtonPress: case ButtonRelease: {
            int b = e.xbutton.button, press = e.type == ButtonPress;
            if (overlay && press) break;
            at(e.xbutton.x, e.xbutton.y, &x, &y);
            if (b == 4 || b == 5) { if (press) sess_wheel(x, y, b == 4); break; }
            if (b > 3) break;
            int bit = 1 << (b - 1), now = press ? held | bit : held & ~bit;
            if (now != held) { held = now; sess_mouse(x, y, held, bit); }
            break;
        }
        case ConfigureNotify:
            if (e.xconfigure.width == ww && e.xconfigure.height == wh) break;
            ww = e.xconfigure.width; wh = e.xconfigure.height;
            if (new_image() < 0) { sess_window_closed(); break; }
            if (rw) place();
            memset(im->data, 0, (size_t)im->bytes_per_line * wh);
            XClearWindow(dpy, win);
            sess_window(ww, wh);
            break;
        case Expose: if (!e.xexpose.count) sess_window(0, 0); break;
        case ClientMessage: if ((Atom)e.xclient.data.l[0] == del) sess_window_closed(); break;
        }
    }
    if (moved && !overlay) sess_mouse(mx, my, held, 0);
    return n;
}

static int x_waiting(void) { XFlush(dpy); return XEventsQueued(dpy, QueuedAlready); }

const struct xwin zr_xwin = { x_open, x_size, x_fd, x_waiting, x_events, x_picture, x_dialog, x_note, x_cursor, x_fullscreen };

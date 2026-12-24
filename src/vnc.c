/* VNC through libvncclient, asking the server for RGB565 so nothing is converted here. */
#include <rfb/rfbclient.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "zr.h"

static rfbClient *cl;
static struct host *H;
static int asked;           /* the server wanted a password: a failure means it was wrong */
static char last_err[160];

static void log_err(const char *f, ...)
{
    va_list a;
    va_start(a, f);
    vsnprintf(last_err, sizeof last_err, f, a);
    va_end(a);
    last_err[strcspn(last_err, "\n")] = 0;
    if (getenv("ZR_DEBUG")) fprintf(stderr, "vnc: %s\n", last_err);
}
static void log_none(const char *f, ...) {}

static rfbBool alloc_fb(rfbClient *c)
{
    size_t n = (size_t)c->width * c->height * 2;
    if (!n || n > 64u << 20) return FALSE;
    uint8_t *p = calloc(1, n);
    if (!p) return FALSE;
    free(c->frameBuffer);
    c->frameBuffer = p;
    sess_screen((uint16_t *)p, c->width, c->height, c->width);
    return TRUE;
}

static void got_update(rfbClient *c, int x, int y, int w, int h) { sess_dirty(x, y, w, h); }

static char *password(void)
{
    asked = 1;
    if (!*H->pass) {
        char *p = sess_ask("Mật khẩu VNC:", 1);
        if (p) snprintf(H->pass, sizeof H->pass, "%s", p);
        free(p);
    }
    return strdup(H->pass);
}

static char *get_password(rfbClient *c) { return password(); }

static rfbCredential *get_cred(rfbClient *c, int type)
{
    if (type != rfbCredentialTypeUser) return NULL;     /* no client certificates */
    rfbCredential *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    if (!*H->user) {
        char *u = sess_ask("User:", 0);
        if (u) snprintf(H->user, sizeof H->user, "%s", u);
        free(u);
    }
    r->userCredential.username = strdup(H->user);
    r->userCredential.password = password();
    return r;
}

static void cut_text(rfbClient *c, const char *s, int n) { if (n > 0 && n < CLIP_MAX) clip_add(s, n); }

static void cut_latin1(rfbClient *c, const char *s, int n)
{
    if (n <= 0 || n > CLIP_MAX / 2) return;
    char *o = malloc(n * 2);
    int l = 0;
    if (!o) return;
    for (int i = 0; i < n; i++) {
        unsigned char ch = s[i];
        if (ch < 0x80) o[l++] = ch;
        else { o[l++] = 0xC0 | ch >> 6; o[l++] = 0x80 | (ch & 63); }
    }
    clip_add(o, l);
    free(o);
}

static int c_connect(struct host *h, char *err, int n)
{
    H = h;
    asked = 0;
    *last_err = 0;
    rfbClientLog = log_none;
    rfbClientErr = log_err;
    if (!(cl = rfbGetClient(5, 3, 2))) return -1;
    cl->format.bitsPerPixel = 16; cl->format.depth = 16; cl->format.trueColour = TRUE;
    cl->format.redShift = 11; cl->format.redMax = 31;
    cl->format.greenShift = 5; cl->format.greenMax = 63;
    cl->format.blueShift = 0; cl->format.blueMax = 31;
    cl->MallocFrameBuffer = alloc_fb;
    cl->canHandleNewFBSize = TRUE;
    cl->GotFrameBufferUpdate = got_update;
    cl->GetPassword = get_password;
    cl->GetCredential = get_cred;
    cl->GotXCutText = cut_latin1;
    cl->GotXCutTextUTF8 = cut_text;
    cl->appData.encodingsString = "tight zrle copyrect ultra hextile zlib corre rre raw";
    cl->appData.compressLevel = 6;
    cl->appData.qualityLevel = 6;
    cl->appData.useRemoteCursor = TRUE;         /* the pointer is drawn here */
    cl->appData.shareDesktop = TRUE;
    cl->connectTimeout = 10;
    free(cl->serverHost);
    cl->serverHost = strdup(h->addr);
    cl->serverPort = host_port(h);
    if (rfbInitClient(cl, NULL, NULL)) return 0;    /* on failure the client is already freed */
    cl = NULL;
    if (asked) return -2;
    if (*last_err && !strstr(last_err, "ConnectClient") && !strstr(last_err, "connect to")) snprintf(err, n, "%s", last_err);
    else snprintf(err, n, "Không vào được %s cổng %d. Máy đó đã bật VNC chưa?", h->addr, host_port(h));
    return -1;
}

static int c_fds(int *fds, int max) { fds[0] = cl->sock; return 1; }
static int c_pending(void) { return cl->buffered > 0; }

static int c_pump(char *err, int n)
{
    for (int i = 0; i < 20; i++) {      /* a few messages, then let the screen catch up */
        int r = cl->buffered > 0 ? 1 : WaitForMessage(cl, 0);
        if (r < 0) return -1;
        if (!r) return 0;
        if (!HandleRFBServerMessage(cl)) return -1;
    }
    return 0;
}

static void mods_send(int down, int m)
{
    if (m & M_CTRL) SendKeyEvent(cl, 0xffe3, down);
    if (m & M_ALT) SendKeyEvent(cl, 0xffe9, down);
    if (m & M_META) SendKeyEvent(cl, 0xffeb, down);
    if (m & M_SHIFT) SendKeyEvent(cl, 0xffe1, down);
}

static void c_key(int k, int mods)
{
    uint32_t s = 0;
    int shift;
    switch (k) {
    case '\r': s = 0xff0d; break;
    case '\t': s = 0xff09; break;
    case 27: s = 0xff1b; break;
    case 127: s = 0xff08; break;
    case K_UP: s = 0xff52; break;
    case K_DOWN: s = 0xff54; break;
    case K_LEFT: s = 0xff51; break;
    case K_RIGHT: s = 0xff53; break;
    case K_HOME: s = 0xff50; break;
    case K_END: s = 0xff57; break;
    case K_PGUP: s = 0xff55; break;
    case K_PGDN: s = 0xff56; break;
    case K_INS: s = 0xff63; break;
    case K_DEL: s = 0xffff; break;
    case K_META: s = 0xffeb; break;
    }
    if (k >= K_F1 && k <= K_F12) s = 0xffbe + (k - K_F1);
    if (!s && k >= ' ' && k < 0x10000) {
        if (us_key(k, &shift)) mods = (mods & ~M_SHIFT) | (shift ? M_SHIFT : 0);
        else mods &= ~M_SHIFT;
        s = k < 0x100 ? (uint32_t)k : 0x01000000u | k;
    }
    if (!s) return;
    mods_send(1, mods);
    SendKeyEvent(cl, s, TRUE);
    SendKeyEvent(cl, s, FALSE);
    mods_send(0, mods);
}

static int held;
static void c_mouse(int x, int y, int b, int changed) { held = b; SendPointerEvent(cl, x, y, b); }
static void c_wheel(int x, int y, int up)
{
    SendPointerEvent(cl, x, y, held | (up ? 8 : 16));
    SendPointerEvent(cl, x, y, held);
}
static void c_refresh(void) { SendFramebufferUpdateRequest(cl, 0, 0, cl->width, cl->height, FALSE); }
static void c_close(void) { rfbClientCleanup(cl); }

const struct backend zr_backend = {
    c_connect, c_fds, c_pending, c_pump, c_key, c_mouse, c_wheel, c_refresh, c_close,
};

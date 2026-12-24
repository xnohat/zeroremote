/* VNC through libvncclient, asking the server for RGB565 so nothing is converted here. */
#include <arpa/inet.h>
#include <rfb/rfbclient.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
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

static void got_cursor(rfbClient *c, int hx, int hy, int w, int h, int bpp)
{
    uint32_t *o = bpp == 2 && w > 0 && h > 0 && w <= 256 && h <= 256 && c->rcSource && c->rcMask ? calloc((size_t)w * h, 4) : NULL;
    if (!o) return;
    for (int i = 0; i < w * h; i++) {
        unsigned v = ((uint16_t *)c->rcSource)[i];
        if (c->rcMask[i]) o[i] = 0xff000000u | (v >> 11) * 255 / 31 << 16 | (v >> 5 & 63) * 255 / 63 << 8 | (v & 31) * 255 / 31;
    }
    sess_cursor(o, w, h, hx, hy);
    free(o);
}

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

/* ---- clipboard ----
 * libvncclient 0.9.15 only understands clipboard text that is pushed at it. TigerVNC and others
 * announce new text (notify) and wait to be asked, so these messages are read here instead. */
static char *out, *last;    /* waiting to be sent; the text offered most recently */
static int outlen, lastlen;
static long out_since;

static int ext_send(uint32_t flags, const uint32_t *extra)
{
    rfbClientCutTextMsg m = { .type = rfbClientCutText };
    uint32_t b[2] = { htonl(flags), extra ? htonl(*extra) : 0 };
    int n = extra ? 8 : 4;
    m.length = htonl((uint32_t)-n);
    return WriteToRFBServer(cl, (char *)&m, sz_rfbClientCutTextMsg) && WriteToRFBServer(cl, (char *)b, n);
}

static void ext_text(uint8_t *d, uint32_t n)    /* zlib stream: size, text with a final 0 */
{
    enum { MAX = CLIP_MAX * 2 };                /* room for CR LF line ends */
    uint8_t *t = malloc(MAX + 4);
    z_stream z = { .next_in = d, .avail_in = n, .next_out = t, .avail_out = MAX + 4 };
    if (!t || inflateInit(&z) != Z_OK) { free(t); return; }
    int r = inflate(&z, Z_SYNC_FLUSH);
    uint32_t got = z.total_out, size;
    inflateEnd(&z);
    if ((r == Z_OK || r == Z_STREAM_END || r == Z_BUF_ERROR) && got >= 4) {
        memcpy(&size, t, 4);
        size = ntohl(size);
        if (size > got - 4) sess_toast("Clipboard bên kia quá lớn, bỏ qua");
        else {
            uint32_t w = 0;
            char *s = (char *)t + 4;
            for (uint32_t i = 0; i < size && s[i]; i++) if (s[i] != '\r' || i + 1 >= size || s[i + 1] != '\n') s[w++] = s[i];
            if (w > CLIP_MAX) sess_toast("Clipboard bên kia quá lớn, bỏ qua");
            else sess_clip(s, w);
        }
    }
    free(t);
}

static void latin1_text(const uint8_t *s, uint32_t n)
{
    char *o = malloc(n * 2 + 1);
    int l = 0;
    if (!o) return;
    for (uint32_t i = 0; i < n; i++) {
        if (s[i] < 0x80) o[l++] = s[i];
        else { o[l++] = 0xC0 | s[i] >> 6; o[l++] = 0x80 | (s[i] & 63); }
    }
    if (l <= CLIP_MAX) sess_clip(o, l);
    free(o);
}

/* the message type is already read */
static int cut_message(void)
{
    uint8_t h[7];
    uint32_t n, f = 0;
    if (!ReadFromRFBServer(cl, (char *)h, 7)) return 0;
    memcpy(&n, h + 3, 4);
    n = ntohl(n);
    int ext = (int32_t)n < 0;
    if (ext) n = -n;
    if (n > 4u << 20) return 0;
    uint8_t *d = malloc(n + 1);
    if (!d || !ReadFromRFBServer(cl, (char *)d, n)) { free(d); return 0; }
    int ok = 1;
    if (!ext) latin1_text(d, n);
    else if (n >= 4) {
        memcpy(&f, d, 4);
        f = ntohl(f);
        if (f & rfbExtendedClipboard_Caps) {
            uint32_t max = CLIP_MAX;            /* larger text is only announced */
            cl->extendedClipboardServerCapabilities = rfbExtendedClipboard_Text;
            ok = ext_send(rfbExtendedClipboard_Caps | rfbExtendedClipboard_Text | rfbExtendedClipboard_Request |
                          rfbExtendedClipboard_Notify | rfbExtendedClipboard_Provide, &max);
        } else if (f & rfbExtendedClipboard_Provide) {
            if (f & rfbExtendedClipboard_Text) ext_text(d + 4, n - 4);
        } else if (f & rfbExtendedClipboard_Notify) {
            if (f & rfbExtendedClipboard_Text) ok = ext_send(rfbExtendedClipboard_Request | rfbExtendedClipboard_Text, NULL);
        } else if (f & rfbExtendedClipboard_Request) {
            if (last) ok = SendClientCutTextUTF8(cl, last, lastlen);
        } else if (f & rfbExtendedClipboard_Peek)
            ok = ext_send(rfbExtendedClipboard_Notify | (last ? rfbExtendedClipboard_Text : 0), NULL);
    }
    free(d);
    return ok;
}

/* one message from the server */
static int message(void)
{
    char type;
    if (!ReadFromRFBServer(cl, &type, 1)) return 0;
    if (type == rfbServerCutText) return cut_message();
    cl->bufoutptr--;            /* not ours: put the byte back, it still is in the buffer */
    cl->buffered++;
    return HandleRFBServerMessage(cl);
}

static void no_text(rfbClient *c, const char *s, int n) {}  /* makes the library ask for the extension */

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
    cl->GotCursorShape = got_cursor;
    cl->GetPassword = get_password;
    cl->GetCredential = get_cred;
    cl->GotXCutTextUTF8 = no_text;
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

/* Old servers only take Latin-1. Newer ones say after the connection is up that they take
 * UTF-8, so text with other letters waits a moment for that. */
static void clip_flush(void)
{
    if (!out) return;
    if (cl->extendedClipboardServerCapabilities) SendClientCutTextUTF8(cl, out, outlen);
    else {
        char *l1 = malloc(outlen + 1);
        int n = 0, fits = 1;
        for (const char *p = out; l1 && p < out + outlen;) {
            uint32_t c;
            p = utf8_next(p, &c);
            if (c > 0xFF) { fits = 0; break; }
            l1[n++] = c;
        }
        if (l1 && fits) SendClientCutText(cl, l1, n);
        free(l1);
        if (!fits) {
            if (now_ms() - out_since < 3000) return;
            sess_toast("VNC này không nhận chữ có dấu: Alt+V");
        }
    }
    free(last);
    last = out;
    lastlen = outlen;
    out = NULL;
}

static void c_clip(const char *s, int n)
{
    free(out);
    if (!(out = malloc(n + 1))) return;
    memcpy(out, s, n);
    out[n] = 0;
    outlen = n;
    out_since = now_ms();
}

static int c_pump(char *err, int n)
{
    clip_flush();
    for (int i = 0; i < 20; i++) {      /* a few messages, then let the screen catch up */
        int r = cl->buffered > 0 ? 1 : WaitForMessage(cl, 0);
        if (r < 0) return -1;
        if (!r) return 0;
        if (!message()) return -1;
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
    c_connect, c_fds, c_pending, c_pump, c_key, c_mouse, c_wheel, c_clip, NULL, NULL, NULL, NULL, c_refresh, c_close,
};

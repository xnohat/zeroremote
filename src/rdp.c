/* RDP through FreeRDP 3: 16-bit colour, classic bitmap updates, no channels. That keeps
 * memory and CPU low; servers that insist on the graphics pipeline are not supported. */
#include <freerdp/freerdp.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/input.h>
#include <freerdp/scancode.h>
#include <freerdp/settings.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <winpr/synch.h>
#include "zr.h"

static freerdp *in;

static BOOL begin_paint(rdpContext *c)
{
    c->gdi->primary->hdc->hwnd->invalid->null = TRUE;
    c->gdi->primary->hdc->hwnd->ninvalid = 0;
    return TRUE;
}

static BOOL end_paint(rdpContext *c)
{
    HGDI_RGN r = c->gdi->primary->hdc->hwnd->invalid;
    if (!r->null) sess_dirty(r->x, r->y, r->w, r->h);
    return TRUE;
}

static void screen(rdpGdi *g) { sess_screen((uint16_t *)g->primary_buffer, g->width, g->height, g->stride / 2); }

static BOOL desktop_resize(rdpContext *c)
{
    rdpSettings *s = c->settings;
    if (!gdi_resize(c->gdi, freerdp_settings_get_uint32(s, FreeRDP_DesktopWidth),
                    freerdp_settings_get_uint32(s, FreeRDP_DesktopHeight))) return FALSE;
    screen(c->gdi);
    return TRUE;
}

static BOOL post_connect(freerdp *i)
{
    if (!gdi_init(i, PIXEL_FORMAT_RGB16)) return FALSE;
    i->context->update->BeginPaint = begin_paint;
    i->context->update->EndPaint = end_paint;
    i->context->update->DesktopResize = desktop_resize;
    screen(i->context->gdi);
    return TRUE;
}

static void post_disconnect(freerdp *i) { gdi_free(i); }

/* first contact: remember the certificate (like ssh accept-new); a changed one is asked about */
static DWORD verify(freerdp *i, const char *host, UINT16 port, const char *cn, const char *subject,
                    const char *issuer, const char *fp, DWORD flags)
{
    return 1;
}

static DWORD verify_changed(freerdp *i, const char *host, UINT16 port, const char *cn, const char *subject,
                            const char *issuer, const char *fp, const char *osub, const char *oiss,
                            const char *ofp, DWORD flags)
{
    char m[300];
    snprintf(m, sizeof m, "Chứng chỉ của %s đã ĐỔI so với lần trước. Windows tự đổi vài tháng một lần, "
             "nhưng cũng có thể có người giả máy này.", host);
    return sess_confirm(m) ? 1 : 0;
}

static void drop_instance(void)
{
    if (!in) return;
    freerdp_context_free(in);
    freerdp_free(in);
    in = NULL;
}

static int c_connect(struct host *h, char *err, int n)
{
    if (!getenv("ZR_DEBUG")) setenv("WLOG_LEVEL", "OFF", 1);
    drop_instance();
    if (!*h->user) {
        char *u = sess_ask("User (có thể là MIEN\\user):", 0);
        if (!u) return -1;
        snprintf(h->user, sizeof h->user, "%s", u);
        free(u);
    }
    if (!*h->pass) {
        char *p = sess_ask("Mật khẩu:", 1);
        if (!p) return -1;
        snprintf(h->pass, sizeof h->pass, "%s", p);
        free(p);
    }
    if (!(in = freerdp_new())) return -1;
    in->ContextSize = sizeof(rdpContext);
    in->PostConnect = post_connect;
    in->PostDisconnect = post_disconnect;
    in->VerifyCertificateEx = verify;
    in->VerifyChangedCertificateEx = verify_changed;
    if (!freerdp_context_new(in)) { freerdp_free(in); in = NULL; return -1; }

    rdpSettings *s = in->context->settings;
    char dom[64] = "";
    const char *user = h->user, *bs = strchr(user, '\\');
    if (bs) { snprintf(dom, sizeof dom, "%.*s", (int)(bs - user), user); user = bs + 1; }
    BOOL ok = freerdp_settings_set_string(s, FreeRDP_ServerHostname, h->addr) &&
              freerdp_settings_set_string(s, FreeRDP_Username, user) &&
              freerdp_settings_set_string(s, FreeRDP_Password, h->pass) &&
              (!*dom || freerdp_settings_set_string(s, FreeRDP_Domain, dom)) &&
              freerdp_settings_set_uint32(s, FreeRDP_ServerPort, host_port(h)) &&
              freerdp_settings_set_uint32(s, FreeRDP_DesktopWidth, rdp_sizes[h->size][0]) &&
              freerdp_settings_set_uint32(s, FreeRDP_DesktopHeight, rdp_sizes[h->size][1]) &&
              freerdp_settings_set_uint32(s, FreeRDP_ColorDepth, 16) &&
              freerdp_settings_set_uint32(s, FreeRDP_KeyboardLayout, 0x409) &&
              freerdp_settings_set_uint32(s, FreeRDP_TcpConnectTimeout, 10000);
    if (!ok) { drop_instance(); return -1; }
    freerdp_settings_set_bool(s, FreeRDP_SoftwareGdi, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_SupportGraphicsPipeline, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_RemoteFxCodec, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_NSCodec, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_BitmapCompressionDisabled, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_CompressionEnabled, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_FastPathOutput, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_UnicodeInput, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_AudioPlayback, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_DisableWallpaper, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_DisableFullWindowDrag, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_DisableMenuAnims, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_DisableThemes, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_AllowFontSmoothing, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_AutoReconnectionEnabled, FALSE);

    if (freerdp_connect(in)) return 0;
    UINT32 e = freerdp_get_last_error(in->context);
    int rc = -1;
    switch (e) {
    case FREERDP_ERROR_AUTHENTICATION_FAILED: case FREERDP_ERROR_CONNECT_LOGON_FAILURE:
    case FREERDP_ERROR_CONNECT_WRONG_PASSWORD: case FREERDP_ERROR_CONNECT_NO_OR_MISSING_CREDENTIALS:
        rc = -2; break;
    case FREERDP_ERROR_DNS_NAME_NOT_FOUND: case FREERDP_ERROR_DNS_ERROR:
        snprintf(err, n, "Không tìm thấy máy \"%s\"", h->addr); break;
    case FREERDP_ERROR_CONNECT_FAILED: case FREERDP_ERROR_CONNECT_TRANSPORT_FAILED:
        snprintf(err, n, "Không vào được %s cổng %d. Máy đó đã bật và cho phép Remote Desktop chưa?",
                 h->addr, host_port(h)); break;
    case FREERDP_ERROR_CONNECT_ACCOUNT_LOCKED_OUT: snprintf(err, n, "Tài khoản đang bị khoá"); break;
    case FREERDP_ERROR_CONNECT_PASSWORD_EXPIRED: case FREERDP_ERROR_CONNECT_PASSWORD_MUST_CHANGE:
        snprintf(err, n, "Mật khẩu đã hết hạn, cần đổi trên máy đó"); break;
    default: snprintf(err, n, "%s", freerdp_get_last_error_string(e));
    }
    drop_instance();
    return rc;
}

static int c_fds(int *fds, int max)
{
    HANDLE ev[32];
    int n = 0;
    DWORD c = freerdp_get_event_handles(in->context, ev, 32);
    for (DWORD i = 0; i < c && n < max; i++) {
        int fd = GetEventFileDescriptor(ev[i]);
        if (fd >= 0) fds[n++] = fd;
    }
    return n;
}

static int c_pending(void) { return 0; }

static int c_pump(char *err, int n)
{
    if (freerdp_check_event_handles(in->context) && !freerdp_shall_disconnect_context(in->context)) return 0;
    UINT32 e = freerdp_get_last_error(in->context);
    if (e != FREERDP_ERROR_SUCCESS) snprintf(err, n, "%s", freerdp_get_last_error_string(e));
    return -1;
}

static void sc_send(int down, UINT32 code) { freerdp_input_send_keyboard_event_ex(in->context->input, down, FALSE, code); }

static void mods_send(int down, int m)
{
    if (m & M_CTRL) sc_send(down, RDP_SCANCODE_LCONTROL);
    if (m & M_ALT) sc_send(down, RDP_SCANCODE_LMENU);
    if (m & M_META) sc_send(down, RDP_SCANCODE_LWIN);
    if (m & M_SHIFT) sc_send(down, RDP_SCANCODE_LSHIFT);
}

static void c_key(int k, int mods)
{
    static const UINT32 fk[12] = {
        RDP_SCANCODE_F1, RDP_SCANCODE_F2, RDP_SCANCODE_F3, RDP_SCANCODE_F4, RDP_SCANCODE_F5, RDP_SCANCODE_F6,
        RDP_SCANCODE_F7, RDP_SCANCODE_F8, RDP_SCANCODE_F9, RDP_SCANCODE_F10, RDP_SCANCODE_F11, RDP_SCANCODE_F12,
    };
    UINT32 c = 0;
    int shift;
    switch (k) {
    case '\r': c = RDP_SCANCODE_RETURN; break;
    case '\t': c = RDP_SCANCODE_TAB; break;
    case 27: c = RDP_SCANCODE_ESCAPE; break;
    case 127: c = RDP_SCANCODE_BACKSPACE; break;
    case K_UP: c = RDP_SCANCODE_UP; break;
    case K_DOWN: c = RDP_SCANCODE_DOWN; break;
    case K_LEFT: c = RDP_SCANCODE_LEFT; break;
    case K_RIGHT: c = RDP_SCANCODE_RIGHT; break;
    case K_HOME: c = RDP_SCANCODE_HOME; break;
    case K_END: c = RDP_SCANCODE_END; break;
    case K_PGUP: c = RDP_SCANCODE_PRIOR; break;
    case K_PGDN: c = RDP_SCANCODE_NEXT; break;
    case K_INS: c = RDP_SCANCODE_INSERT; break;
    case K_DEL: c = RDP_SCANCODE_DELETE; break;
    case K_META: c = RDP_SCANCODE_LWIN; break;
    }
    if (k >= K_F1 && k <= K_F12) c = fk[k - K_F1];
    if (!c && (c = us_key(k, &shift))) mods = (mods & ~M_SHIFT) | (shift ? M_SHIFT : 0);
    if (c) {
        mods_send(1, mods);
        sc_send(1, c);
        sc_send(0, c);
        mods_send(0, mods);
    } else if (k >= 0xA0 && k < 0x10000) {      /* no key for it: Vietnamese and the like */
        freerdp_input_send_unicode_keyboard_event(in->context->input, 0, k);
        freerdp_input_send_unicode_keyboard_event(in->context->input, KBD_FLAGS_RELEASE, k);
    }
}

static void c_mouse(int x, int y, int b, int changed)
{
    static const UINT16 f[3] = { PTR_FLAGS_BUTTON1, PTR_FLAGS_BUTTON3, PTR_FLAGS_BUTTON2 };
    if (!changed) freerdp_input_send_mouse_event(in->context->input, PTR_FLAGS_MOVE, x, y);
    for (int i = 0; i < 3; i++)
        if (changed >> i & 1)
            freerdp_input_send_mouse_event(in->context->input, f[i] | (b >> i & 1 ? PTR_FLAGS_DOWN : 0), x, y);
}

static void c_wheel(int x, int y, int up)
{
    freerdp_input_send_mouse_event(in->context->input,
        up ? PTR_FLAGS_WHEEL | 0x78 : PTR_FLAGS_WHEEL | PTR_FLAGS_WHEEL_NEGATIVE | 0x88, x, y);
}

static void c_refresh(void)
{
    rdpContext *c = in->context;
    RECTANGLE_16 r = { 0, 0, c->gdi->width - 1, c->gdi->height - 1 };
    if (c->update->RefreshRect) c->update->RefreshRect(c, 1, &r);
}

static void c_close(void) { freerdp_disconnect(in); }

const struct backend zr_backend = {
    c_connect, c_fds, c_pending, c_pump, c_key, c_mouse, c_wheel, c_refresh, c_close,
};

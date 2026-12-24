/* RDP through FreeRDP 3: 16-bit colour, classic bitmap updates, and only the channels for
 * the clipboard (text), one shared folder and sound. That keeps
 * memory and CPU low; servers that insist on the graphics pipeline are not supported. */
#include <freerdp/addin.h>
#include <freerdp/channels/cliprdr.h>
#include <freerdp/client.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/cliprdr.h>
#include <freerdp/client/cmdline.h>
#include <freerdp/event.h>
#include <freerdp/freerdp.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/input.h>
#include <freerdp/scancode.h>
#include <freerdp/settings.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <winpr/string.h>
#include <winpr/synch.h>
#include <winpr/user.h>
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

/* ---- clipboard: Unicode text both ways ---- */
static CliprdrClientContext *cb;
static int cb_ready;
static WCHAR *out;          /* what this side offers, with CR LF line ends and a final 0 */
static size_t outlen;       /* characters, the 0 included */

static UINT offer(void)
{
    CLIPRDR_FORMAT f = { CF_UNICODETEXT, NULL };
    CLIPRDR_FORMAT_LIST l = { 0 };
    l.common.msgType = CB_FORMAT_LIST;
    l.numFormats = out ? 1 : 0;
    l.formats = &f;
    return cb->ClientFormatList(cb, &l);
}

static UINT cb_monitor_ready(CliprdrClientContext *c, const CLIPRDR_MONITOR_READY *m)
{
    CLIPRDR_GENERAL_CAPABILITY_SET g = { CB_CAPSTYPE_GENERAL, CB_CAPSTYPE_GENERAL_LEN,
                                         CB_CAPS_VERSION_2, CB_USE_LONG_FORMAT_NAMES };
    CLIPRDR_CAPABILITIES caps = { 0 };
    caps.common.msgType = CB_CLIP_CAPS;
    caps.cCapabilitiesSets = 1;
    caps.capabilitySets = (CLIPRDR_CAPABILITY_SET *)&g;
    UINT rc = c->ClientCapabilities(c, &caps);
    if (rc) return rc;
    cb_ready = 1;
    return offer();
}

static UINT cb_server_formats(CliprdrClientContext *c, const CLIPRDR_FORMAT_LIST *l)
{
    CLIPRDR_FORMAT_LIST_RESPONSE r = { 0 };
    r.common.msgType = CB_FORMAT_LIST_RESPONSE;
    r.common.msgFlags = CB_RESPONSE_OK;
    UINT rc = c->ClientFormatListResponse(c, &r);
    for (UINT32 i = 0; !rc && i < l->numFormats; i++) {
        if (l->formats[i].formatId != CF_UNICODETEXT) continue;
        CLIPRDR_FORMAT_DATA_REQUEST q = { 0 };
        q.common.msgType = CB_FORMAT_DATA_REQUEST;
        q.requestedFormatId = CF_UNICODETEXT;
        return c->ClientFormatDataRequest(c, &q);
    }
    return rc;
}

static UINT cb_server_wants(CliprdrClientContext *c, const CLIPRDR_FORMAT_DATA_REQUEST *q)
{
    CLIPRDR_FORMAT_DATA_RESPONSE r = { 0 };
    int ok = out && q->requestedFormatId == CF_UNICODETEXT;
    r.common.msgType = CB_FORMAT_DATA_RESPONSE;
    r.common.msgFlags = ok ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
    r.common.dataLen = ok ? outlen * sizeof *out : 0;
    r.requestedFormatData = ok ? (const BYTE *)out : NULL;
    return c->ClientFormatDataResponse(c, &r);
}

static UINT cb_server_data(CliprdrClientContext *c, const CLIPRDR_FORMAT_DATA_RESPONSE *r)
{
    size_t n = r->common.dataLen / sizeof(WCHAR), len = 0;
    if (!(r->common.msgFlags & CB_RESPONSE_OK) || !r->requestedFormatData || !n) return CHANNEL_RC_OK;
    if (n > CLIP_MAX) { sess_toast("Clipboard bên kia quá lớn, bỏ qua"); return CHANNEL_RC_OK; }
    char *u = ConvertWCharNToUtf8Alloc((const WCHAR *)r->requestedFormatData, n, &len);
    if (!u) return CHANNEL_RC_OK;
    size_t w = 0;
    for (size_t i = 0; i < len && u[i]; i++) if (u[i] != '\r' || u[i + 1] != '\n') u[w++] = u[i];
    if (w > CLIP_MAX) sess_toast("Clipboard bên kia quá lớn, bỏ qua");
    else sess_clip(u, w);
    free(u);
    return CHANNEL_RC_OK;
}

static void c_clip(const char *s, int n)
{
    char *t = malloc((size_t)n * 2 + 1);
    size_t w = 0, len = 0;
    if (!t) return;
    for (int i = 0; i < n && s[i]; i++) {
        if (s[i] == '\n' && (!i || s[i - 1] != '\r')) t[w++] = '\r';
        t[w++] = s[i];
    }
    t[w] = 0;
    WCHAR *u = ConvertUtf8NToWCharAlloc(t, w, &len);
    free(t);
    if (!u) return;
    free(out);
    out = u;
    outlen = len + 1;           /* the converter leaves a 0 behind the text */
    if (cb && cb_ready) offer();
}

static void channel_up(void *ctx, const ChannelConnectedEventArgs *e)
{
    if (strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME)) return;
    cb = e->pInterface;
    cb_ready = 0;
    cb->MonitorReady = cb_monitor_ready;
    cb->ServerFormatList = cb_server_formats;
    cb->ServerFormatDataRequest = cb_server_wants;
    cb->ServerFormatDataResponse = cb_server_data;
}

static void channel_down(void *ctx, const ChannelDisconnectedEventArgs *e)
{
    if (!strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME)) { cb = NULL; cb_ready = 0; }
}

static BOOL pre_connect(freerdp *i)
{
    PubSub_SubscribeChannelConnected(i->context->pubSub, channel_up);
    PubSub_SubscribeChannelDisconnected(i->context->pubSub, channel_down);
    return TRUE;
}

/* FreeRDP ends the session when the server sends one of these and nobody listens */
static BOOL no_sound(rdpContext *c, const PLAY_SOUND_UPDATE *p) { return TRUE; }
static BOOL no_leds(rdpContext *c, UINT16 flags) { return TRUE; }
static BOOL no_ime(rdpContext *c, UINT16 id, UINT32 state, UINT32 conv) { return TRUE; }

static BOOL post_connect(freerdp *i)
{
    if (!gdi_init(i, PIXEL_FORMAT_RGB16)) return FALSE;
    i->context->update->BeginPaint = begin_paint;
    i->context->update->EndPaint = end_paint;
    i->context->update->DesktopResize = desktop_resize;
    i->context->update->PlaySound = no_sound;
    i->context->update->SetKeyboardIndicators = no_leds;
    i->context->update->SetKeyboardImeStatus = no_ime;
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
    cb = NULL;
    cb_ready = 0;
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
    freerdp_register_addin_provider(freerdp_channels_load_static_addin_entry, 0);
    in->ContextSize = sizeof(rdpClientContext);     /* the channel plugins expect this one */
    in->PreConnect = pre_connect;
    in->LoadChannels = freerdp_client_load_channels;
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
    freerdp_settings_set_bool(s, FreeRDP_AudioPlayback, h->sound == S_HERE);
    freerdp_settings_set_bool(s, FreeRDP_RemoteConsoleAudio, h->sound == S_THERE);
    if (h->sound == S_HERE) {
        /* a buffer of 200 ms: without it every Wi-Fi hiccup drops sound */
        const char *snd[] = { "rdpsnd", "latency:200" };
        if (!freerdp_client_add_static_channel(s, 2, snd) || !freerdp_client_add_dynamic_channel(s, 2, snd))
            sess_toast("Không bật được âm thanh");
    }
    freerdp_settings_set_bool(s, FreeRDP_DisableWallpaper, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_DisableFullWindowDrag, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_DisableMenuAnims, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_DisableThemes, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_AllowFontSmoothing, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_AutoReconnectionEnabled, FALSE);

    /* channel callbacks then run in our thread, from c_pump() */
    freerdp_settings_set_bool(s, FreeRDP_SynchronousStaticChannels, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_RedirectClipboard, TRUE);
    if (h->share) {
        const char *drive[] = { "drive", "Zero", share_dir() };
        freerdp_settings_set_string(s, FreeRDP_ClientHostname, "CardputerZero");
        freerdp_settings_set_bool(s, FreeRDP_DeviceRedirection, TRUE);
        if (!freerdp_client_add_device_channel(s, 3, drive)) sess_toast("Không chia sẻ được ~/Downloads");
    }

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
    c_connect, c_fds, c_pending, c_pump, c_key, c_mouse, c_wheel, c_clip, c_refresh, c_close,
};

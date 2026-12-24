/* RDP through FreeRDP 3: 16-bit colour, classic bitmap updates, and only the channels for
 * the clipboard, one shared folder, sound and microphone. That keeps
 * memory and CPU low; servers that insist on the graphics pipeline are not supported. */
#include <freerdp/addin.h>
#include <freerdp/channels/cliprdr.h>
#include <freerdp/client.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/cliprdr.h>
#include <freerdp/client/cmdline.h>
#include <freerdp/client/disp.h>
#include <freerdp/channels/disp.h>
#include <freerdp/codec/color.h>
#include <freerdp/graphics.h>
#include <freerdp/event.h>
#include <freerdp/freerdp.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/input.h>
#include <freerdp/scancode.h>
#include <freerdp/settings.h>
#include <freerdp/utils/cliprdr_utils.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <winpr/file.h>
#include <winpr/shell.h>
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

/* ---- clipboard: Unicode text and files, both ways ---- */
#define FILES_ID 0xC0F1             /* our number for FileGroupDescriptorW */
#define FILE_FLAGS (CB_STREAM_FILECLIP_ENABLED | CB_FILECLIP_NO_FILE_PATHS | CB_HUGE_FILE_SUPPORT_ENABLED)
static char files_name[] = "FileGroupDescriptorW";
static const struct cfile *mine;    /* files offered to the other side */
static int nmine, listed;           /* listed: the other side has read the current list, so its numbers fit */
static int mine_fd = -1, mine_at;
static UINT32 their_files, want;    /* their number for the format, 0 = none; the data asked for last */
static CliprdrClientContext *cb;
static int cb_ready;
static WCHAR *out;          /* what this side offers, with CR LF line ends and a final 0 */
static size_t outlen;       /* characters, the 0 included */

static UINT offer(void)
{
    CLIPRDR_FORMAT f = { CF_UNICODETEXT, NULL };
    if (nmine) f = (CLIPRDR_FORMAT){ FILES_ID, files_name };
    listed = 0;
    CLIPRDR_FORMAT_LIST l = { 0 };
    l.common.msgType = CB_FORMAT_LIST;
    l.numFormats = out || nmine ? 1 : 0;
    l.formats = &f;
    return cb->ClientFormatList(cb, &l);
}

static UINT cb_monitor_ready(CliprdrClientContext *c, const CLIPRDR_MONITOR_READY *m)
{
    CLIPRDR_GENERAL_CAPABILITY_SET g = { CB_CAPSTYPE_GENERAL, CB_CAPSTYPE_GENERAL_LEN,
                                         CB_CAPS_VERSION_2, CB_USE_LONG_FORMAT_NAMES | FILE_FLAGS };
    CLIPRDR_CAPABILITIES caps = { 0 };
    caps.common.msgType = CB_CLIP_CAPS;
    caps.cCapabilitiesSets = 1;
    caps.capabilitySets = (CLIPRDR_CAPABILITY_SET *)&g;
    UINT rc = c->ClientCapabilities(c, &caps);
    if (rc) return rc;
    cb_ready = 1;
    return offer();
}

static UINT ask_data(UINT32 id)
{
    CLIPRDR_FORMAT_DATA_REQUEST q = { 0 };
    q.common.msgType = CB_FORMAT_DATA_REQUEST;
    q.requestedFormatId = want = id;
    return cb->ClientFormatDataRequest(cb, &q);
}

/* ---- files from the other side: one request at a time, each file into NAME.zrpart first ---- */
#define PIECE (256 * 1024)
#define MAXTOP 1000
static struct {
    int on, fd;
    UINT32 n, i, stream;
    FILEDESCRIPTORW *d;
    UINT64 size, off;
    char dir[300], dst[1400], part[1410], name[1100];
    struct { char *from, *to; } top[MAXTOP];    /* first part of the name there, full path here */
    int ntop;
} G = { .fd = -1 };

static void get_end(const char *err)
{
    if (G.fd >= 0) { close(G.fd); unlink(G.part); }
    G.fd = -1;
    int was = G.on;
    G.on = 0;
    if (was && (!err || G.i)) {
        char *v[MAXTOP];
        struct stat st;
        int k = 0;
        for (int i = 0; i < G.ntop; i++) if (!lstat(G.top[i].to, &st)) v[k++] = G.top[i].to;
        if (k) sess_fetched(v, k);
    }
    if (was && err) sess_fetch_failed(err);
    for (int i = 0; i < G.ntop; i++) { free(G.top[i].from); free(G.top[i].to); }
    G.ntop = 0;
    free(G.d);
    G.d = NULL;
}

/* where entry i goes; NULL when the name could leave the folder */
static const char *get_place(const FILEDESCRIPTORW *f)
{
    size_t len = 0;
    char *u = ConvertWCharNToUtf8Alloc(f->cFileName, ARRAYSIZE(f->cFileName), &len), *rest;
    int k;
    if (!u) return NULL;
    snprintf(G.name, sizeof G.name, "%s", u);
    free(u);
    if (!*G.name || strchr(G.name, '/')) return NULL;
    for (char *p = G.name; *p; p++) if (*p == '\\') *p = '/';
    for (char *p = G.name; ; p++) {
        size_t l = strcspn(p, "/");
        if (!l || (l == 1 && *p == '.') || (l == 2 && p[0] == '.' && p[1] == '.')) return NULL;
        p += l;
        if (!*p) break;
    }
    if ((rest = strchr(G.name, '/'))) *rest++ = 0;
    for (k = 0; k < G.ntop; k++) if (!strcmp(G.top[k].from, G.name)) break;
    if (k == G.ntop) {                          /* never on top of something that is already here */
        char p[1300];
        const char *dot = strrchr(G.name, '.');
        int stem = dot && dot > G.name && !(f->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? (int)(dot - G.name) : (int)strlen(G.name);
        struct stat st;
        if (k == MAXTOP) return NULL;
        snprintf(p, sizeof p, "%s/%s", G.dir, G.name);
        for (int i = 2; lstat(p, &st) == 0 && i < 10000; i++)
            snprintf(p, sizeof p, "%s/%.*s (%d)%s", G.dir, stem, G.name, i, G.name + stem);
        G.top[k].from = strdup(G.name);
        G.top[k].to = strdup(p);
        if (!G.top[k].from || !G.top[k].to) return NULL;
        G.ntop++;
    }
    if (rest) snprintf(G.dst, sizeof G.dst, "%s/%s", G.top[k].to, rest);
    else snprintf(G.dst, sizeof G.dst, "%s", G.top[k].to);
    if (rest) memmove(G.name, strrchr(G.dst, '/') + 1, strlen(strrchr(G.dst, '/')));
    return G.dst;
}

static UINT get_ask(int size_only)
{
    CLIPRDR_FILE_CONTENTS_REQUEST q = { 0 };
    UINT64 left = G.size - G.off;
    q.common.msgType = CB_FILECONTENTS_REQUEST;
    q.streamId = ++G.stream;
    q.listIndex = G.i;
    q.dwFlags = size_only ? FILECONTENTS_SIZE : FILECONTENTS_RANGE;
    q.nPositionLow = size_only ? 0 : (UINT32)G.off;
    q.nPositionHigh = size_only ? 0 : (UINT32)(G.off >> 32);
    q.cbRequested = size_only ? 8 : left < PIECE ? (UINT32)left : PIECE;
    return cb->ClientFileContentsRequest(cb, &q);
}

/* goes on until something has to be asked for */
static UINT get_next(void)
{
    for (; G.i < G.n; G.i++) {
        const FILEDESCRIPTORW *f = &G.d[G.i];
        if (G.fd < 0) {
            const char *p = get_place(f);
            if (!p) { get_end("Bên kia gửi tên file không hợp lệ"); return CHANNEL_RC_OK; }
            for (char *s = G.dst + strlen(G.dir) + 1; (s = strchr(s, '/')); *s++ = '/') { *s = 0; mkdir(G.dst, 0755); }
            if (f->dwFlags & FD_ATTRIBUTES && f->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { mkdir(p, 0755); continue; }
            snprintf(G.part, sizeof G.part, "%s.zrpart", p);
            unlink(G.part);
            G.fd = open(G.part, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
            if (G.fd < 0) { get_end("Không ghi được vào ~/Downloads"); return CHANNEL_RC_OK; }
            G.off = 0;
            G.size = (UINT64)f->nFileSizeHigh << 32 | f->nFileSizeLow;
            if (!(f->dwFlags & FD_FILESIZE)) { G.size = UINT64_MAX; return get_ask(1); }
        }
        if (G.off < G.size) return get_ask(0);
        int bad = close(G.fd);
        G.fd = -1;
        if (bad || rename(G.part, G.dst)) { unlink(G.part); get_end("Ghi file lỗi"); return CHANNEL_RC_OK; }
        sess_progress(0, G.name, G.i + 1, G.n, 1, 1);
    }
    get_end(NULL);
    return CHANNEL_RC_OK;
}

static UINT cb_server_contents(CliprdrClientContext *c, const CLIPRDR_FILE_CONTENTS_RESPONSE *r)
{
    if (!G.on || G.fd < 0 || r->streamId != G.stream) return CHANNEL_RC_OK;     /* stopped meanwhile */
    if (!(r->common.msgFlags & CB_RESPONSE_OK) || (G.off < G.size && !r->cbRequested)) {
        get_end("Bên kia ngừng gửi file");
        return CHANNEL_RC_OK;
    }
    if (G.size == UINT64_MAX) {
        if (r->cbRequested < 8) { get_end("Bên kia không cho biết cỡ file"); return CHANNEL_RC_OK; }
        memcpy(&G.size, r->requestedData, 8);
        return get_next();
    }
    UINT32 n = r->cbRequested;
    if (n > G.size - G.off) n = (UINT32)(G.size - G.off);
    for (UINT32 w = 0; w < n;) {
        ssize_t k = write(G.fd, r->requestedData + w, n - w);
        if (k <= 0) { get_end("Hết chỗ hoặc ghi file lỗi"); return CHANNEL_RC_OK; }
        w += k;
    }
    G.off += n;
    sess_progress(0, G.name, G.i + 1, G.n, G.off, G.size);
    return get_next();
}

static UINT get_list(const CLIPRDR_FORMAT_DATA_RESPONSE *r)
{
    if (!G.on || G.d) return CHANNEL_RC_OK;
    if (!(r->common.msgFlags & CB_RESPONSE_OK) ||
        cliprdr_parse_file_list(r->requestedFormatData, r->common.dataLen, &G.d, &G.n) || !G.n) {
        get_end("Bên kia không đưa danh sách file");
        return CHANNEL_RC_OK;
    }
    G.i = 0;
    return get_next();
}

static int c_fetch(const char *dir)
{
    if (!cb || !cb_ready || !their_files || G.on) return -1;
    snprintf(G.dir, sizeof G.dir, "%s", dir);
    G.on = 1;
    G.i = G.n = 0;
    return ask_data(their_files) ? (G.on = 0, -1) : 0;
}

static void c_fetch_stop(void) { G.on = 0; get_end(NULL); }

/* ---- files from here ---- */
static void mine_close(void) { if (mine_fd >= 0) close(mine_fd); mine_fd = -1; }

static void c_offer(const struct cfile *f, int n)
{
    mine_close();
    mine = f;
    nmine = n;
    free(out);
    out = NULL;
    if (cb && cb_ready) offer();
}

static BYTE *mine_list(UINT32 *len)
{
    FILEDESCRIPTORW *d = calloc(nmine, sizeof *d);
    BYTE *b = NULL;
    for (int i = 0; d && i < nmine; i++) {
        const struct cfile *f = &mine[i];
        UINT64 t = ((UINT64)f->mtime + 11644473600ULL) * 10000000ULL;
        d[i].dwFlags = FD_ATTRIBUTES | FD_FILESIZE | FD_WRITESTIME | FD_PROGRESSUI;
        d[i].dwFileAttributes = f->dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        d[i].ftLastWriteTime.dwLowDateTime = (UINT32)t;
        d[i].ftLastWriteTime.dwHighDateTime = (UINT32)(t >> 32);
        d[i].nFileSizeLow = (UINT32)f->size;
        d[i].nFileSizeHigh = (UINT32)((UINT64)f->size >> 32);
        if (ConvertUtf8ToWChar(f->rel, d[i].cFileName, ARRAYSIZE(d[i].cFileName)) <= 0) {
            sess_toast("Có tên file quá dài, không gửi được");
            free(d);
            return NULL;
        }
        for (WCHAR *w = d[i].cFileName; *w; w++) if (*w == '/') *w = '\\';
    }
    if (d && cliprdr_serialize_file_list_ex(FILE_FLAGS, d, nmine, &b, len)) b = NULL;
    free(d);
    return b;
}

static UINT cb_server_wants_file(CliprdrClientContext *c, const CLIPRDR_FILE_CONTENTS_REQUEST *q)
{
    CLIPRDR_FILE_CONTENTS_RESPONSE r = { 0 };
    BYTE *b = NULL;
    UINT32 n = 0;
    int ok = 0;
    if (listed && q->listIndex < (UINT32)nmine && !mine[q->listIndex].dir) {
        const struct cfile *f = &mine[q->listIndex];
        UINT64 size = f->size, off = (UINT64)q->nPositionHigh << 32 | q->nPositionLow;
        if (q->dwFlags & FILECONTENTS_SIZE) {
            if ((b = malloc(8))) { memcpy(b, &size, 8); n = 8; ok = 1; }
        } else {
            UINT32 cap = q->cbRequested < 4u << 20 ? q->cbRequested : 4u << 20;
            if (mine_fd < 0 || mine_at != (int)q->listIndex) {
                mine_close();
                mine_fd = open(f->path, O_RDONLY | O_CLOEXEC);
                mine_at = q->listIndex;
            }
            if (mine_fd >= 0 && (b = malloc(cap + 1))) {
                ssize_t k = 1;
                while (n < cap && (k = pread(mine_fd, b + n, cap - n, off + n)) > 0) n += k;
                ok = k >= 0;
                if (ok) sess_progress(1, f->rel, q->listIndex + 1, nmine, off + n, size);
                if (off + n >= size) mine_close();
            }
        }
    }
    r.common.msgType = CB_FILECONTENTS_RESPONSE;
    r.common.msgFlags = ok ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
    r.streamId = q->streamId;
    r.cbRequested = ok ? n : 0;
    r.requestedData = b;
    UINT rc = c->ClientFileContentsResponse(c, &r);
    free(b);
    return rc;
}

static UINT cb_server_formats(CliprdrClientContext *c, const CLIPRDR_FORMAT_LIST *l)
{
    CLIPRDR_FORMAT_LIST_RESPONSE r = { 0 };
    r.common.msgType = CB_FORMAT_LIST_RESPONSE;
    r.common.msgFlags = CB_RESPONSE_OK;
    UINT rc = c->ClientFormatListResponse(c, &r);
    their_files = 0;
    for (UINT32 i = 0; i < l->numFormats; i++)
        if (l->formats[i].formatName && !strcmp(l->formats[i].formatName, files_name)) their_files = l->formats[i].formatId;
    if (their_files) { if (!G.on) sess_files(0); return rc; }
    for (UINT32 i = 0; !rc && i < l->numFormats; i++)
        if (l->formats[i].formatId == CF_UNICODETEXT) return ask_data(CF_UNICODETEXT);
    return rc;
}

static UINT cb_server_wants(CliprdrClientContext *c, const CLIPRDR_FORMAT_DATA_REQUEST *q)
{
    CLIPRDR_FORMAT_DATA_RESPONSE r = { 0 };
    if (nmine && q->requestedFormatId == FILES_ID) {
        UINT32 len = 0;
        BYTE *b = mine_list(&len);
        r.common.msgType = CB_FORMAT_DATA_RESPONSE;
        r.common.msgFlags = b ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
        r.common.dataLen = b ? len : 0;
        r.requestedFormatData = b;
        listed = b != NULL;
        UINT rc = c->ClientFormatDataResponse(c, &r);
        free(b);
        return rc;
    }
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
    if (want != CF_UNICODETEXT) return get_list(r);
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
    mine_close();
    nmine = 0;
    outlen = len + 1;           /* the converter leaves a 0 behind the text */
    if (cb && cb_ready) offer();
}

/* ---- desktop size and pointer shapes, for the window in zerodesk ---- */
static DispClientContext *disp;

static void c_resize(int w, int h)
{
    DISPLAY_CONTROL_MONITOR_LAYOUT m = { .Flags = DISPLAY_CONTROL_MONITOR_PRIMARY, .Width = w & ~3, .Height = h & ~1,
                                         .DesktopScaleFactor = 100, .DeviceScaleFactor = 100 };
    if (disp && w >= DISPLAY_CONTROL_MIN_MONITOR_WIDTH && h >= DISPLAY_CONTROL_MIN_MONITOR_HEIGHT)
        disp->SendMonitorLayout(disp, 1, &m);
}

static BOOL ptr_new(rdpContext *c, rdpPointer *p) { return TRUE; }
static void ptr_free(rdpContext *c, rdpPointer *p) {}
static BOOL ptr_default(rdpContext *c) { sess_cursor(NULL, 0, 0, 0, 0); return TRUE; }
static BOOL ptr_null(rdpContext *c)
{
    static const uint32_t none;
    sess_cursor(&none, 1, 1, 0, 0);
    return TRUE;
}
static BOOL ptr_move(rdpContext *c, UINT32 x, UINT32 y) { return TRUE; }
static BOOL ptr_set(rdpContext *c, rdpPointer *p)
{
    if (!p->width || !p->height || p->width > 256 || p->height > 256) return TRUE;
    uint32_t *o = calloc((size_t)p->width * p->height, 4);
    if (o && freerdp_image_copy_from_pointer_data((BYTE *)o, PIXEL_FORMAT_BGRA32, 0, 0, 0, p->width, p->height,
            p->xorMaskData, p->lengthXorMask, p->andMaskData, p->lengthAndMask, p->xorBpp, &c->gdi->palette))
        sess_cursor(o, p->width, p->height, p->xPos, p->yPos);
    free(o);
    return TRUE;
}

static void channel_up(void *ctx, const ChannelConnectedEventArgs *e)
{
    if (!strcmp(e->name, DISP_DVC_CHANNEL_NAME)) { disp = e->pInterface; return; }
    if (strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME)) return;
    cb = e->pInterface;
    cb_ready = 0;
    cb->MonitorReady = cb_monitor_ready;
    cb->ServerFormatList = cb_server_formats;
    cb->ServerFormatDataRequest = cb_server_wants;
    cb->ServerFormatDataResponse = cb_server_data;
    cb->ServerFileContentsRequest = cb_server_wants_file;
    cb->ServerFileContentsResponse = cb_server_contents;
}

static void channel_down(void *ctx, const ChannelDisconnectedEventArgs *e)
{
    if (!strcmp(e->name, DISP_DVC_CHANNEL_NAME)) disp = NULL;
    if (!strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME)) { cb = NULL; cb_ready = 0; their_files = 0; }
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
    rdpPointer ptr = { .size = sizeof(rdpPointer), .New = ptr_new, .Free = ptr_free, .Set = ptr_set, .SetNull = ptr_null,
                       .SetDefault = ptr_default, .SetPosition = ptr_move };
    graphics_register_pointer(i->context->graphics, &ptr);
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
    disp = NULL;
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
              freerdp_settings_set_uint32(s, FreeRDP_DesktopWidth, sess_w) &&
              freerdp_settings_set_uint32(s, FreeRDP_DesktopHeight, sess_h) &&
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
    freerdp_settings_set_bool(s, FreeRDP_AudioPlayback, h->sound == S_HERE || h->sound == S_MIC);
    freerdp_settings_set_bool(s, FreeRDP_AudioCapture, h->sound == S_MIC);
    freerdp_settings_set_bool(s, FreeRDP_RemoteConsoleAudio, h->sound == S_THERE);
    if (h->sound == S_HERE || h->sound == S_MIC) {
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
    if (ui_x) {
        freerdp_settings_set_bool(s, FreeRDP_SupportDisplayControl, TRUE);
        freerdp_settings_set_bool(s, FreeRDP_DynamicResolutionUpdate, TRUE);
    }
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

static void c_close(void) { G.on = 0; get_end(NULL); freerdp_disconnect(in); }

const struct backend zr_backend = {
    c_connect, c_fds, c_pending, c_pump, c_key, c_mouse, c_wheel, c_clip, c_offer, c_fetch, c_fetch_stop, c_resize, c_refresh, c_close,
};

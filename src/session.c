/* A remote desktop on a 320x170 screen: scaling, panning, pointer from the keyboard.
 * The protocol lives in zr-rdp.so / zr-vnc.so, loaded only when it is needed. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "zr.h"

static const struct backend *B;

/* ---- the remote picture ---- */
static uint16_t *rpx;
static int rw, rh, rst;
static int dx0, dy0, dx1, dy1;          /* changed source area, empty when dx1 <= dx0 */
static uint16_t *cache;                 /* the scaled picture without pointer and notes */
static double levels[8];                /* source pixels per screen pixel; 0 = whole desktop */
static int nlev, lev;
static double sc = 1, vx, vy;           /* scale and top left corner of the view */
static int ox, oy;                      /* black border when the desktop is smaller */
static int paint;                       /* something on the screen changed */

/* ---- pointer ---- */
static double mx, my;
static int buttons;
static int mouse_on = 1, go_x, go_y, wheel;
static int dragging;                    /* as in zerodesk: 1 Space still down, 2 moved meanwhile, 3 carried */
static long click_due, wheel_due, move_since;
static char note[80];
static long note_until;

static void toast(const char *s, int ms)
{
    snprintf(note, sizeof note, "%s", s);
    note_until = now_ms() + ms;
    paint = 1;
}

void sess_toast(const char *s) { toast(s, 1800); }

/* The clipboard is a folder shared with zeroterm and zerobrowser; every new entry has a higher number. */
static int clip_seen;
static int clip_newest(void)
{
    int ids[CLIP_KEEP + 8];
    return clip_list(ids, CLIP_KEEP + 8) ? ids[0] : 0;
}

void sess_clip(const char *s, int n)
{
    while (n > 0 && !s[n - 1]) n--;     /* some servers send the final 0 of the string too */
    if (n <= 0 || clip_add(s, n) < 0) return;
    clip_seen = clip_newest();          /* do not send it straight back */
    toast("Đã nhận clipboard", 900);
}

static void clip_watch(void)
{
    static long due;
    long t = now_ms();
    if (t < due) return;
    due = t + 700;
    int id = clip_newest(), len;
    if (id <= clip_seen) return;
    clip_seen = id;
    char *d = clip_get(id, &len);
    if (d && len) B->clip(d, len);
    free(d);
}

void sess_dirty(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    if (dx1 <= dx0) { dx0 = x; dy0 = y; dx1 = x + w; dy1 = y + h; }
    else {
        if (x < dx0) dx0 = x;
        if (y < dy0) dy0 = y;
        if (x + w > dx1) dx1 = x + w;
        if (y + h > dy1) dy1 = y + h;
    }
}

static void clamp_view(void)
{
    double vw = fb_w * sc, vh = fb_h * sc;
    ox = rw < vw ? (int)((vw - rw) / 2 / sc) : 0;
    oy = rh < vh ? (int)((vh - rh) / 2 / sc) : 0;
    vx = ox || vx < 0 ? 0 : vx > rw - vw ? fmax(rw - vw, 0) : vx;
    vy = oy || vy < 0 ? 0 : vy > rh - vh ? fmax(rh - vh, 0) : vy;
}

/* keeps the pointer away from the border of the view */
static void follow(void)
{
    double ox_ = vx, oy_ = vy, vw = fb_w * sc, vh = fb_h * sc, ax = vw / 5, ay = vh / 4;
    if (mx < vx + ax) vx = mx - ax;
    if (mx > vx + vw - ax) vx = mx - vw + ax;
    if (my < vy + ay) vy = my - ay;
    if (my > vy + vh - ay) vy = my - vh + ay;
    clamp_view();
    if (vx != ox_ || vy != oy_) sess_dirty(0, 0, rw, rh);
}

static void set_zoom(int l)
{
    lev = l < 0 ? 0 : l >= nlev ? nlev - 1 : l;
    sc = levels[lev];
    vx = mx - fb_w * sc / 2;
    vy = my - fb_h * sc / 2;
    clamp_view();
    sess_dirty(0, 0, rw, rh);
}

void sess_screen(uint16_t *px, int w, int h, int stride)
{
    static const double z[] = { 6, 4, 3, 2, 1.5, 1, .5 };
    int same = rw == w && rh == h;
    rpx = px; rw = w; rh = h; rst = stride;
    if (!same) {
        double fit = fmax(w / (double)fb_w, h / (double)fb_h);
        nlev = 0;
        levels[nlev++] = fit;
        for (unsigned i = 0; i < sizeof z / sizeof *z && nlev < 8; i++) if (z[i] < fit * .95) levels[nlev++] = z[i];
        mx = w / 2; my = h / 2;
        set_zoom(0);
    }
    sess_dirty(0, 0, w, h);
}

void sess_pointer(int x, int y) { mx = x; my = y; follow(); paint = 1; }

/* Area average: every screen pixel is the mean of the source pixels it covers. */
struct span { int s, n; uint8_t w[20]; int sum; };

static void spans(struct span *sp, int n, double off, int border, int limit)
{
    for (int i = 0; i < n; i++) {
        int a = (int)((off + (i - border) * sc) * 16), b = (int)((off + (i - border + 1) * sc) * 16);
        sp[i].n = 0; sp[i].sum = 0;
        if (i < border || a >= limit * 16) continue;
        if (b > limit * 16) b = limit * 16;
        if (b <= a) b = a + 1;
        sp[i].s = a / 16;
        for (int p = a / 16; p * 16 < b && sp[i].n < 20; p++) {
            int lo = a > p * 16 ? a : p * 16, hi = b < p * 16 + 16 ? b : p * 16 + 16;
            sp[i].w[sp[i].n++] = hi - lo;
            sp[i].sum += hi - lo;
        }
    }
}

static void scale_dirty(void)
{
    static struct span *sx, *sy;
    if (!sx) { sx = malloc(fb_w * sizeof *sx); sy = malloc(fb_h * sizeof *sy); }
    if (!cache) cache = calloc((size_t)fb_w * fb_h, 2);
    if (!rpx || !sx || !sy || !cache || dx1 <= dx0) return;
    spans(sx, fb_w, vx, ox, rw);
    spans(sy, fb_h, vy, oy, rh);
    for (int y = 0; y < fb_h; y++) {
        const struct span *v = &sy[y];
        uint16_t *out = cache + (size_t)y * fb_w;
        if (!v->n) { memset(out, 0, fb_w * 2); continue; }
        if (v->s >= dy1 || v->s + v->n <= dy0) continue;
        for (int x = 0; x < fb_w; x++) {
            const struct span *h = &sx[x];
            if (!h->n) { out[x] = 0; continue; }
            if (h->s >= dx1 || h->s + h->n <= dx0) continue;
            const uint16_t *row = rpx + (size_t)v->s * rst + h->s;
            if (h->n == 1 && v->n == 1) { out[x] = *row; continue; }
            unsigned r = 0, g = 0, b = 0, tot = (unsigned)h->sum * v->sum;
            for (int j = 0; j < v->n; j++, row += rst) {
                unsigned rr = 0, gg = 0, bb = 0;
                for (int i = 0; i < h->n; i++) {
                    unsigned p = row[i], w = h->w[i];
                    rr += (p >> 11) * w; gg += (p >> 5 & 63) * w; bb += (p & 31) * w;
                }
                r += rr * v->w[j]; g += gg * v->w[j]; b += bb * v->w[j];
            }
            out[x] = (r + tot / 2) / tot << 11 | (g + tot / 2) / tot << 5 | (b + tot / 2) / tot;
        }
    }
    dx0 = dx1 = 0;
}

static const char *const arrow[] = {
    "#", "##", "#.#", "#..#", "#...#", "#....#", "#.....#", "#......#", "#...####", "#.#.#", "## #.#", "   ##",
};

static void render(void)
{
    scale_dirty();
    if (cache) fb_blit(0, 0, fb_w, fb_h, cache, fb_w);
    int px = (int)((mx - vx) / sc) + ox, py = (int)((my - vy) / sc) + oy;
    uint16_t in = buttons ? C_YEL : C_FG;
    for (unsigned j = 0; j < sizeof arrow / sizeof *arrow; j++)
        for (int i = 0; arrow[j][i]; i++)
            if (arrow[j][i] != ' ') fb_pixel(px + i, py + j, arrow[j][i] == '#' ? 0 : in);
    if (note_until) {
        int w = text_width(F_SM, note) + 10, x = (fb_w - w) / 2;
        fb_fill(x, fb_h - 17, w, 15, C_BAR);
        fb_textn(F_SM, x + 5, fb_h - 16, fb_w, note, C_FG, C_BAR);
    }
    int st = input_sticky();        /* latched Shift / Ctrl / Alt */
    if (st) {
        char s[16] = "";
        if (st & 0x11) strcat(s, "Shift ");
        if (st & 0x22) strcat(s, "Ctrl ");
        if (st & 0x44) strcat(s, "Alt");
        fb_text(F_TINY, 2, 1, s, C_YEL, C_BAR);
    }
    fb_flush(0, fb_h);
}

/* ---- mouse ---- */
static void send_buttons(int b)
{
    int ch = b ^ buttons;
    if (!ch) return;
    B->mouse((int)mx, (int)my, buttons, 0);     /* the server may still have the pointer elsewhere */
    buttons = b;
    B->mouse((int)mx, (int)my, b, ch);
    paint = 1;
}
static void click(int bit) { send_buttons(buttons | bit); send_buttons(buttons & ~bit); }

static void drop(void)
{
    dragging = 0;
    send_buttons(buttons & ~1);
    toast("Đã thả", 700);
}

static void mouse_set(int on)
{
    if (dragging) drop();
    mouse_on = on;
    go_x = go_y = wheel = 0;
    click_due = move_since = 0;
    toast(on ? "Chuột: Fn+F Z X C, Fn+Enter" : "Phím mũi tên: Fn+F Z X C", 1500);
}

/* 1 when the key was for the pointer */
static int mouse_key(struct keyev k)
{
    int press = k.val == 1;
    if (k.key == K_FN && !k.val) { go_x = go_y = wheel = 0; return 0; }
    if (!mouse_on) return 0;
    switch (k.key) {
    case K_LEFT:  if (k.val != 2) go_x = press ? -1 : go_x < 0 ? 0 : go_x; return 1;
    case K_RIGHT: if (k.val != 2) go_x = press ? 1 : go_x > 0 ? 0 : go_x; return 1;
    case K_UP:    if (k.val != 2) go_y = press ? -1 : go_y < 0 ? 0 : go_y; return 1;
    case K_DOWN:  if (k.val != 2) go_y = press ? 1 : go_y > 0 ? 0 : go_y; return 1;
    case K_PGUP: case K_PGDN:
        if (k.val == 2) return 1;
        wheel = press ? (k.key == K_PGUP ? 1 : -1) : 0;
        wheel_due = 0;
        return 1;
    case '\r':
        if (k.val == 2) return click_due || k.fn;
        if (press && k.fn && dragging) { drop(); return 1; }
        if (press && k.fn) { click_due = now_ms() + 450; return 1; }
        if (!press && click_due) { click_due = 0; click(1); return 1; }
        return 0;
    case ' ':
        if (k.val == 2) return dragging != 0;
        if (press && k.fn) {
            if (dragging) drop();
            else { dragging = 1; send_buttons(buttons | 1); toast("Đang kéo, Fn+Space để thả", 1500); }
            return 1;
        }
        if (!press && dragging == 1) { dragging = 3; return 1; }
        if (!press && dragging == 2) { drop(); return 1; }
        return 0;
    }
    return 0;
}

/* ms until the next step, -1 when idle */
static int mouse_tick(void)
{
    static long last;
    long t = now_ms();
    int wait = -1;
    if (click_due) {
        if (t >= click_due) { click_due = 0; click(4); }
        else wait = click_due - t;
    }
    if (wheel) {
        if (t >= wheel_due) { B->wheel((int)mx, (int)my, wheel > 0); wheel_due = t + 90; }
        wait = 30;
    }
    if (!go_x && !go_y) { move_since = 0; return wait; }
    if (!move_since) { move_since = t; last = t - 12; }
    if (dragging == 1) dragging = 2;
    double d = (40 + fmin(t - move_since, 900) * .28) * sc * fmin(t - last, 50) / 1000;
    last = t;
    mx = fmin(fmax(mx + go_x * d, 0), rw - 1);
    my = fmin(fmax(my + go_y * d, 0), rh - 1);
    follow();
    B->mouse((int)mx, (int)my, buttons, 0);
    paint = 1;
    return 12;
}

/* ---- keys ---- */
static const char us_lo[58] = "\0\0" "1234567890-=" "\0\0" "qwertyuiop[]" "\0\0"
                              "asdfghjkl;'`" "\0" "\\" "zxcvbnm,./" "\0" "*" "\0" " ";
static const char us_hi[58] = "\0\0" "!@#$%^&*()_+" "\0\0" "QWERTYUIOP{}" "\0\0"
                              "ASDFGHJKL:\"~" "\0" "|" "ZXCVBNM<>?" "\0" "\0" "\0" "\0";
int us_key(int ch, int *shift)
{
    *shift = 0;
    if (ch <= 0 || ch > 126) return 0;
    for (int i = 0; i < 58; i++) {
        if (i != 55 && us_lo[i] == ch) return i;
        if (us_hi[i] == ch) { *shift = 1; return i; }
    }
    return 0;
}

static void type_clip(void)
{
    int len;
    char *d = clip_get(0, &len);
    if (!d || !len) { toast("Clipboard trống", 1200); free(d); return; }
    char *z = realloc(d, len + 1);
    if (!z) { free(d); return; }
    z[len] = 0;
    int n = 0;
    for (const char *p = z; *p && n < 4000; n++) {
        uint32_t c;
        p = utf8_next(p, &c);
        if (c == '\r') continue;
        B->key(c == '\n' ? '\r' : (int)c, 0);
        if (n % 20 == 19) usleep(10000);    /* servers drop keys that come too fast */
    }
    free(z);
    toast(n >= 4000 ? "Đã gõ 4000 ký tự đầu" : "Đã gõ clipboard", 1200);
}

enum { A_QUIT = 1, A_MOUSE, A_CLIP, A_REFRESH, A_IN, A_OUT, A_HELP, A_DBL, A_KEY };
static int quit;

static void action(int a)
{
    switch (a) {
    case A_QUIT: quit = 1; break;
    case A_MOUSE: mouse_set(!mouse_on); break;
    case A_CLIP: type_clip(); break;
    case A_REFRESH: B->refresh(); sess_dirty(0, 0, rw, rh); toast("Tải lại hình", 700); break;
    case A_IN: case A_OUT: {
        char s[40];
        set_zoom(lev + (a == A_IN ? 1 : -1));
        if (!lev) snprintf(s, sizeof s, "Cả màn hình");
        else snprintf(s, sizeof s, "Thu phóng %d%%", (int)(100 / sc + .5));
        toast(s, 900);
        break;
    }
    case A_DBL: click(1); click(1); break;
    case A_HELP: ui_help(help_session, nhelp_session); break;
    }
}

static const struct { const char *label, *hint; int act, key, mods; } menu[] = {
    { "Phím Windows", "", A_KEY, K_META, 0 },
    { "Ctrl+Alt+Del", "", A_KEY, K_DEL, M_CTRL | M_ALT },
    { "Alt+Tab", "", A_KEY, '\t', M_ALT },
    { "Alt+F4", "", A_KEY, K_F1 + 3, M_ALT },
    { "Win+R", "", A_KEY, 'r', M_META },
    { "Win+D", "", A_KEY, 'd', M_META },
    { "Win+L", "", A_KEY, 'l', M_META },
    { "Gõ clipboard", "Alt+V", A_CLIP, 0, 0 },
    { "Chuột / mũi tên", "Alt+M", A_MOUSE, 0, 0 },
    { "Double click", "Alt+D", A_DBL, 0, 0 },
    { "Phóng to", "Alt+2", A_IN, 0, 0 },
    { "Thu nhỏ", "Alt+1", A_OUT, 0, 0 },
    { "Tải lại hình", "Alt+R", A_REFRESH, 0, 0 },
    { "Hướng dẫn", "", A_HELP, 0, 0 },
    { "Ngắt kết nối", "Alt+Q", A_QUIT, 0, 0 },
};
#define NMENU (int)(sizeof menu / sizeof *menu)
static int menu_on, menu_sel;

static void draw_menu(void)
{
    int rows = (NMENU + 1) / 2;
    fb_blend(0, 0, fb_w, fb_h, 0);
    fb_fill(6, 8, fb_w - 12, rows * 16 + 20, C_BG);
    for (int i = 0; i < NMENU; i++) {
        int x = 10 + i / rows * 152, y = 11 + i % rows * 16;
        uint16_t bg = i == menu_sel ? C_SEL : C_BG;
        fb_fill(x, y, 148, 15, bg);
        fb_textn(F_SM, x + 4, y + 1, x + 148, menu[i].label, C_FG, bg);
        fb_textn(F_TINY, x + 146 - text_width(F_TINY, menu[i].hint), y + 3, x + 148, menu[i].hint, C_DIM, bg);
    }
    fb_keybar(12, 13 + rows * 16, fb_w - 10, "Fn+FZXC:chọn Enter:gửi Esc:đóng", C_BG);
    fb_flush(0, fb_h);
}

static void menu_key(struct keyev k)
{
    int rows = (NMENU + 1) / 2;
    if (!k.val) return;
    switch (k.key) {
    case K_UP: case 'f': menu_sel = (menu_sel + NMENU - 1) % NMENU; break;
    case K_DOWN: case 'x': case '\t': menu_sel = (menu_sel + 1) % NMENU; break;
    case K_LEFT: case 'z': if (menu_sel >= rows) menu_sel -= rows; break;
    case K_RIGHT: case 'c': if (menu_sel + rows < NMENU) menu_sel += rows; break;
    case '\r':
        menu_on = 0;
        if (menu[menu_sel].act == A_KEY) B->key(menu[menu_sel].key, menu[menu_sel].mods);
        else action(menu[menu_sel].act);
        break;
    case 27: case K_HELP: menu_on = 0; break;
    }
    paint = 1;
}

static void on_key(struct keyev k)
{
    int low = k.key >= 'A' && k.key <= 'Z' ? k.key + 32 : k.key;
    if (menu_on) { menu_key(k); return; }
    if (k.key == K_HELP) {
        if (k.val == 1) { if (dragging) drop(); go_x = go_y = wheel = 0; menu_on = 1; menu_sel = 0; paint = 1; }
        return;
    }
    if (mouse_key(k) || k.key == K_FN || !k.val) return;
    if (k.mods == M_ALT) {
        static const struct { char c; int a; } sh[] = {
            {'1', A_OUT}, {'2', A_IN}, {'m', A_MOUSE}, {'v', A_CLIP}, {'r', A_REFRESH}, {'q', A_QUIT}, {'d', A_DBL},
        };
        for (unsigned i = 0; i < sizeof sh / sizeof *sh; i++)
            if (sh[i].c == low) { if (k.val == 1) action(sh[i].a); return; }
    }
    B->key(k.key, k.mods);
    if (k.key == 27 && dragging) drop();    /* Esc cancels the drag over there, then the button goes up */
    paint = 1;                              /* latched modifiers were used up */
}

/* ---- connecting, in a thread so that Esc always works ---- */
static struct {
    struct host *h;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int done, rc;
    char err[200];
    int asking;                 /* 1 text, 2 yes/no; the main thread answers and clears it */
    int secret, yes;
    char label[400], text[128];
} C = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static int ask(int kind)
{
    C.asking = kind;
    while (C.asking) pthread_cond_wait(&C.cv, &C.mu);
    return C.yes;
}

char *sess_ask(const char *label, int secret)
{
    pthread_mutex_lock(&C.mu);
    snprintf(C.label, sizeof C.label, "%s", label);
    C.secret = secret;
    char *r = ask(1) ? strdup(C.text) : NULL;
    pthread_mutex_unlock(&C.mu);
    return r;
}

int sess_confirm(const char *msg)
{
    pthread_mutex_lock(&C.mu);
    snprintf(C.label, sizeof C.label, "%s", msg);
    int r = ask(2);
    pthread_mutex_unlock(&C.mu);
    return r;
}

static void *connect_thread(void *a)
{
    char err[200] = "";
    int rc = B->connect(C.h, err, sizeof err);
    pthread_mutex_lock(&C.mu);
    memcpy(C.err, err, sizeof err);
    C.rc = rc;
    C.done = 1;
    pthread_mutex_unlock(&C.mu);
    return NULL;
}

static void leave(int code)     /* the connect thread may be stuck in the network */
{
    fb_fill(0, 0, fb_w, fb_h, 0);
    fb_flush(0, fb_h);
    _exit(code);
}

static int do_connect(struct host *h)
{
    pthread_t t;
    char msg[220];
    C.h = h; C.done = 0;
    snprintf(msg, sizeof msg, "%s %s:%d", type_name[h->type], h->addr, host_port(h));
    if (pthread_create(&t, NULL, connect_thread, NULL)) return -1;
    fb_fill(0, 0, fb_w, fb_h, 0);
    ui_busy("Đang kết nối...", msg);
    for (;;) {
        struct keyev q[16];
        int n = ui_wait(q, 16, NULL, NULL, 0, 60, NULL);
        for (int i = 0; i < n; i++) if (q[i].val == 1 && q[i].key == 27) leave(0);
        pthread_mutex_lock(&C.mu);
        int done = C.done, asking = C.asking;
        pthread_mutex_unlock(&C.mu);
        if (asking) {
            char buf[128] = "";
            int yes = asking == 1 ? ui_prompt(h->name, C.label, buf, sizeof buf, C.secret)
                                  : ui_confirm("Cảnh báo", C.label, "vẫn_kết_nối");
            if (!yes) leave(0);
            pthread_mutex_lock(&C.mu);
            memcpy(C.text, buf, sizeof buf);
            C.yes = yes;
            C.asking = 0;
            pthread_cond_signal(&C.cv);
            pthread_mutex_unlock(&C.mu);
            fb_fill(0, 0, fb_w, fb_h, 0);
        }
        if (asking || ui_resumed) { ui_resumed = 0; ui_busy("Đang kết nối...", msg); }
        if (done) break;
    }
    pthread_join(t, NULL);
    return C.rc;
}

static const struct backend *load(int type)
{
    char p[512], self[400];
    const char *so = type == T_RDP ? "zr-rdp.so" : "zr-vnc.so";
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    self[n > 0 ? n : 0] = 0;
    char *s = strrchr(self, '/');
    if (s) *s = 0;
    snprintf(p, sizeof p, "%s/%s", self, so);       /* source tree */
    if (access(p, R_OK)) snprintf(p, sizeof p, "/usr/lib/zeroremote/%s", so);
    void *l = dlopen(p, RTLD_NOW);
    const struct backend *b = l ? dlsym(l, "zr_backend") : NULL;
    if (!b) {
        const char *e = dlerror();
        ui_msg("Thiếu thư viện", e ? e : p);
    }
    return b;
}

/* 0 = finished, 1 = connect again */
int session_run(struct host *h)
{
    char err[200] = "";
    if (!(B = load(h->type))) return 0;
    for (int rc; (rc = do_connect(h)) != 0;) {
        fb_fill(0, 0, fb_w, fb_h, 0);
        if (rc == -2) {
            char pw[96] = "";
            if (!ui_prompt("Sai tài khoản hoặc mật khẩu", "Mật khẩu:", pw, sizeof pw, 1)) leave(0);
            snprintf(h->pass, sizeof h->pass, "%s", pw);
        } else if (!ui_confirm("Không kết nối được", *C.err ? C.err : "Lỗi không rõ", "thử_lại")) leave(0);
    }
    input_reset();
    toast("Fn+H: menu   Alt+1/2: thu phóng", 3000);
    long last = 0, cost = 0;
    int gone = 0;
    while (!quit) {
        struct keyev q[32];
        int fds[32], nf = B->fds(fds, 32), to = 500, mt = mouse_tick();
        long now = now_ms();
        if (note_until && now >= note_until) { note_until = 0; paint = 1; }
        if (note_until && note_until - now < to) to = note_until - now;
        if (mt >= 0 && mt < to) to = mt;
        if (ui_resumed) { ui_resumed = 0; input_reset(); go_x = go_y = wheel = 0; paint = 1; }
        if (paint || dx1 > dx0) {
            long due = last + (cost * 2 > 33 ? cost * 2 : 33) - now;    /* leave time for the network */
            if (due <= 0) {
                paint = 0;
                render();
                if (menu_on) draw_menu();
                last = now_ms();
                cost = last - now;
                due = 500;
            }
            if (due < to) to = due;
        }
        clip_watch();
        if (B->pending()) to = 0;
        int st = input_sticky(), n = ui_wait(q, 32, fds, NULL, nf, to, NULL);
        for (int i = 0; i < n && !quit; i++) on_key(q[i]);
        if (st != input_sticky()) paint = 1;
        if (quit) break;
        if (B->pump(err, sizeof err) < 0) { gone = 1; break; }
    }
    if (!gone) { if (buttons) send_buttons(0); B->close(); leave(0); }
    fb_fill(0, 0, fb_w, fb_h, 0);
    return ui_confirm("Mất kết nối", *err ? err : "Máy từ xa đã đóng kết nối", "kết_nối_lại");
}

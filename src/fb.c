/* RGB565 framebuffer output (from zerobrowser). Also accepts a plain file (off-screen testing). */
#include <fcntl.h>
#include <linux/fb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "zr.h"

uint16_t *fb_back(void);

int fb_w = 320, fb_h = 170;
static uint16_t *fbp;        /* back buffer, everything draws here */
static uint16_t *fbreal;     /* the mapped device */
static int stride = 320;     /* pixels per line of the back buffer */
static int rstride = 320;    /* pixels per line of the device */

uint16_t rgb565(int r, int g, int b) { return (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3); }


int fb_open(const char *path)
{
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    size_t len;
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) { perror(path); return -1; }
    if (ioctl(fd, FBIOGET_VSCREENINFO, &v) == 0 && ioctl(fd, FBIOGET_FSCREENINFO, &f) == 0) {
        if (v.bits_per_pixel != 16) {
            fprintf(stderr, "zeroremote: %s is %d bpp, need 16\n", path, v.bits_per_pixel);
            return -1;
        }
        fb_w = v.xres; fb_h = v.yres; rstride = f.line_length / 2;
        len = (size_t)f.line_length * v.yres;
    } else {
        len = (size_t)fb_w * fb_h * 2;
        if (ftruncate(fd, len) < 0) { perror(path); return -1; }
    }
    fbreal = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (fbreal == MAP_FAILED) { perror("mmap fb"); return -1; }
    stride = fb_w;
    fbp = calloc((size_t)fb_w * fb_h, 2);
    return fbp ? 0 : -1;
}

void fb_fill(int x, int y, int w, int h, uint16_t c)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > fb_w) w = fb_w - x;
    if (y + h > fb_h) h = fb_h - y;
    for (int j = 0; j < h; j++) {
        uint16_t *p = fbp + (size_t)(y + j) * stride + x;
        for (int i = 0; i < w; i++) p[i] = c;
    }
}

static const uint8_t *glyph(const struct font *f, uint32_t ch)
{
    int lo = 0, hi = f->n - 1, gs = ((f->w + 7) / 8) * f->h;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (f->cp[m] == ch) return f->bm + (size_t)m * gs;
        if (f->cp[m] < ch) lo = m + 1; else hi = m - 1;
    }
    return NULL;
}

static void narrow_glyph(const struct font *f, int x, int y, uint32_t ch, uint16_t fg, uint16_t bg)
{
    const uint8_t *g = ch <= 0x20 ? NULL : glyph(f, ch);
    int bpr = (f->w + 7) / 8;
    if (!g && ch > 0x20) g = glyph(f, 0xFFFD);
    if (x < 0 || y < 0 || x + f->w > fb_w || y + f->h > fb_h) return;
    for (int r = 0; r < f->h; r++) {
        uint16_t *p = fbp + (size_t)(y + r) * stride + x;
        for (int i = 0; i < f->w; i++)
            p[i] = (g && (g[r * bpr + (i >> 3)] & (0x80 >> (i & 7)))) ? fg : bg;
    }
}

int fb_glyph(const struct font *f, int x, int y, uint32_t ch, uint16_t fg, uint16_t bg)
{
    narrow_glyph(f, x, y, ch, fg, bg);
    return 1;
}

int fb_text(const struct font *f, int x, int y, const char *s, uint16_t fg, uint16_t bg)
{
    while (*s) {
        uint32_t c = (unsigned char)*s++;
        int n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (n) c &= 0x3F >> n;
        while (n-- && (*s & 0xC0) == 0x80) c = c << 6 | (*s++ & 0x3F);
        x += f->w * fb_glyph(f, x, y, c, fg, bg);
    }
    return x;
}

uint16_t *fb_back(void) { return fbp; }

void fb_flush(int y0, int y1)
{
    if (ui_x) { ui_x->dialog(fbp); return; }
    if (y0 < 0) y0 = 0;
    if (y1 > fb_h) y1 = fb_h;
    for (int y = y0; y < y1; y++)
        memcpy(fbreal + (size_t)y * rstride, fbp + (size_t)y * stride, (size_t)fb_w * 2);
}

void fb_blit(int x, int y, int w, int h, const uint16_t *src, int sstride)
{
    int sx = 0, sy = 0;
    if (x < 0) { sx = -x; w += x; x = 0; }
    if (y < 0) { sy = -y; h += y; y = 0; }
    if (x + w > fb_w) w = fb_w - x;
    if (y + h > fb_h) h = fb_h - y;
    if (w <= 0) return;
    for (int j = 0; j < h; j++)
        memcpy(fbp + (size_t)(y + j) * stride + x, src + (size_t)(sy + j) * sstride + sx, (size_t)w * 2);
}

/* darken a rectangle (for overlays drawn above the page) */
void fb_blend(int x, int y, int w, int h, uint16_t c)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > fb_w) w = fb_w - x;
    if (y + h > fb_h) h = fb_h - y;
    for (int j = 0; j < h; j++) {
        uint16_t *p = fbp + (size_t)(y + j) * stride + x;
        for (int i = 0; i < w; i++) p[i] = ((p[i] >> 1) & 0x7BEF) + ((c >> 1) & 0x7BEF);
    }
}

void fb_pixel(int x, int y, uint16_t c)
{
    if (x >= 0 && y >= 0 && x < fb_w && y < fb_h) fbp[(size_t)y * stride + x] = c;
}

const char *utf8_next(const char *s, uint32_t *cp)
{
    uint32_t c = (unsigned char)*s++;
    int n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (n) c &= 0x3F >> n;
    while (n-- && (*s & 0xC0) == 0x80) c = c << 6 | (*s++ & 0x3F);
    *cp = c;
    return s;
}

int utf8_len(const char *s)
{
    int n = 0;
    for (; *s; s++) if ((*s & 0xC0) != 0x80) n++;
    return n;
}

/* text clipped at xmax; bg 0x0001 means transparent (only set pixels drawn) */
int fb_textn(const struct font *f, int x, int y, int xmax, const char *s, uint16_t fg, uint16_t bg)
{
    while (*s) {
        uint32_t c;
        s = utf8_next(s, &c);
        if (c < 0x20) c = ' ';
        int cw = f->w;
        if (x + cw > xmax) break;
        if (bg == 0x0001) {
            int gw = cw;
            uint16_t tmp[32 * 32];
            /* draw into a scratch row then copy set pixels: reuse fb_glyph by drawing with
             * a marker background, then restore */
            for (int r = 0; r < f->h && r < 32; r++)
                for (int i = 0; i < gw && i < 32; i++)
                    if (x + i < fb_w && y + r < fb_h && x + i >= 0 && y + r >= 0)
                        tmp[r * 32 + i] = fbp[(size_t)(y + r) * stride + x + i];
            fb_glyph(f, x, y, c, fg, 0x0821);
            for (int r = 0; r < f->h && r < 32; r++)
                for (int i = 0; i < gw && i < 32; i++)
                    if (x + i < fb_w && y + r < fb_h && x + i >= 0 && y + r >= 0) {
                        uint16_t *p = fbp + (size_t)(y + r) * stride + x + i;
                        if (*p == 0x0821) *p = tmp[r * 32 + i];
                    }
        } else fb_glyph(f, x, y, c, fg, bg);
        x += cw;
    }
    return x;
}

int text_width(const struct font *f, const char *s)
{
    int w = 0;
    while (*s) { uint32_t c; s = utf8_next(s, &c); w += f->w; }
    return w;
}

/* ---- 7x7 icons and the key-hint bar ---- */
static const struct { char id; const char *rows[7]; } icons[] = {
    {'m', {"...X...", "..XXX..", "...X...", "XX.X.XX", "...X...", "..XXX..", "...X..."}},  /* move pointer */
    {'s', {"...X...", "..XXX..", ".XXXXX.", ".......", ".XXXXX.", "..XXX..", "...X..."}},  /* scroll */
    {'f', {".XXX...", "X...X..", "X...X..", "X...X..", ".XXXX..", "....XX.", ".....XX"}},  /* search */
    {'b', {".......", "..X....", ".XX....", "XXXXXXX", ".XX....", "..X....", "......."}},  /* back */
    {'=', {".......", "XXXXXXX", ".......", "XXXXXXX", ".......", "XXXXXXX", "......."}},  /* menu */
    {'p', {"X......", "XXX....", "XXXXX..", "XXXXXXX", "XXXXX..", "XXX....", "X......"}},  /* play */
    {'P', {"XX..XX.", "XX..XX.", "XX..XX.", "XX..XX.", "XX..XX.", "XX..XX.", "XX..XX."}},  /* pause */
    {'<', {"...X..X", "..XX.XX", ".XXXXXX", "XXXXXXX", ".XXXXXX", "..XX.XX", "...X..X"}},  /* rewind */
    {'>', {"X..X...", "XX.XX..", "XXXXXX.", "XXXXXXX", "XXXXXX.", "XX.XX..", "X..X..."}},  /* forward */
    {'x', {"X.....X", ".X...X.", "..X.X..", "...X...", "..X.X..", ".X...X.", "X.....X"}},  /* close */
    {'r', {"......X", "......X", "..X...X", ".XX...X", "XXXXXXX", ".XX....", "..X...."}},  /* enter */
    {'c', {"X......", "XX.....", "XXX....", "XXXX...", "XXXXX..", "XX.X...", "...XX.."}},  /* click */
    {'t', {"XXX....", "X.XXXXX", "X.....X", "X.....X", "X.....X", "X.....X", "XXXXXXX"}},  /* tabs */
};

int fb_icon(int x, int y, char id, uint16_t c, int scale)
{
    for (size_t i = 0; i < sizeof icons / sizeof icons[0]; i++) {
        if (icons[i].id != id) continue;
        for (int r = 0; r < 7; r++)
            for (int q = 0; q < 7; q++)
                if (icons[i].rows[r][q] == 'X') fb_fill(x + q * scale, y + r * scale, scale, scale, c);
        return 7 * scale;
    }
    return 0;
}

/* Draws "KEY:label KEY:label ..." as key caps followed by a label. In a label '_' is a
 * space and "@x" draws icon x. Items that do not fit before xmax are dropped. */
int fb_keybar(int x, int y, int xmax, const char *spec, uint16_t bg)
{
    const struct font *f = &zt_fonts[0];
    char item[64];
    while (*spec) {
        while (*spec == ' ') spec++;
        int n = 0;
        while (spec[n] && spec[n] != ' ') n++;
        if (!n) break;
        snprintf(item, sizeof item, "%.*s", n < 63 ? n : 63, spec);
        spec += n;
        char *lab = strchr(item, ':');
        if (lab) *lab++ = 0;
        for (char *p = lab; p && *p; p++) if (*p == '_') *p = ' ';
        int kw = *item ? text_width(f, item) + 5 : 0;
        int w = kw + (kw && lab ? 2 : 0);
        if (lab && lab[0] == '@') w += 7 + (lab[2] ? 2 : 0) + text_width(f, lab + 2);
        else if (lab) w += text_width(f, lab);
        if (x + w > xmax) break;
        if (kw) {
            fb_fill(x, y, kw, 11, 0xCE59);
            fb_pixel(x, y, bg); fb_pixel(x + kw - 1, y, bg);
            fb_pixel(x, y + 10, bg); fb_pixel(x + kw - 1, y + 10, bg);
            fb_textn(f, x + 3, y + 1, x + kw, item, 0x0000, TRANSPARENT);
            x += kw + 2;
        }
        if (lab && lab[0] == '@') {
            x += fb_icon(x, y + 2, lab[1], 0x5EFF, 1);
            if (lab[2]) x = fb_textn(f, x + 2, y + 1, xmax, lab + 2, 0xDEFB, TRANSPARENT);
        } else if (lab) x = fb_textn(f, x, y + 1, xmax, lab, 0xDEFB, TRANSPARENT);
        x += 6;
    }
    return x;
}

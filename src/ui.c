/* Screen setup, key waiting and the few widgets every screen uses. */
#define _GNU_SOURCE
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "zr.h"

volatile int ui_resumed;
const struct xwin *ui_x;

long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static void on_cont(int s) { ui_resumed = 1; }

int ui_init(void)
{
    const char *fb = getenv("ZR_FB");
    if (!fb) fb = getenv("APPLAUNCH_LINUX_FBDEV_DEVICE");
    if (!fb) fb = getenv("LV_LINUX_FBDEV_DEVICE");
    if (!fb || !*fb) fb = "/dev/fb0";
    if (fb_open(fb) < 0) return -1;
    struct sigaction sa = { .sa_handler = on_cont };
    sigaction(SIGCONT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    input_init(getenv("ZR_INPUT"));
    return 0;
}

/* ---- keys that belong to the machine, not to the app ---- */
static void run_wpctl(const char *verb, const char *arg)
{
    pid_t p = fork();
    if (p == 0) {
        if (fork() == 0) {      /* the grandchild is reaped by init */
            execlp("wpctl", "wpctl", verb, "@DEFAULT_AUDIO_SINK@", arg, (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    if (p > 0) { extern pid_t waitpid(pid_t, int *, int); waitpid(p, NULL, 0); }
}

static void brightness(int dir)
{
#define BL "/sys/class/backlight/backlight/"
    int max = 0, cur = 0;
    FILE *f = fopen(BL "max_brightness", "r");
    if (!f) return;
    if (fscanf(f, "%d", &max) != 1) max = 0;
    fclose(f);
    f = fopen(BL "brightness", "r");
    if (!f) return;
    if (fscanf(f, "%d", &cur) != 1) cur = max;
    fclose(f);
    if (max <= 0) return;
    int pct = (cur * 100 + max / 2) / max / 10 * 10 + dir * 10;
    pct = pct < 10 ? 10 : pct > 100 ? 100 : pct;
    f = fopen(BL "brightness", "w");
    if (!f) return;
    fprintf(f, "%d\n", max * pct / 100);
    fclose(f);
}

static int system_key(struct keyev k)
{
    if (k.key < K_SHOT || k.key > K_VNVNI) return 0;
    if (!k.val) return 1;
    switch (k.key) {
    case K_BRUP: brightness(1); break;
    case K_BRDN: brightness(-1); break;
    case K_VOLUP: run_wpctl("set-volume", "10%+"); break;
    case K_VOLDN: run_wpctl("set-volume", "10%-"); break;
    case K_MUTE: run_wpctl("set-mute", "toggle"); break;
    }
    return 1;
}

int ui_wait(struct keyev *q, int max, const int *xfds, const short *xev, int nx, int timeout, unsigned *ready)
{
    struct pollfd p[40];
    int ifd[8], ni = input_fds(ifd, 8), n = 0, got = 0;
    if (ui_x) {                 /* keys come from the window; those of the small screen are old news */
        struct keyev junk[16];
        for (int i = 0; i < nx && i < 32; i++) p[n++] = (struct pollfd){ xfds[i], xev ? xev[i] : POLLIN, 0 };
        p[n++] = (struct pollfd){ ui_x->fd(), POLLIN, 0 };
        for (int i = 0; i < ni; i++) p[n++] = (struct pollfd){ ifd[i], POLLIN, 0 };
        if (ready) *ready = 0;
        if (poll(p, n, ui_x->waiting() ? 0 : timeout) < 0) return 0;
        nx = n - ni - 1;
        for (int i = 0; i < nx; i++) if (p[i].revents && ready) *ready |= 1u << i;
        for (int i = 0; i < ni; i++) if (p[nx + 1 + i].revents) input_read(ifd[i], junk, 16);
        return ui_x->events(q, max);
    }
    for (int i = 0; i < ni; i++) p[n++] = (struct pollfd){ ifd[i], POLLIN, 0 };
    if (nx > 32) nx = 32;
    for (int i = 0; i < nx; i++) p[n++] = (struct pollfd){ xfds[i], xev ? xev[i] : POLLIN, 0 };
    int r = input_repeat_due();
    if (r >= 0 && (timeout < 0 || r < timeout)) timeout = r;
    if (ready) *ready = 0;
    if (poll(p, n, timeout) < 0) return 0;      /* a signal: the caller looks at ui_resumed */
    for (int i = 0; i < nx; i++) if (p[ni + i].revents && ready) *ready |= 1u << i;
    for (int i = 0; i < ni; i++)
        if (p[i].revents && got < max) got += input_read(ifd[i], q + got, max - got);
    if (got < max && input_repeat(q + got)) got++;
    int w = 0;
    for (int i = 0; i < got; i++) if (!system_key(q[i])) q[w++] = q[i];
    return w;
}

int ui_key(struct keyev *k)
{
    static struct keyev q[32];
    static int n, at;
    for (;;) {
        while (at < n) {
            *k = q[at++];
            if (k->val && k->key != K_FN) return 1;
        }
        if (ui_resumed) { ui_resumed = 0; input_reset(); return 0; }
        at = 0;
        n = ui_wait(q, 32, NULL, NULL, 0, -1, NULL);
    }
}

/* ---- drawing ---- */
void ui_bar(const char *title, const char *right)
{
    fb_fill(0, 0, fb_w, 15, C_BAR);
    int rw = right ? text_width(F_TINY, right) : 0;
    fb_textn(F_SM, 4, 1, fb_w - rw - 8, title, C_ACC, C_BAR);
    if (right) fb_textn(F_TINY, fb_w - rw - 4, 3, fb_w, right, C_DIM, C_BAR);
}

void ui_foot(const char *spec)
{
    fb_fill(0, fb_h - 13, fb_w, 13, C_BAR);
    fb_keybar(3, fb_h - 12, fb_w - 2, spec, C_BAR);
}

int ui_para(const struct font *f, int x, int y, int xmax, const char *s, uint16_t fg)
{
    int cols = (xmax - x) / f->w;
    while (*s) {
        const char *p = s, *brk = NULL;
        int n = 0;
        while (*p && *p != '\n' && n < cols) {
            uint32_t c;
            if (*p == ' ') brk = p;
            p = utf8_next(p, &c);
            n++;
        }
        const char *end = p, *next = p;
        if (*p == '\n') next = p + 1;
        else if (*p == ' ') next = p + 1;
        else if (*p && brk) { end = brk; next = brk + 1; }
        char line[256];
        snprintf(line, sizeof line, "%.*s", (int)(end - s), s);
        if (y + f->h <= fb_h) fb_textn(f, x, y, xmax, line, fg, TRANSPARENT);
        y += f->h + 1;
        s = next;
    }
    return y;
}

int ui_edit(char *buf, int cap, struct keyev k)
{
    int n = strlen(buf), c = k.key;
    if (c == 127) {
        if (!n) return 0;
        while (n > 0 && (buf[--n] & 0xC0) == 0x80) {}
        buf[n] = 0;
        return 1;
    }
    if ((k.mods & M_CTRL) && (c == 'u' || c == 'U')) { *buf = 0; return 1; }
    if ((k.mods & M_CTRL) && (c == 'v' || c == 'V')) {
        int len;
        char *d = clip_get(0, &len);
        for (int i = 0; d && i < len && n < cap - 1 && (unsigned char)d[i] >= ' '; i++) buf[n++] = d[i];
        while (n > 0 && n == cap - 1 && (buf[n - 1] & 0x80)) n--;    /* never half a character */
        buf[n] = 0;
        free(d);
        return 1;
    }
    if (c < ' ' || c >= 0x10000 || (k.mods & (M_CTRL | M_ALT))) return 0;
    char u[3];
    int l = 0;
    if (c < 0x80) u[l++] = c;
    else if (c < 0x800) { u[l++] = 0xC0 | c >> 6; u[l++] = 0x80 | (c & 63); }
    else { u[l++] = 0xE0 | c >> 12; u[l++] = 0x80 | (c >> 6 & 63); u[l++] = 0x80 | (c & 63); }
    if (n + l >= cap) return 0;
    memcpy(buf + n, u, l);
    buf[n + l] = 0;
    return 1;
}

void ui_field(const struct font *f, int x, int y, int xmax, const char *s, int secret, int focus)
{
    uint16_t bg = focus ? 0x2965 : 0x10A2;
    char star[128];
    int cols = (xmax - x - 6) / f->w - 1, n = utf8_len(s);
    fb_fill(x, y, xmax - x, f->h + 2, bg);
    if (secret) {
        if (n > 127) n = 127;
        memset(star, '*', n);
        star[n] = 0;
        s = star;
    }
    if (focus) for (uint32_t c; n > cols; n--) s = utf8_next(s, &c);    /* the end stays visible */
    int e = fb_textn(f, x + 3, y + 1, xmax - 2, s, C_FG, bg);
    if (focus) fb_fill(e, y + 1, 2, f->h, C_ACC);
}

static void box(const char *title, int h, int *x, int *y, int *xm)
{
    int w = 280;
    *x = (fb_w - w) / 2; *y = (fb_h - h) / 2; *xm = *x + w;
    fb_fill(*x - 1, *y - 1, w + 2, h + 2, C_ACC);
    fb_fill(*x, *y, w, h, 0x0000);
    fb_fill(*x, *y, w, 15, C_BAR);
    fb_textn(F_SM, *x + 5, *y + 1, *xm - 4, title, C_ACC, C_BAR);
    *x += 6; *y += 19; *xm -= 6;
}

int ui_prompt(const char *title, const char *label, char *buf, int cap, int secret)
{
    int show = !secret;
    for (;;) {
        int x, y, xm;
        struct keyev k;
        box(title, 74, &x, &y, &xm);
        fb_textn(F_SM, x, y, xm, label, C_FG, TRANSPARENT);
        ui_field(F_SM, x, y + 16, xm, buf, !show, 1);
        fb_keybar(x, y + 38, xm, secret ? "Enter:OK Esc:huỷ Alt+P:hiện_chữ" : "Enter:OK Esc:huỷ", 0);
        fb_flush(0, fb_h);
        if (!ui_key(&k)) continue;
        if (k.key == '\r') return 1;
        if (k.key == 27) return 0;
        if (secret && (k.mods & M_ALT) && (k.key == 'p' || k.key == 'P')) show = !show;
        else ui_edit(buf, cap, k);
    }
}

int ui_confirm(const char *title, const char *msg, const char *yes)
{
    char bar[96];
    snprintf(bar, sizeof bar, "Enter:%s%s", yes ? yes : "OK", yes ? " Esc:huỷ" : "");
    for (;;) {
        int x, y, xm;
        struct keyev k;
        box(title, 112, &x, &y, &xm);
        ui_para(F_SM, x, y, xm, msg, C_FG);
        fb_fill(x - 6, y + 77, xm - x + 12, 16, 0);
        fb_keybar(x, y + 79, xm, bar, 0);
        fb_flush(0, fb_h);
        if (!ui_key(&k)) continue;
        if (k.key == '\r') return 1;
        if (k.key == 27 || k.key == 'q') return 0;
    }
}

void ui_msg(const char *title, const char *msg) { ui_confirm(title, msg, NULL); }

void ui_busy(const char *title, const char *msg)
{
    int x, y, xm;
    box(title, 70, &x, &y, &xm);
    ui_para(F_SM, x, y, xm, msg, C_FG);
    fb_keybar(x, y + 35, xm, "Esc:huỷ", 0);
    fb_flush(0, fb_h);
}

/* ---- help ---- "#Title", "KEY|what it does" or plain text */
void ui_help(const char *const *l, int n)
{
    int top = 0, rows = (fb_h - 15 - 13 - 4) / 13;
    for (;;) {
        struct keyev k;
        fb_fill(0, 0, fb_w, fb_h, C_BG);
        char pos[16];
        snprintf(pos, sizeof pos, "%d/%d", top / rows + 1, (n + rows - 1) / rows);
        ui_bar("Hướng dẫn", pos);
        for (int i = 0; i < rows && top + i < n; i++) {
            const char *s = l[top + i], *b = strchr(s, '|');
            int y = 18 + i * 13;
            if (*s == '#') fb_textn(F_SM, 4, y, fb_w, s + 1, C_YEL, TRANSPARENT);
            else if (b) {
                char key[40];
                snprintf(key, sizeof key, "%.*s", (int)(b - s), s);
                fb_textn(F_SM, 8, y, 112, key, C_ACC, TRANSPARENT);
                fb_textn(F_SM, 114, y, fb_w, b + 1, C_FG, TRANSPARENT);
            } else fb_textn(F_SM, 8, y, fb_w, s, C_FG, TRANSPARENT);
        }
        ui_foot("Fn+X:xuống Fn+F:lên Esc:đóng");
        fb_flush(0, fb_h);
        if (!ui_key(&k)) continue;
        int last = n > rows ? (n - 1) / rows * rows : 0;
        switch (k.key) {
        case K_DOWN: case K_PGDN: case K_RIGHT: case ' ': case 'x': case '\r':
            if (top < last) top += rows; else if (k.key == '\r') return;
            break;
        case K_UP: case K_PGUP: case K_LEFT: case 'f': top = top > rows ? top - rows : 0; break;
        case 27: case 'q': case K_HELP: return;
        }
    }
}

const char *const help_main[] = {
    "#Danh sách máy",
    "Fn+F / Fn+X|chọn máy lên / xuống",
    "Enter|kết nối",
    "N|thêm máy mới",
    "E|sửa máy đang chọn",
    "D|xoá máy đang chọn",
    "S|máy SSH: chép file (SCP)",
    "Esc|thoát",
    "#Khi thêm / sửa máy",
    "Fn+F / Fn+X|qua ô trên / ô dưới",
    "Fn+Z / Fn+C|đổi kiểu, đổi khổ màn hình",
    "Alt+P|hiện / che mật khẩu",
    "Ctrl+V|dán, Ctrl+U xoá cả ô",
    "Enter|ô kế; ở nút Lưu thì lưu",
    "#Mật khẩu",
    "Để trống thì mỗi lần kết nối app sẽ hỏi.",
    "Đã lưu thì nằm dạng chữ thường trong",
    "~/.config/zeroremote (chỉ user này đọc).",
    "#Khi đang ở máy từ xa",
    "Fn+H|menu: Win, Ctrl+Alt+Del...",
    "Alt+1 / Alt+2|thu nhỏ / phóng to",
    "Alt+M|chuột Fn <-> phím mũi tên",
};
const int nhelp_main = sizeof help_main / sizeof *help_main;

const char *const help_session[] = {
    "#Chuột (bật sẵn, Alt+M để đổi)",
    "Fn+F Z X C|di con trỏ, giữ = nhanh dần",
    "Fn+Enter|click; giữ lâu = chuột phải",
    "Fn+Space|cầm để kéo, bấm lại để thả",
    "Fn+L / Fn+M|cuộn lên / cuộn xuống",
    "Alt+D|double click",
    "Phím chữ vẫn gõ bình thường.",
    "#Bàn phím (Alt+M)",
    "Fn+F Z X C|thành phím mũi tên",
    "Fn+L / Fn+M|thành PgUp / PgDn",
    "#Màn hình",
    "Alt+1 / Alt+2|thu nhỏ / phóng to",
    "Phóng to thì hình chạy theo con trỏ.",
    "Alt+R|tải lại hình",
    "#Khác",
    "Fn+H|menu phím đặc biệt",
    "Clipboard|dùng chung 2 bên: copy bên này,",
    "|Ctrl+V bên kia và ngược lại",
    "Alt+V|gõ clipboard thành phím (ô mật khẩu)",
    "#File",
    "Alt+C|gửi file: chọn ở máy này. RDP thì",
    "|Ctrl+V bên kia để dán; VNC thì vào",
    "|Downloads bên kia (qua SSH)",
    "Alt+G|nhận file vừa copy bên kia về",
    "|~/Downloads; bấm lại để dừng",
    "Chia file|RDP: ổ Zero trong This PC",
    "|chính là ~/Downloads máy này",
    "#Tiếng và thoát",
    "Âm thanh|RDP: chọn ở màn Sửa máy (phím E),",
    "|có mục Nghe + micro",
    "Fn+H|VNC: mục Tiếng + micro (qua SSH,",
    "|máy kia là Linux)",
    "Fn+A S D|tắt tiếng / nhỏ / to",
    "Alt+Q|ngắt kết nối",
    "Alt+Z|bật / tắt gõ tiếng Việt",
};
const int nhelp_session = sizeof help_session / sizeof *help_session;

const char *const help_window[] = {
    "#Cửa sổ trong ZeroDesk",
    "Chuột|bấm, kéo, cuộn như ngồi tại máy đó",
    "Kéo cạnh|đổi cỡ; Windows đổi khổ màn theo",
    "Alt+Enter|toàn màn hình / trở lại",
    "Fn+H, Win+H|menu: phím Win, Ctrl+Alt+Del...",
    "Alt+Q|ngắt kết nối (hoặc đóng cửa sổ)",
    "Alt+I / Alt+Y|menu app / cửa sổ kế (ZeroDesk)",
    "Alt+M|LCD: chuột bằng Fn (ZeroDesk)",
    "Alt+X|LCD: hình vừa màn / 1:1 (ZeroDesk)",
    "#Clipboard và file",
    "Ctrl+C / Ctrl+V|dùng chung, cả chữ lẫn file",
    "Alt+C|chọn file để gửi",
    "Alt+G|nhận file vừa copy bên kia về",
    "|~/Downloads, dán được ở máy này",
    "Alt+V|gõ clipboard thành phím",
    "#Tiếng và micro",
    "RDP|màn Sửa máy (E), mục Âm thanh",
    "VNC|menu, mục Tiếng + micro (qua SSH,",
    "|máy kia là Linux)",
};
const int nhelp_window = sizeof help_window / sizeof *help_window;

const char *const help_files[] = {
    "#Trái: máy này. Phải: máy từ xa",
    "F / X|lên / xuống (có Fn hay không)",
    "Z / C|sang khung trái / phải (hay Tab)",
    "Enter|mở thư mục; ở file thì chép",
    "Backspace|về thư mục cha",
    "Space|đánh dấu nhiều file",
    "G|chép sang khung bên kia",
    "N|tạo thư mục",
    "R|đổi tên",
    "D|xoá (có hỏi lại)",
    "H|hiện / ẩn file ẩn",
    "L|tải lại danh sách",
    "Esc|huỷ chép; không chép thì thoát",
};
const int nhelp_files = sizeof help_files / sizeof *help_files;

/* The list of machines, the form to edit one, and the ways this program calls itself. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "zr.h"

static char self[400];
static const uint16_t type_col[NTYPE] = { 0x2C9F, 0xFC60, 0x3666 };

/* ssh runs us as SSH_ASKPASS: print the password once, then it is gone */
static int askpass(const char *file)
{
    char b[128];
    int fd = open(file, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 1;
    ssize_t n = read(fd, b, sizeof b);
    close(fd);
    unlink(file);
    if (n <= 0) return 1;
    return write(1, b, n) != n || write(1, "\n", 1) != 1;
}

/* inside zeroterm: ssh, and a pause when it failed so the reason can be read */
static int ssh_main(struct host *h)
{
    char *ask = *h->pass ? askfile_make(h->pass) : NULL;
    for (;;) {
        printf("\033]0;%s\007ssh %s%s%s ...\n", h->name, h->user, *h->user ? "@" : "", h->addr);
        fflush(stdout);
        pid_t p = fork();
        if (p == 0) {
            const char *av[32];
            int n = ssh_args(h, av, 32);
            if (ask) { askfile_env(ask); av[n++] = "-o"; av[n++] = "NumberOfPasswordPrompts=1"; }
            av[n++] = "--"; av[n++] = h->addr; av[n] = NULL;
            execvp("ssh", (char **)av);
            perror("ssh");
            _exit(127);
        }
        int st = 0;
        while (p > 0 && waitpid(p, &st, 0) < 0 && errno == EINTR) {}
        if (ask) { unlink(ask); free(ask); ask = NULL; }    /* next time ssh asks by itself */
        if (WIFEXITED(st) && WEXITSTATUS(st) != 255) return 0;
        printf("\n\033[33mEnter: thử lại   Q rồi Enter: thoát\033[0m ");
        fflush(stdout);
        char l[16];
        if (!fgets(l, sizeof l, stdin) || *l == 'q' || *l == 'Q') return 1;
    }
}

/* runs another screen in its own process, so its memory is gone afterwards */
static void run(char **av)
{
    int st = 0;
    fb_fill(0, 0, fb_w, fb_h, 0);
    fb_flush(0, fb_h);
    pid_t p = fork();
    if (p == 0) { execvp(av[0], av); _exit(127); }
    while (p > 0 && waitpid(p, &st, 0) < 0 && errno == EINTR) {}
    input_reset();
    if (p < 0 || (WIFEXITED(st) && WEXITSTATUS(st) == 127)) ui_msg("Không chạy được", av[0]);
    else if (WIFSIGNALED(st)) ui_msg("Phiên bị dừng đột ngột", strsignal(WTERMSIG(st)));
}

static void open_host(int i, int files)
{
    char n[12];
    struct host *h = &hosts[i];
    if (files && h->type != T_SSH) {
        ui_msg("Chép file", "SCP chỉ dùng cho máy kiểu SSH. Bấm N thêm máy kiểu SSH nha.");
        return;
    }
    snprintf(n, sizeof n, "%d", i);
    const char *zt = getenv("ZR_TERM");
    if (h->type == T_SSH && !files) run((char *[]){ (char *)(zt ? zt : "zeroterm"), "-e", self, "--ssh", n, NULL });
    else run((char *[]){ self, files ? "--files" : "--connect", n, NULL });
}

/* ---- form ---- */
enum { R_TYPE, R_NAME, R_ADDR, R_PORT, R_USER, R_PASS, R_SIZE, R_SHARE, R_SOUND, R_SAVE, NROW };

static int edit_host(struct host *h, int isnew)     /* 1 = keep it */
{
    static const char *const lab[NROW] = { "Kiểu", "Tên", "Địa chỉ", "Cổng", "User", "Mật khẩu", "Khổ màn", "Chia file", "Âm thanh", "" };
    struct host o = *h;
    int row = isnew ? R_TYPE : R_NAME, show = 0;
    for (;;) {
        struct keyev k;
        char s[80];
        fb_fill(0, 0, fb_w, fb_h, C_BG);
        ui_bar(isnew ? "Thêm máy" : "Sửa máy", h->name);
        char *val[NROW] = { NULL, h->name, h->addr, h->port, h->user, h->pass, NULL, NULL, NULL, NULL };
        int cap[NROW] = { 0, sizeof h->name, sizeof h->addr, sizeof h->port, sizeof h->user, sizeof h->pass, 0, 0, 0, 0 };
        for (int i = 0, y = 17; i < NROW; i++) {
            if (i >= R_SIZE && i <= R_SOUND && h->type != T_RDP) continue;
            int f = i == row;
            if (i == R_SAVE) {
                fb_fill(72, y, 100, 14, f ? C_SEL : 0x2104);
                fb_textn(F_SM, 104, y + 1, fb_w, "[ Lưu ]", C_FG, TRANSPARENT);
                break;
            }
            fb_textn(F_SM, 6, y + 1, 72, lab[i], f ? C_ACC : C_DIM, TRANSPARENT);
            if (val[i]) {
                ui_field(F_SM, 72, y, fb_w - 6, val[i], i == R_PASS && !show, f);
                const char *hint = *val[i] ? NULL : i == R_PORT ? type_port[h->type] : i == R_ADDR ? "IP hoặc tên máy" :
                                   i == R_PASS ? "trống = hỏi mỗi lần" : i == R_NAME ? "trống = dùng địa chỉ" : NULL;
                if (hint) fb_textn(F_SM, 82, y + 1, fb_w - 6, hint, C_DIM, TRANSPARENT);
            } else {
                if (i == R_TYPE) snprintf(s, sizeof s, "< %s >%s", type_name[h->type], h->type == T_SSH ? "  (có cả SCP)" : "");
                else if (i == R_SHARE) snprintf(s, sizeof s, h->share ? "< Có >  máy kia thấy ~/Downloads" : "< Không >");
                else if (i == R_SOUND) snprintf(s, sizeof s, "< %s >", h->sound == S_HERE ? "Nghe ở máy này" : h->sound == S_MIC ? "Nghe + micro máy này" : h->sound == S_THERE ? "Để máy kia kêu" : "Tắt");
                else snprintf(s, sizeof s, "< %dx%d >%s", rdp_sizes[h->size][0], rdp_sizes[h->size][1],
                              h->size == 0 ? "  dễ đọc nhất" : h->size == NSIZE - 1 ? "  rộng nhất" : "");
                fb_fill(72, y, fb_w - 78, 14, f ? C_SEL : 0x10A2);
                fb_textn(F_SM, 75, y + 1, fb_w - 6, s, C_FG, TRANSPARENT);
            }
            y += 14;
        }
        ui_foot(val[row] ? row == R_PASS ? "Enter:ô_kế Alt+P:hiện Ctrl+V:dán Ctrl+S:lưu Esc:huỷ" : "Enter:ô_kế Ctrl+V:dán Ctrl+S:lưu Esc:huỷ"
                         : row == R_SAVE ? "Enter:lưu Esc:huỷ" : "Fn+Z:trước Fn+C:sau Enter:ô_kế Ctrl+S:lưu Esc:huỷ");
        fb_flush(0, fb_h);
        if (!ui_key(&k)) continue;
        int c = k.key, save = (k.mods & M_CTRL) && (c == 's' || c == 'S'), mv = 0;
        if (c == 27) {
            if (memcmp(&o, h, sizeof o) && !ui_confirm("Bỏ thay đổi?", "Những gì vừa sửa sẽ không được lưu.", "bỏ")) continue;
            return 0;
        }
        if (c == K_HELP) { ui_help(help_main, nhelp_main); continue; }
        if (c == '\r' && row == R_SAVE) save = 1;
        else if (c == '\r' || c == K_DOWN || (c == '\t' && !(k.mods & M_SHIFT))) mv = 1;
        else if (c == K_UP || c == '\t') mv = -1;
        else if (!val[row] && row != R_SAVE && (c == K_LEFT || c == K_RIGHT || c == ' ')) {
            int d = c == K_LEFT ? -1 : 1;
            if (row == R_TYPE) h->type = (h->type + d + NTYPE) % NTYPE;
            else if (row == R_SHARE) h->share = !h->share;
            else if (row == R_SOUND) {       /* shown in this order */
                static const int order[NSOUND] = { S_HERE, S_MIC, S_THERE, S_OFF };
                int i = 0;
                while (order[i] != h->sound) i++;
                h->sound = order[(i + d + NSOUND) % NSOUND];
            }
            else h->size = (h->size + d + NSIZE) % NSIZE;
        } else if (row == R_PASS && (k.mods & M_ALT) && (c == 'p' || c == 'P')) show = !show;
        else if (!save && val[row]) {
            if (row == R_PORT && c >= ' ' && c < 127 && !(k.mods & (M_CTRL | M_ALT)) && (c < '0' || c > '9')) continue;
            ui_edit(val[row], cap[row], k);
        }
        if (mv) {
            row = (row + mv + NROW) % NROW;
            while (row >= R_SIZE && row <= R_SOUND && h->type != T_RDP) row += mv;
        }
        if (save) {
            /* stray spaces are invisible here and break every lookup */
            char *a = h->addr + strspn(h->addr, " ");
            memmove(h->addr, a, strlen(a) + 1);
            for (int n = strlen(h->addr); n && h->addr[n - 1] == ' ';) h->addr[--n] = 0;
            char *amp = strrchr(h->addr, '@');       /* "user@machine" typed the ssh way */
            if (amp && !*h->user) {
                *amp = 0;
                snprintf(h->user, sizeof h->user, "%.63s", h->addr);
                memmove(h->addr, amp + 1, strlen(amp + 1) + 1);
            }
            if (!*h->addr) { row = R_ADDR; ui_msg("Thiếu địa chỉ", "Nhập IP hoặc tên máy trước khi lưu nha."); continue; }
            if (!*h->name) snprintf(h->name, sizeof h->name, "%.47s", h->addr);
            return 1;
        }
    }
}

static void save_all(void)
{
    if (hosts_save()) ui_msg("Không lưu được", strerror(errno));
}

static void draw_list(int sel, int *top)
{
    int rows = (fb_h - 15 - 13 - 2) / 23;
    char s[260];
    fb_fill(0, 0, fb_w, fb_h, C_BG);
    snprintf(s, sizeof s, "%d máy   v" ZR_VERSION, nhosts);
    ui_bar("ZeroRemote", s);
    if (sel < *top) *top = sel;
    if (sel >= *top + rows) *top = sel - rows + 1;
    if (!nhosts) {
        fb_textn(F_MD, 40, 50, fb_w, "Chưa có máy nào", C_FG, TRANSPARENT);
        fb_textn(F_SM, 40, 74, fb_w, "Bấm N để thêm máy RDP, VNC, SSH", C_DIM, TRANSPARENT);
        ui_foot("N:thêm_máy Fn+H:trợ_giúp Esc:thoát");
        fb_flush(0, fb_h);
        return;
    }
    for (int r = 0; r < rows && *top + r < nhosts; r++) {
        const struct host *h = &hosts[*top + r];
        int y = 17 + r * 23, on = *top + r == sel;
        if (on) fb_fill(0, y, fb_w - 3, 22, C_SEL);
        fb_fill(5, y + 4, 28, 14, type_col[h->type]);
        fb_textn(F_SM, 10, y + 5, 34, type_name[h->type], 0, TRANSPARENT);
        fb_textn(F_SM, 40, y, fb_w - 6, h->name, C_FG, TRANSPARENT);
        snprintf(s, sizeof s, "%s%s%s:%d", h->user, *h->user ? "@" : "", h->addr, host_port(h));
        fb_textn(F_TINY, 40, y + 12, fb_w - 6, s, on ? 0xC618 : C_DIM, TRANSPARENT);
    }
    if (nhosts > rows) {
        int hgt = rows * 23, bar = hgt * rows / nhosts;
        fb_fill(fb_w - 2, 17 + (hgt - bar) * *top / (nhosts - rows), 2, bar, C_DIM);
    }
    ui_foot(hosts[sel].type == T_SSH ? "Enter:terminal S:chép_file N:thêm E:sửa D:xoá Esc:thoát"
                                     : "Enter:kết_nối N:thêm E:sửa D:xoá Fn+H:trợ_giúp Esc:thoát");
    fb_flush(0, fb_h);
}

static void list_run(void)
{
    int sel = 0, top = 0;
    for (;;) {
        struct keyev k;
        if (sel >= nhosts) sel = nhosts ? nhosts - 1 : 0;
        draw_list(sel, &top);
        if (!ui_key(&k)) continue;
        int c = k.key >= 'A' && k.key <= 'Z' ? k.key + 32 : k.key;
        switch (c) {
        case K_UP: case 'f': if (nhosts) sel = (sel + nhosts - 1) % nhosts; break;
        case K_DOWN: case 'x': case '\t': if (nhosts) sel = (sel + 1) % nhosts; break;
        case K_HOME: sel = 0; break;
        case K_END: sel = nhosts - 1; break;
        case '\r': if (nhosts) open_host(sel, 0); break;
        case 's': if (nhosts) open_host(sel, 1); break;
        case 'n':
            if (nhosts == MAXHOST) { ui_msg("Đầy rồi", "Tối đa 64 máy."); break; }
            memset(&hosts[nhosts], 0, sizeof *hosts);
            hosts[nhosts].share = 1;
            if (edit_host(&hosts[nhosts], 1)) { sel = nhosts++; save_all(); }
            break;
        case 'e':
            if (nhosts) {
                struct host o = hosts[sel];
                if (edit_host(&hosts[sel], 0)) save_all(); else hosts[sel] = o;
            }
            break;
        case 'd': case K_DEL:
            if (nhosts) {
                char m[120];
                snprintf(m, sizeof m, "Xoá \"%s\" khỏi danh sách?", hosts[sel].name);
                if (!ui_confirm("Xoá máy", m, "xoá")) break;
                memmove(&hosts[sel], &hosts[sel + 1], (nhosts - sel - 1) * sizeof *hosts);
                nhosts--;
                save_all();
            }
            break;
        case K_HELP: ui_help(help_main, nhelp_main); break;
        case 27: case 'q': return;
        }
    }
}

int main(int argc, char **argv)
{
    const char *ask = getenv("ZR_ASKFILE");
    if (ask && (argc < 2 || strncmp(argv[1], "--", 2))) return askpass(ask);

    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    self[n > 0 ? n : 0] = 0;
    const char *mode = argc > 1 ? argv[1] : "";
    int i = argc > 2 ? atoi(argv[2]) : -1;
    int sub = !strcmp(mode, "--connect") || !strcmp(mode, "--files") || !strcmp(mode, "--ssh");
    hosts_load();
    if (argc > 1 && (!sub || i < 0 || i >= nhosts)) {
        printf("zeroremote " ZR_VERSION " - RDP, VNC, SSH, SCP for the M5 CardputerZero\n"
               "  zeroremote                 list of machines\n"
               "  zeroremote --connect N     open the RDP or VNC machine number N (from 0)\n"
               "  zeroremote --ssh N         ssh to machine N in this terminal\n"
               "  zeroremote --files N       copy files with machine N\n");
        return strcmp(mode, "--help") && strcmp(mode, "-h") && strcmp(mode, "--version");
    }
    if (!strcmp(mode, "--ssh")) return ssh_main(&hosts[i]);
    if (ui_init() < 0) return 1;
    if (!strcmp(mode, "--files")) files_run(&hosts[i]);
    else if (!strcmp(mode, "--connect")) {
        if (hosts[i].type == T_SSH) { fprintf(stderr, "zeroremote: machine %d is SSH, use --ssh or --files\n", i); return 1; }
        if (session_run(&hosts[i])) execv(self, argv);      /* a fresh process for a fresh connection */
    } else {
        if (access(cfg_file("guide-seen"), F_OK)) {
            ui_help(help_main, nhelp_main);
            int fd = open(cfg_file("guide-seen"), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
            if (fd >= 0) close(fd);
        }
        list_run();
    }
    fb_fill(0, 0, fb_w, fb_h, 0);
    fb_flush(0, fb_h);
    return 0;
}

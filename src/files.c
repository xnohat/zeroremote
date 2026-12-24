/* Two panes: this machine on the left, the SSH machine on the right. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "zr.h"

#define PATHMAX 2048
struct pane { int remote, n, sel, top; char path[PATHMAX]; struct ent *e; };
static struct pane P[2];
static int cur, hidden, wide;          /* wide: only the left pane, over the whole screen */
static char status[320];
static int status_bad;

#define TOP 26
#define ROWS ((fb_h - TOP - 13 - 11) / 10)

static void say(int bad, const char *s) { status_bad = bad; snprintf(status, sizeof status, "%s", s); }

static void join(char *out, const char *dir, const char *name)
{
    snprintf(out, PATHMAX, "%s%s%s", dir, dir[0] && dir[strlen(dir) - 1] == '/' ? "" : "/", name);
}

static void human(long long b, char *o, int n)
{
    if (b < 1000) snprintf(o, n, "%lld", b);
    else if (b < 1000 * 1024) snprintf(o, n, "%.*fK", b < 10240, b / 1024.);
    else if (b < 1000LL << 20) snprintf(o, n, "%.*fM", b < 10 << 20, b / 1048576.);
    else snprintf(o, n, "%.1fG", b / 1073741824.);
}

/* ---- the same few operations on either side ---- */
static int op_list(int remote, const char *path, struct ent **out)
{
    if (remote) return sf_list(path, out);
    DIR *d = opendir(path);
    struct dirent *de;
    struct ent *v = NULL;
    int n = 0, cap = 0;
    if (!d) { snprintf(sf_err, sizeof sf_err, "%s", strerror(errno)); return -1; }
    while ((de = readdir(d))) {
        struct stat st;
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (n == cap) {
            struct ent *nv = realloc(v, (cap = cap ? cap * 2 : 64) * sizeof *v);
            if (!nv) break;
            v = nv;
        }
        v[n] = (struct ent){ .name = strdup(de->d_name) };
        if (!v[n].name) break;
        if (fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
            v[n].link = S_ISLNK(st.st_mode);
            if (v[n].link && fstatat(dirfd(d), de->d_name, &st, 0) < 0) st.st_mode = 0;
            v[n].mode = st.st_mode; v[n].size = st.st_size; v[n].dir = S_ISDIR(st.st_mode);
        }
        n++;
    }
    closedir(d);
    *out = v;
    return n;
}

static int local_rc(int r) { if (r < 0) snprintf(sf_err, sizeof sf_err, "%s", strerror(errno)); return r; }
static int op_mkdir(int r, const char *p) { return r ? sf_mkdir(p) : local_rc(mkdir(p, 0755)); }
static int op_unlink(int r, const char *p) { return r ? sf_unlink(p) : local_rc(unlink(p)); }
static int op_rmdir(int r, const char *p) { return r ? sf_rmdir(p) : local_rc(rmdir(p)); }
static int op_rename(int r, const char *a, const char *b, int over) { return r ? sf_rename(a, b, over) : local_rc(rename(a, b)); }
static int op_stat(int r, const char *p, struct ent *e)
{
    struct stat st;
    if (r) return sf_stat(p, e);
    if (stat(p, &st) < 0) return -1;
    e->size = st.st_size; e->mode = st.st_mode; e->dir = S_ISDIR(st.st_mode);
    return 0;
}

static void free_ents(struct ent *e, int n)
{
    for (int i = 0; i < n; i++) free(e[i].name);
    free(e);
}

static int cmp(const void *a, const void *b)
{
    const struct ent *x = a, *y = b;
    return x->dir != y->dir ? y->dir - x->dir : strcasecmp(x->name, y->name);
}

/* re-reads a pane, keeping the cursor on keep when it is still there */
static int load(struct pane *p, const char *path, const char *keep)
{
    struct ent *e = NULL;
    char want[300], np[PATHMAX];
    snprintf(want, sizeof want, "%s", keep ? keep : "");
    snprintf(np, sizeof np, "%s", path);
    sf_cancel = 0;
    /* names are at most 255 bytes: from here on join() can never cut a path short */
    if (strlen(np) > PATHMAX - 300) { say(1, "Đường dẫn quá dài"); return -1; }
    int n = op_list(p->remote, np, &e), w = 0;
    if (p->remote) input_reset();       /* a slow server must not pile up repeated keys */
    if (n < 0) { say(1, sf_err); return -1; }
    for (int i = 0; i < n; i++) {
        if (!hidden && e[i].name[0] == '.') free(e[i].name);
        else e[w++] = e[i];
    }
    qsort(e, w, sizeof *e, cmp);
    free_ents(p->e, p->n);
    p->e = e; p->n = w; p->sel = p->top = 0;
    snprintf(p->path, sizeof p->path, "%s", np);
    for (int i = 0; i < w; i++) if (!strcmp(e[i].name, want)) p->sel = i;
    return 0;
}

static void reload(struct pane *p)
{
    char keep[300] = "";
    int s = p->sel;
    if (p->sel < p->n) snprintf(keep, sizeof keep, "%s", p->e[p->sel].name);
    if (load(p, p->path, keep) == 0 && !p->sel && s) p->sel = s < p->n ? s : p->n ? p->n - 1 : 0;
}

/* ---- drawing ---- */
static void draw_pane(int i)
{
    struct pane *p = &P[i];
    int x = i * 160, w = wide ? fb_w : 159, on = i == cur, rows = ROWS;
    char s[300];
    fb_fill(x, 15, w, 10, on ? C_SEL : 0x2104);
    const char *t = p->path;
    int cols = (w - 4) / 5, len = utf8_len(t);
    for (uint32_t c; len > cols; len--) t = utf8_next(t, &c);
    fb_textn(F_TINY, x + 2, 15, x + w, t, C_FG, on ? C_SEL : 0x2104);
    if (p->sel < p->top) p->top = p->sel;
    if (p->sel >= p->top + rows) p->top = p->sel - rows + 1;
    if (!p->n) fb_textn(F_TINY, x + 6, TOP + 4, x + w, "(trống)", C_DIM, TRANSPARENT);
    for (int r = 0; r < rows && p->top + r < p->n; r++) {
        struct ent *e = &p->e[p->top + r];
        int y = TOP + r * 10;
        uint16_t bg = p->top + r == p->sel ? (on ? C_SEL : 0x2104) : C_BG, fg = e->mark ? C_YEL : e->dir ? C_ACC : C_FG;
        char sz[24] = "";
        fb_fill(x, y, w, 10, bg);
        if (!e->dir) human(e->size, sz, sizeof sz);
        int sw = text_width(F_TINY, sz);
        snprintf(s, sizeof s, "%s%.280s%s", e->mark ? "*" : "", e->name, e->dir ? "/" : "");
        fb_textn(F_TINY, x + 2, y, x + w - sw - 6, s, fg, bg);
        fb_textn(F_TINY, x + w - sw - 2, y, x + w, sz, C_DIM, bg);
    }
}

static void draw(const struct host *h)
{
    fb_fill(0, 0, fb_w, fb_h, C_BG);
    ui_bar("Máy này", h->name);
    draw_pane(0);
    draw_pane(1);
    fb_fill(159, 15, 1, fb_h - 28, C_DIM);
    if (*status) {
        fb_fill(0, fb_h - 24, fb_w, 11, C_BG);
        fb_textn(F_TINY, 3, fb_h - 23, fb_w, status, status_bad ? C_RED : C_GRN, C_BG);
    }
    ui_foot("Tab:đổi_khung G:chép Space:chọn D:xoá Fn+H:trợ_giúp");
    fb_flush(0, fb_h);
}

/* ---- copying ---- */
static struct { char name[300]; long long size; long t0, drawn; int files, sending, policy; } X;
enum { ASK, ALL, NONE_ };
static void (*idle_)(void);

static int progress(long long done)
{
    long t = now_ms();
    if (idle_) idle_();
    char a[24], b[24], v[24], s[120];
    if (t - X.drawn < 120) return 0;
    X.drawn = t;
    int x = 20, y = 50, w = fb_w - 40;
    fb_fill(x - 1, y - 1, w + 2, 72, C_ACC);
    fb_fill(x, y, w, 70, C_BG);
    snprintf(s, sizeof s, "%s (%d file xong)", X.sending ? "Đang gửi" : "Đang tải về", X.files);
    fb_textn(F_SM, x + 6, y + 3, x + w, s, C_ACC, TRANSPARENT);
    fb_textn(F_TINY, x + 6, y + 18, x + w - 4, X.name, C_FG, TRANSPARENT);
    fb_fill(x + 6, y + 31, w - 12, 7, 0x2104);
    if (X.size > 0) fb_fill(x + 6, y + 31, (int)((w - 12) * (done < X.size ? done : X.size) / X.size), 7, C_GRN);
    human(done, a, sizeof a);
    human(X.size, b, sizeof b);
    human(t > X.t0 ? done * 1000 / (t - X.t0) : 0, v, sizeof v);
    snprintf(s, sizeof s, "%s / %s   %s/s", a, b, v);
    fb_textn(F_TINY, x + 6, y + 42, x + w, s, C_FG, TRANSPARENT);
    fb_keybar(x + 6, y + 56, x + w, sf_cancel ? ":đang_huỷ..." : "Esc:huỷ", C_BG);
    fb_flush(0, fb_h);
    return 0;
}

static int may_replace(const char *name)        /* 1 yes, 0 skip, -1 stop */
{
    char m[400];
    if (X.policy) return X.policy == ALL;
    snprintf(m, sizeof m, "%.120s\nđã có ở bên kia.", name);
    for (;;) {
        struct keyev k;
        int x = 20, y = 46, w = fb_w - 40;
        fb_fill(x - 1, y - 1, w + 2, 82, C_YEL);
        fb_fill(x, y, w, 80, C_BG);
        ui_para(F_SM, x + 6, y + 5, x + w - 6, m, C_FG);
        fb_keybar(x + 6, y + 48, x + w, "Enter:ghi_đè S:bỏ_qua", C_BG);
        fb_keybar(x + 6, y + 63, x + w, "A:ghi_đè_hết N:bỏ_qua_hết Esc:dừng", C_BG);
        fb_flush(0, fb_h);
        if (!ui_key(&k)) continue;
        switch (k.key) {
        case '\r': return 1;
        case 's': return 0;
        case 'a': X.policy = ALL; return 1;
        case 'n': X.policy = NONE_; return 0;
        case 27: sf_cancel = 1; snprintf(sf_err, sizeof sf_err, "Đã huỷ"); return -1;
        }
    }
}

/* the data goes to NAME.zrpart first, so a broken copy never replaces a good file */
static int copy_file(int from_remote, const char *src, const char *dst, const struct ent *e)
{
    struct ent old;
    char part[PATHMAX + 16];
    int replace = 0, rc, fd;
    if (op_stat(!from_remote, dst, &old) == 0) {
        if (old.dir) { snprintf(sf_err, sizeof sf_err, "Bên kia có thư mục trùng tên"); return -1; }
        int r = may_replace(e->name);
        if (r <= 0) return r;
        replace = 1;
    } else if (!sf_alive()) return -1;
    snprintf(part, sizeof part, "%s.zrpart", dst);
    snprintf(X.name, sizeof X.name, "%s", e->name);
    X.size = e->size; X.t0 = now_ms(); X.drawn = 0; X.sending = !from_remote;
    progress(0);
    if (from_remote) {
        fd = open(part, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) return local_rc(-1);
        rc = sf_get(src, fd);
        if (!rc) fchmod(fd, e->mode ? e->mode & 0777 : 0644);
        if (close(fd) < 0 && !rc) rc = local_rc(-1);
    } else {
        fd = open(src, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return local_rc(-1);
        rc = sf_put(fd, part, e->mode);
        close(fd);
    }
    if (!rc) rc = op_rename(!from_remote, part, dst, replace);
    if (rc) {
        char keep[sizeof sf_err];
        memcpy(keep, sf_err, sizeof keep);
        if (from_remote || sf_alive()) op_unlink(!from_remote, part);
        memcpy(sf_err, keep, sizeof keep);
        return -1;
    }
    X.files++;
    return 0;
}

static int copy_tree(int from_remote, const char *src, const char *dst, const struct ent *e, int depth)
{
    if (sf_cancel) return -1;
    if (!e->dir) {
        if (e->mode && !S_ISREG(e->mode)) return 0;     /* devices, sockets, dangling links */
        return copy_file(from_remote, src, dst, e);
    }
    if (depth > 24) { snprintf(sf_err, sizeof sf_err, "Thư mục lồng quá sâu"); return -1; }
    struct ent st, *v = NULL;
    if (op_stat(!from_remote, dst, &st) < 0) {
        if (!sf_alive() || op_mkdir(!from_remote, dst) < 0) return -1;
    } else if (!st.dir) { snprintf(sf_err, sizeof sf_err, "Bên kia có file trùng tên thư mục"); return -1; }
    int n = op_list(from_remote, src, &v), rc = n < 0 ? -1 : 0;
    char *a = malloc(PATHMAX), *b = malloc(PATHMAX);
    if (!a || !b) rc = -1;
    for (int i = 0; i < n && !rc; i++) {
        if (v[i].link && v[i].dir) continue;            /* a linked folder may lead back up */
        if (strlen(src) + strlen(dst) + strlen(v[i].name) + 24 > PATHMAX) { snprintf(sf_err, sizeof sf_err, "Đường dẫn quá dài"); rc = -1; break; }
        join(a, src, v[i].name);
        join(b, dst, v[i].name);
        rc = copy_tree(from_remote, a, b, &v[i], depth + 1);
    }
    free(a); free(b);
    if (n > 0) free_ents(v, n);
    return rc;
}

static int marked(struct pane *p)
{
    int c = 0;
    for (int i = 0; i < p->n; i++) c += p->e[i].mark;
    return c;
}

static void copy(void)
{
    struct pane *s = &P[cur], *d = &P[!cur];
    char a[PATHMAX], b[PATHMAX], m[120];
    int many = marked(s), rc = 0;
    if (!s->n) return;
    memset(&X, 0, sizeof X);
    sf_cancel = 0;
    *sf_err = 0;
    sf_progress = progress;
    for (int i = 0; i < s->n && !rc; i++) {
        if (many ? !s->e[i].mark : i != s->sel) continue;
        join(a, s->path, s->e[i].name);
        join(b, d->path, s->e[i].name);
        rc = copy_tree(s->remote, a, b, &s->e[i], 0);
        if (!rc) s->e[i].mark = 0;
    }
    sf_progress = NULL;
    sf_cancel = 0;
    if (rc) { char t[200]; snprintf(t, sizeof t, "%.180s", *sf_err ? sf_err : "Chép lỗi"); if (sf_alive() || !d->remote) reload(d); say(1, t); }
    else { snprintf(m, sizeof m, "Đã chép %d file", X.files); reload(d); say(0, m); }
}

static int delete_tree(int r, const char *p, const struct ent *e, int depth)
{
    if (sf_cancel || depth > 24) return -1;
    if (!e->dir || e->link) return op_unlink(r, p);
    struct ent *v = NULL;
    int n = op_list(r, p, &v), rc = n < 0 ? -1 : 0;
    char *a = malloc(PATHMAX);
    for (int i = 0; a && i < n && !rc; i++) {
        if (strlen(p) + strlen(v[i].name) + 2 > PATHMAX) { rc = -1; break; }
        join(a, p, v[i].name);
        rc = delete_tree(r, a, &v[i], depth + 1);
    }
    free(a);
    if (n > 0) free_ents(v, n);
    return rc ? rc : op_rmdir(r, p);
}

static void delete_(void)
{
    struct pane *p = &P[cur];
    char a[PATHMAX], m[420];
    int many = marked(p), rc = 0;
    if (!p->n) return;
    if (many) snprintf(m, sizeof m, "Xoá %d mục đã chọn ở %s?", many, p->remote ? "máy từ xa" : "máy này");
    else snprintf(m, sizeof m, "Xoá %s \"%.100s\" ở %s?", p->e[p->sel].dir ? "cả thư mục" : "file", p->e[p->sel].name,
                  p->remote ? "máy từ xa" : "máy này");
    strcat(m, "\nKhông lấy lại được.");
    if (!ui_confirm("Xoá", m, "xoá")) return;
    sf_cancel = 0;
    for (int i = 0; i < p->n && !rc; i++) {
        if (many ? !p->e[i].mark : i != p->sel) continue;
        join(a, p->path, p->e[i].name);
        rc = delete_tree(p->remote, a, &p->e[i], 0);
    }
    char t[200];
    snprintf(t, sizeof t, "%.180s", rc ? (*sf_err ? sf_err : "Xoá lỗi") : "Đã xoá");
    sf_cancel = 0;
    if (sf_alive() || !p->remote) reload(p);
    say(rc != 0, t);
}

static void name_op(int mk)
{
    struct pane *p = &P[cur];
    char name[256] = "", a[PATHMAX], b[PATHMAX];
    struct ent e;
    if (!mk && !p->n) return;
    if (!mk) snprintf(name, sizeof name, "%s", p->e[p->sel].name);
    if (!ui_prompt(mk ? "Tạo thư mục" : "Đổi tên", "Tên mới:", name, sizeof name, 0) || !*name) return;
    if (strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) { say(1, "Tên không hợp lệ"); return; }
    join(b, p->path, name);
    if (op_stat(p->remote, b, &e) == 0) { say(1, "Tên này đã có"); return; }
    if (!mk) join(a, p->path, p->e[p->sel].name);
    if ((mk ? op_mkdir(p->remote, b) : op_rename(p->remote, a, b, 0)) < 0) { say(1, sf_err); return; }
    if (load(p, p->path, name) == 0) say(0, mk ? "Đã tạo" : "Đã đổi tên");
}

static void up(struct pane *p)
{
    char np[PATHMAX], keep[300];
    snprintf(np, sizeof np, "%s", p->path);
    char *s = strrchr(np, '/');
    if (!s || !s[1]) return;
    snprintf(keep, sizeof keep, "%s", s + 1);
    s[s == np] = 0;
    load(p, np, keep);
}

static int connect_(struct host *h)
{
    int rc;
    char msg[200], pw[96];
    snprintf(pw, sizeof pw, "%s", h->pass);
    snprintf(msg, sizeof msg, "SFTP %s:%d", h->addr, host_port(h));
    for (;;) {
        fb_fill(0, 0, fb_w, fb_h, 0);
        ui_busy("Đang kết nối...", msg);
        rc = sf_connect(h, *pw ? pw : NULL);
        if (!rc) { snprintf(h->pass, sizeof h->pass, "%s", pw); return 0; }
        fb_fill(0, 0, fb_w, fb_h, 0);
        if (rc == -2) {
            const char *t = *pw ? "Sai mật khẩu" : h->name;
            char lab[120];
            snprintf(lab, sizeof lab, "Mật khẩu của %.60s:", *h->user ? h->user : "user");
            *pw = 0;
            if (!ui_prompt(t, lab, pw, sizeof pw, 1)) return -1;
        } else if (!strcmp(sf_err, "Đã huỷ") || !ui_confirm("Không kết nối được", sf_err, "thử_lại")) return -1;
    }
}

/* ---- used from inside a remote session ---- */
int files_login(struct host *h) { return sf_alive() ? 0 : connect_(h); }

int files_pick(char ***out)
{
    static char last[PATHMAX];
    struct pane *p = &P[0];
    char np[PATHMAX];
    int n = 0;
    P[0].remote = 0;
    cur = 0;
    wide = 1;
    *status = 0;
    if (!*last || load(p, last, NULL) < 0) load(p, share_dir(), NULL);
    for (;;) {
        struct keyev k;
        fb_fill(0, 0, fb_w, fb_h, C_BG);
        ui_bar("Chọn file để gửi", "máy này");
        draw_pane(0);
        if (*status) fb_textn(F_TINY, 3, fb_h - 23, fb_w, status, status_bad ? C_RED : C_GRN, C_BG);
        ui_foot("Enter:mở/gửi Space:đánh_dấu G:gửi Esc:huỷ");
        fb_flush(0, fb_h);
        if (!ui_key(&k)) continue;
        *status = 0;
        int c = k.key >= 'A' && k.key <= 'Z' ? k.key + 32 : k.key, send = 0;
        switch (c) {
        case K_UP: case 'f': if (p->sel > 0) p->sel--; break;
        case K_DOWN: case 'x': if (p->sel < p->n - 1) p->sel++; break;
        case K_PGUP: p->sel = p->sel > ROWS ? p->sel - ROWS : 0; break;
        case K_PGDN: p->sel = p->sel + ROWS < p->n ? p->sel + ROWS : p->n ? p->n - 1 : 0; break;
        case K_LEFT: case 'z': case 127: up(p); break;
        case ' ': if (p->n) { p->e[p->sel].mark ^= 1; if (p->sel < p->n - 1) p->sel++; } break;
        case 'h': hidden = !hidden; reload(p); break;
        case 'g': send = 1; break;
        case '\r': case K_RIGHT: case 'c':
            if (!p->n) break;
            if (p->e[p->sel].dir) { join(np, p->path, p->e[p->sel].name); load(p, np, NULL); }
            else if (c == '\r') send = 1;
            break;
        case 27: wide = 0; return 0;
        }
        if (!send || !p->n) continue;
        int many = marked(p);
        char **v = calloc(many ? many : 1, sizeof *v);
        for (int i = 0; v && i < p->n; i++) {
            if (many ? !p->e[i].mark : i != p->sel) continue;
            join(np, p->path, p->e[i].name);
            if ((v[n] = strdup(np))) n++;
        }
        snprintf(last, sizeof last, "%s", p->path);
        wide = 0;
        *out = v;
        return n;
    }
}

/* copies each path into dir on the other side */
static int transfer(int from_remote, char **paths, int n, const char *dir, char **got, int *ngot, void (*idle)(void))
{
    char dst[PATHMAX];
    int rc = 0;
    memset(&X, 0, sizeof X);
    sf_cancel = 0;
    *sf_err = 0;
    sf_progress = progress;
    idle_ = idle;
    for (int i = 0; i < n && !rc; i++) {
        struct ent e = {0};
        char *name = strrchr(paths[i], '/') + 1;
        if (strlen(dir) + strlen(name) + 24 > PATHMAX) { snprintf(sf_err, sizeof sf_err, "Đường dẫn quá dài"); rc = -1; break; }
        if (op_stat(from_remote, paths[i], &e) < 0) {
            if (!*sf_err) snprintf(sf_err, sizeof sf_err, "Không đọc được %.200s", name);
            rc = -1;
            break;
        }
        e.name = name;
        join(dst, dir, name);
        int before = X.files;
        rc = copy_tree(from_remote, paths[i], dst, &e, 0);
        if (!rc && got && (e.dir || X.files > before) && (got[*ngot] = strdup(dst))) ++*ngot;
    }
    sf_progress = NULL;
    idle_ = NULL;
    sf_cancel = 0;
    return rc ? -1 : X.files;
}

int files_send(struct host *h, char **paths, int n, char *where, int wn, void (*idle)(void))
{
    struct ent e = {0};
    char home[PATHMAX];
    if (!sf_alive() && connect_(h) < 0) return -1;
    if (sf_realpath(".", home, sizeof home - 16) < 0) return -1;
    size_t l = strlen(home);
    snprintf(home + l, sizeof home - l, "%sDownloads", l && home[l - 1] == '/' ? "" : "/");
    if (sf_stat(home, &e) < 0 || !e.dir) home[l] = 0;
    snprintf(where, wn, "%s", home);
    return transfer(0, paths, n, home, NULL, NULL, idle);
}

int files_fetch(struct host *h, char **paths, int n, char **got, int *ngot, void (*idle)(void))
{
    *ngot = 0;
    if (!sf_alive() && connect_(h) < 0) return -1;
    return transfer(1, paths, n, share_dir(), got, ngot, idle);
}

int files_run(struct host *h)
{
    char home[PATHMAX];
    if (connect_(h) < 0) return 0;
    P[1].remote = 1;
    if (sf_realpath(".", home, sizeof home) < 0) snprintf(home, sizeof home, "/");
    load(&P[1], home, NULL);
    snprintf(home, sizeof home, "%s", getenv("HOME") ? getenv("HOME") : "/");
    load(&P[0], home, NULL);
    for (;;) {
        struct pane *p = &P[cur];
        struct keyev k;
        if (!sf_alive()) {
            char m[330];
            snprintf(m, sizeof m, "%s", *sf_err ? sf_err : "Mất kết nối SSH");
            if (!ui_confirm("Mất kết nối", m, "kết_nối_lại") || connect_(h) < 0) break;
            reload(&P[1]);
        }
        draw(h);
        if (!ui_key(&k)) continue;
        *status = 0;
        int c = k.key >= 'A' && k.key <= 'Z' ? k.key + 32 : k.key;
        switch (c) {
        case K_UP: case 'f': if (p->sel > 0) p->sel--; break;
        case K_DOWN: case 'x': if (p->sel < p->n - 1) p->sel++; break;
        case K_PGUP: p->sel = p->sel > ROWS ? p->sel - ROWS : 0; break;
        case K_PGDN: p->sel = p->sel + ROWS < p->n ? p->sel + ROWS : p->n ? p->n - 1 : 0; break;
        case K_HOME: p->sel = 0; break;
        case K_END: p->sel = p->n ? p->n - 1 : 0; break;
        case K_LEFT: case 'z': cur = 0; break;
        case K_RIGHT: case 'c': cur = 1; break;
        case '\t': cur = !cur; break;
        case ' ':
            if (!p->n) break;
            p->e[p->sel].mark ^= 1;
            if (p->sel < p->n - 1) p->sel++;
            break;
        case '\r':
            if (!p->n) break;
            if (p->e[p->sel].dir) {
                char np[PATHMAX];
                join(np, p->path, p->e[p->sel].name);
                load(p, np, NULL);
            } else copy();
            break;
        case 127: up(p); break;
        case 'g': copy(); break;
        case 'd': case K_DEL: delete_(); break;
        case 'n': name_op(1); break;
        case 'r': name_op(0); break;
        case 'l': reload(p); break;
        case 'h': hidden = !hidden; reload(&P[0]); reload(&P[1]); break;
        case K_HELP: ui_help(help_files, nhelp_files); break;
        case 27: sf_close(); return 0;
        }
    }
    sf_close();
    return 0;
}

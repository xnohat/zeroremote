/* SFTP version 3 spoken to "ssh -s host sftp": OpenSSH does the network, the keys and
 * known_hosts, this file only moves files. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "zr.h"

enum { INIT = 1, VERSION, OPEN, CLOSE, READ, WRITE, LSTAT, SETSTAT = 9, OPENDIR = 11, READDIR, REMOVE, MKDIR,
       RMDIR, REALPATH, STAT, RENAME, STATUS = 101, HANDLE_, DATA, NAME, ATTRS, EXTENDED = 200 };
#define CHUNK 32768
#define INFLIGHT 16
#define MAXPKT (300 * 1024)

char sf_err[320];
int sf_cancel;
int (*sf_progress)(long long done);

static pid_t pid;
static int wfd = -1, rfd = -1;
static uint32_t next_id;
static uint8_t *pk;             /* the packet read last */
static uint32_t pklen, pkcap, at;
static int posix_rename;
static char errfile[200];

/* ---- ssh command line and password hand-over ---- */
static const char *rundir(void)
{
    const char *r = getenv("XDG_RUNTIME_DIR");
    return r && *r && !access(r, W_OK) ? r : "/tmp";
}

char *askfile_make(const char *pass)
{
    char *p;
    if (asprintf(&p, "%s/zr-ask-XXXXXX", rundir()) < 0) return NULL;
    int fd = mkostemp(p, O_CLOEXEC);            /* mode 0600 */
    if (fd < 0 || write(fd, pass, strlen(pass)) != (ssize_t)strlen(pass)) {
        if (fd >= 0) { close(fd); unlink(p); }
        free(p);
        return NULL;
    }
    close(fd);
    return p;
}

void askfile_env(const char *path)
{
    char self[400];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    self[n > 0 ? n : 0] = 0;
    setenv("SSH_ASKPASS", self, 1);
    setenv("SSH_ASKPASS_REQUIRE", "force", 1);
    setenv("ZR_ASKFILE", path, 1);
}

int ssh_args(const struct host *h, const char **av, int max)
{
    static char port[8];
    int n = 0;
    snprintf(port, sizeof port, "%d", host_port(h));
    av[n++] = "ssh";
    av[n++] = "-o"; av[n++] = "StrictHostKeyChecking=accept-new";
    av[n++] = "-o"; av[n++] = "ConnectTimeout=12";
    av[n++] = "-o"; av[n++] = "ServerAliveInterval=20";
    av[n++] = "-p"; av[n++] = port;
    if (*h->user) { av[n++] = "-l"; av[n++] = h->user; }
    av[n] = NULL;
    return n;
}

/* ---- transport ---- */
int sf_alive(void) { return rfd >= 0; }

static int dead(void)
{
    if (rfd >= 0) {
        close(rfd); close(wfd);
        rfd = wfd = -1;
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
    }
    if (!*sf_err) snprintf(sf_err, sizeof sf_err, "Mất kết nối SSH");
    return -1;
}

void sf_close(void) { dead(); *sf_err = 0; if (*errfile) unlink(errfile); }

/* waits for the pipe while watching for Esc; -1 when the peer hangs after a cancel */
static int io_wait(int fd, short ev)
{
    static long since;
    for (;;) {
        struct keyev q[8];
        unsigned ready;
        int n = ui_wait(q, 8, &fd, &ev, 1, 1000, &ready);
        for (int i = 0; i < n; i++) if (q[i].val == 1 && q[i].key == 27 && !sf_cancel) { sf_cancel = 1; since = now_ms(); }
        if (ready) return 0;
        if (sf_cancel && now_ms() - since > 4000) return -1;
    }
}

static int xwrite(const void *b, size_t n)
{
    const char *p = b;
    while (n) {
        ssize_t r = write(wfd, p, n);
        if (r > 0) { p += r; n -= r; continue; }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == EAGAIN) { if (io_wait(wfd, POLLOUT) < 0) return dead(); continue; }
        return dead();
    }
    return 0;
}

static int xread(void *b, size_t n)
{
    char *p = b;
    while (n) {
        ssize_t r = read(rfd, p, n);
        if (r > 0) { p += r; n -= r; continue; }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == EAGAIN) { if (io_wait(rfd, POLLIN) < 0) return dead(); continue; }
        return dead();
    }
    return 0;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

/* ---- building requests ---- */
static uint8_t rq[8192];
static uint32_t rl;
static void p8(int v) { rq[rl++] = v; }
static void p32(uint32_t v) { p8(v >> 24); p8(v >> 16); p8(v >> 8); p8(v); }
static void p64(uint64_t v) { p32(v >> 32); p32(v); }
static void pstr(const void *s, uint32_t n)
{
    if (rl + n + 64 > sizeof rq) n = 0;         /* longer than any path: the server will refuse it */
    p32(n);
    memcpy(rq + rl, s, n);
    rl += n;
}
static uint32_t begin(int type) { rl = 4; p8(type); p32(++next_id); return next_id; }
static int finish(const void *data, uint32_t n)     /* data follows as a string */
{
    if (data) p32(n);
    uint32_t len = rl - 4 + (data ? n : 0);
    rq[0] = len >> 24; rq[1] = len >> 16; rq[2] = len >> 8; rq[3] = len;
    if (xwrite(rq, rl) < 0) return -1;
    return data ? xwrite(data, n) : 0;
}

/* ---- reading replies ---- */
static int packet(void)         /* type or -1 */
{
    uint8_t l[4];
    if (rfd < 0 || xread(l, 4) < 0) return -1;
    pklen = be32(l);
    if (pklen < 1 || pklen > MAXPKT) { snprintf(sf_err, sizeof sf_err, "Máy kia trả lời không phải SFTP"); return dead(); }
    if (pklen > pkcap) {
        uint8_t *n = realloc(pk, pklen);
        if (!n) { snprintf(sf_err, sizeof sf_err, "Thiếu bộ nhớ"); return dead(); }
        pk = n; pkcap = pklen;
    }
    if (xread(pk, pklen) < 0) return -1;
    at = 1;
    return pk[0];
}
static uint32_t g32(void) { if (at + 4 > pklen) { at = pklen; return 0; } at += 4; return be32(pk + at - 4); }
static uint64_t g64(void) { uint64_t h = g32(); return h << 32 | g32(); }
static const uint8_t *gstr(uint32_t *n)
{
    *n = g32();
    if (*n > pklen - at) *n = pklen - at;
    at += *n;
    return pk + at - *n;
}

static void gattr(struct ent *e)
{
    uint32_t f = g32(), n;
    e->size = f & 1 ? (long long)g64() : 0;
    if (f & 2) { g32(); g32(); }
    e->mode = f & 4 ? g32() : 0;
    if (f & 8) { g32(); g32(); }
    if (f & 0x80000000u) for (uint32_t c = g32(); c && at < pklen; c--) { gstr(&n); gstr(&n); }
    e->dir = S_ISDIR(e->mode);
    e->link = S_ISLNK(e->mode);
}

static int status_code(void)    /* after the id was read */
{
    static const char *const msg[] = { "", "Hết file", "Không có file/thư mục này", "Không có quyền", "Máy kia báo lỗi",
        "Yêu cầu sai", "Chưa có kết nối", "Mất kết nối", "Máy kia không hỗ trợ" };
    uint32_t c = g32(), n;
    const uint8_t *s = gstr(&n);
    if (c == 4 && n) snprintf(sf_err, sizeof sf_err, "Máy kia báo: %.*s", (int)(n > 150 ? 150 : n), s);
    else if (c) snprintf(sf_err, sizeof sf_err, "%s", c < 9 ? msg[c] : "Lỗi không rõ");
    return c;
}

/* waits for the answer to the request just sent; -1 on error or a type we did not want */
static int answer(uint32_t id, int want)
{
    int t = packet();
    if (t < 0) return -1;
    if (g32() != id) { snprintf(sf_err, sizeof sf_err, "SFTP lệch gói tin"); return dead(); }
    if (t == STATUS) {
        int c = status_code();
        return want == STATUS && !c ? 0 : -1;
    }
    return t == want ? 0 : -1;
}

static int simple(int type, const char *path)
{
    uint32_t id = begin(type);
    pstr(path, strlen(path));
    if (type == MKDIR) p32(0);
    return finish(NULL, 0) < 0 ? -1 : answer(id, STATUS);
}
int sf_mkdir(const char *p) { return simple(MKDIR, p); }
int sf_unlink(const char *p) { return simple(REMOVE, p); }
int sf_rmdir(const char *p) { return simple(RMDIR, p); }

int sf_rename(const char *from, const char *to, int replace)
{
    uint32_t id;
    if (replace && posix_rename) {
        id = begin(EXTENDED);
        pstr("posix-rename@openssh.com", 24);
    } else {
        if (replace) { sf_unlink(to); if (!sf_alive()) return -1; }
        id = begin(RENAME);
    }
    pstr(from, strlen(from));
    pstr(to, strlen(to));
    return finish(NULL, 0) < 0 ? -1 : answer(id, STATUS);
}

int sf_realpath(const char *p, char *out, int n)
{
    uint32_t id = begin(REALPATH), l;
    pstr(p, strlen(p));
    if (finish(NULL, 0) < 0 || answer(id, NAME) < 0 || g32() < 1) return -1;
    const uint8_t *s = gstr(&l);
    if ((int)l >= n) return -1;
    memcpy(out, s, l);
    out[l] = 0;
    return 0;
}

int sf_stat(const char *p, struct ent *e)
{
    uint32_t id = begin(STAT);
    pstr(p, strlen(p));
    if (finish(NULL, 0) < 0 || answer(id, ATTRS) < 0) return -1;
    gattr(e);
    return 0;
}

static uint8_t hnd[256];
static uint32_t hl;
static int get_handle(uint32_t id)
{
    uint32_t n;
    if (finish(NULL, 0) < 0 || answer(id, HANDLE_) < 0) return -1;
    const uint8_t *s = gstr(&n);
    if (n > sizeof hnd) return -1;
    memcpy(hnd, s, n);
    hl = n;
    return 0;
}
static int close_handle(void)
{
    uint32_t id = begin(CLOSE);
    pstr(hnd, hl);
    return finish(NULL, 0) < 0 ? -1 : answer(id, STATUS);
}

int sf_list(const char *path, struct ent **out)
{
    struct ent *v = NULL;
    int n = 0, cap = 0, bad = 0;
    uint32_t id = begin(OPENDIR), l;
    *out = NULL;
    pstr(path, strlen(path));
    if (get_handle(id) < 0) return -1;
    for (;;) {
        id = begin(READDIR);
        pstr(hnd, hl);
        if (finish(NULL, 0) < 0) { bad = 1; break; }
        int t = packet();
        if (t < 0) { bad = 1; break; }
        g32();
        if (t == STATUS) { bad = status_code() != 1; break; }
        if (t != NAME) { bad = 1; break; }
        for (uint32_t c = g32(); c && at < pklen; c--) {
            struct ent e = {0};
            const uint8_t *s = gstr(&l);
            char *name = strndup((const char *)s, l);
            gstr(&l);           /* the "ls -l" line */
            gattr(&e);
            /* a name with a slash would escape the folder we copy into */
            if (!name || !*name || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) { free(name); continue; }
            if (n == cap) {
                struct ent *nv = realloc(v, (cap = cap ? cap * 2 : 64) * sizeof *v);
                if (!nv) { free(name); bad = 1; break; }
                v = nv;
            }
            e.name = name;
            v[n++] = e;
        }
        if (bad) break;
    }
    if (sf_alive()) {
        char keep[sizeof sf_err];
        memcpy(keep, sf_err, sizeof keep);
        close_handle();
        memcpy(sf_err, keep, sizeof keep);
    }
    if (bad) {
        for (int i = 0; i < n; i++) free(v[i].name);
        free(v);
        return -1;
    }
    for (int i = 0; i < n; i++) {       /* where do links lead */
        char p[2048];
        struct ent e;
        if (!v[i].link) continue;
        snprintf(p, sizeof p, "%s/%s", path, v[i].name);
        if (sf_stat(p, &e) == 0) { v[i].dir = e.dir; v[i].size = e.size; v[i].mode = e.mode; }
    }
    *sf_err = 0;
    *out = v;
    return n;
}

/* ---- file contents: several requests under way, answers in any order ---- */
struct slot { uint32_t id, len; uint64_t off; int used; };

int sf_get(const char *remote, int fd)
{
    struct slot s[INFLIGHT] = {0};
    uint64_t next = 0;
    long long done = 0;
    int eof = 0, busy = 0, rc = 0;
    uint32_t id = begin(OPEN);
    pstr(remote, strlen(remote));
    p32(1);
    p32(0);
    if (get_handle(id) < 0) return -1;
    while (!eof || busy) {
        for (int i = 0; i < INFLIGHT && !eof; i++) {
            if (s[i].used) continue;
            s[i] = (struct slot){ .off = next, .len = CHUNK, .used = 1 };
            s[i].id = begin(READ);
            pstr(hnd, hl); p64(s[i].off); p32(s[i].len);
            if (finish(NULL, 0) < 0) return -1;
            next += CHUNK;
            busy++;
        }
        int t = packet(), i;
        if (t < 0) return -1;
        id = g32();
        for (i = 0; i < INFLIGHT; i++) if (s[i].used && s[i].id == id) break;
        if (i == INFLIGHT) { snprintf(sf_err, sizeof sf_err, "SFTP lệch gói tin"); return dead(); }
        if (t == DATA) {
            uint32_t n;
            const uint8_t *d = gstr(&n);
            if (!rc && n && pwrite(fd, d, n, s[i].off) != (ssize_t)n) {
                snprintf(sf_err, sizeof sf_err, "Ghi file lỗi: %s", strerror(errno));
                rc = -1; eof = 1;
            }
            done += n;
            if (!rc && n && n < s[i].len) {     /* a short answer: ask for the rest */
                s[i].off += n; s[i].len -= n;
                s[i].id = begin(READ);
                pstr(hnd, hl); p64(s[i].off); p32(s[i].len);
                if (finish(NULL, 0) < 0) return -1;
                continue;
            }
        } else if (t != STATUS || status_code() != 1) { rc = -1; eof = 1; }
        else eof = 1;
        s[i].used = 0;
        busy--;
        if (sf_progress) sf_progress(done);
        if (sf_cancel && !rc) { rc = -1; eof = 1; snprintf(sf_err, sizeof sf_err, "Đã huỷ"); }
    }
    char keep[sizeof sf_err];
    memcpy(keep, sf_err, sizeof keep);
    if (close_handle() < 0 && !sf_alive()) return -1;
    memcpy(sf_err, keep, sizeof keep);
    return rc;
}

int sf_put(int fd, const char *remote, unsigned mode)
{
    static uint8_t buf[CHUNK];
    long long done = 0;
    uint64_t off = 0;
    int eof = 0, busy = 0, rc = 0;
    uint32_t id = begin(OPEN);
    pstr(remote, strlen(remote));
    p32(2 | 8 | 16);            /* write, create, truncate */
    p32(4);
    p32(mode & 0777);
    if (get_handle(id) < 0) return -1;
    while (!eof || busy) {
        while (!eof && busy < INFLIGHT) {
            ssize_t n = pread(fd, buf, CHUNK, off);
            if (n < 0) { snprintf(sf_err, sizeof sf_err, "Đọc file lỗi: %s", strerror(errno)); rc = -1; }
            if (n <= 0) { eof = 1; break; }
            begin(WRITE);
            pstr(hnd, hl); p64(off);
            if (finish(buf, n) < 0) return -1;
            off += n;
            busy++;
        }
        if (!busy) break;
        int t = packet();
        if (t < 0) return -1;
        g32();
        if ((t != STATUS || status_code()) && !rc) { rc = -1; eof = 1; }
        busy--;
        done = (long long)off - (long long)busy * CHUNK;
        if (sf_progress) sf_progress(done > 0 ? done : 0);
        if (sf_cancel && !rc) { rc = -1; eof = 1; snprintf(sf_err, sizeof sf_err, "Đã huỷ"); }
    }
    char keep[sizeof sf_err];
    memcpy(keep, sf_err, sizeof keep);
    if (close_handle() < 0 && !rc) return -1;   /* a full disk may only show up here */
    memcpy(sf_err, keep, sizeof keep);
    return rc;
}

/* ---- connection ---- */
static void read_errfile(const struct host *h)
{
    char b[1024], *l = b;
    int fd = open(errfile, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? 0 : read(fd, b, sizeof b - 1);
    if (fd >= 0) close(fd);
    b[n > 0 ? n : 0] = 0;
    for (char *p = b; *p; p++) if (*p == '\r') *p = ' ';
    while (n > 0 && (b[n - 1] == '\n' || b[n - 1] == ' ')) b[--n] = 0;
    if (strstr(b, "IDENTIFICATION HAS CHANGED")) {
        char t[100];
        if (host_port(h) == 22) snprintf(t, sizeof t, "%.80s", h->addr);
        else snprintf(t, sizeof t, "'[%.80s]:%d'", h->addr, host_port(h));
        snprintf(sf_err, sizeof sf_err, "Khoá của máy này đã ĐỔI so với lần trước. Nếu chắc là đúng máy, gõ trong ZeroTerm: ssh-keygen -R %s", t);
    } else {
        if (strrchr(b, '\n')) l = strrchr(b, '\n') + 1;
        if (*l) snprintf(sf_err, sizeof sf_err, "%s", l);
    }
}

int sf_connect(const struct host *h, const char *pass)
{
    int in[2], out[2];
    char *ask = askfile_make(pass ? pass : "");
    *sf_err = 0;
    sf_cancel = 0;
    if (!ask) { snprintf(sf_err, sizeof sf_err, "Không tạo được file tạm"); return -1; }
    if (!pass) unlink(ask);         /* askpass then fails at once: only keys are tried */
    snprintf(errfile, sizeof errfile, "%s/zr-err-%d", rundir(), (int)getpid());
    unlink(errfile);
    if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC)) { unlink(ask); free(ask); return -1; }
    pid = fork();
    if (pid == 0) {
        const char *av[32];
        int n = ssh_args(h, av, 32), ef = open(errfile, O_WRONLY | O_CREAT | O_EXCL, 0600);
        dup2(in[0], 0); dup2(out[1], 1);
        if (ef >= 0) dup2(ef, 2);
        askfile_env(ask);
        signal(SIGPIPE, SIG_DFL);
        av[n++] = "-o"; av[n++] = "NumberOfPasswordPrompts=1";
        av[n++] = "-s"; av[n++] = "--"; av[n++] = h->addr; av[n++] = "sftp"; av[n] = NULL;
        execvp("ssh", (char **)av);
        _exit(127);
    }
    close(in[0]); close(out[1]);
    wfd = in[1]; rfd = out[0];
    fcntl(wfd, F_SETFL, O_NONBLOCK);
    fcntl(rfd, F_SETFL, O_NONBLOCK);
    rl = 4; p8(INIT); p32(3);
    int t = finish(NULL, 0) < 0 ? -1 : packet();
    unlink(ask);
    free(ask);
    if (t != VERSION) {
        int cancelled = sf_cancel;
        dead();
        if (cancelled) snprintf(sf_err, sizeof sf_err, "Đã huỷ");
        else read_errfile(h);
        unlink(errfile);
        return !cancelled && strstr(sf_err, "Permission denied") ? -2 : -1;
    }
    g32();
    posix_rename = 0;
    while (at < pklen) {
        uint32_t n, m;
        const uint8_t *k = gstr(&n);
        gstr(&m);
        if (n == 24 && !memcmp(k, "posix-rename@openssh.com", 24)) posix_rename = 1;
    }
    return 0;
}

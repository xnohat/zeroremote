/* Clipboard store: one file per entry in ~/.local/share/zeroterm/clip.
 * The newest entry is the current clipboard. Sharing a directory lets the
 * terminal, the web page and the ztcopy/ztpaste commands agree without IPC.
 */
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "zr.h"

static char dir[400];

static void mkdirs(char *p, mode_t leaf)    /* mkdir -p */
{
    for (char *q = p + 1; *q; q++)
        if (*q == '/') { *q = 0; mkdir(p, 0755); *q = '/'; }
    mkdir(p, leaf);
}

static const char *clipdir(void)
{
    if (dir[0]) return dir;
    const char *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
    if (x && *x) snprintf(dir, sizeof dir, "%.360s/zeroterm/clip", x);
    else snprintf(dir, sizeof dir, "%.340s/.local/share/zeroterm/clip", h ? h : "/tmp");
    mkdirs(dir, 0700);
    return dir;
}

static int cmp_desc(const void *a, const void *b) { return *(const int *)b - *(const int *)a; }

int clip_list(int *ids, int max)
{
    int n = 0;
    DIR *d = opendir(clipdir());
    struct dirent *e;
    if (!d) return 0;
    while ((e = readdir(d))) {
        char *end;
        long v = strtol(e->d_name, &end, 10);
        if (end == e->d_name || *end || v <= 0) continue;
        if (n < max) ids[n++] = (int)v;
    }
    closedir(d);
    qsort(ids, n, sizeof ids[0], cmp_desc);
    return n;
}

static void path_of(char *p, size_t n, int id) { snprintf(p, n, "%s/%08d", clipdir(), id); }

char *clip_get(int id, int *len)
{
    char p[440];
    int ids[CLIP_KEEP + 8];
    *len = 0;
    if (id == 0) {
        if (clip_list(ids, CLIP_KEEP + 8) == 0) return NULL;
        id = ids[0];
    }
    path_of(p, sizeof p, id);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    char *buf = malloc(CLIP_MAX + 1);
    int n = 0, r;
    while (buf && n < CLIP_MAX && (r = read(fd, buf + n, CLIP_MAX - n)) > 0) n += r;
    close(fd);
    if (!buf) return NULL;
    buf[n] = 0;
    *len = n;
    return buf;
}

int clip_del(int id)
{
    char p[440];
    path_of(p, sizeof p, id);
    return unlink(p);
}

int clip_use(int id)
{
    char a[440], b[440];
    int ids[CLIP_KEEP + 8], n = clip_list(ids, CLIP_KEEP + 8);
    if (n == 0 || ids[0] == id) return 0;
    path_of(a, sizeof a, id);
    path_of(b, sizeof b, ids[0] + 1);
    return rename(a, b);
}

int clip_add(const char *data, int len)
{
    char tmp[440], p[440];
    int ids[CLIP_KEEP + 8], n = clip_list(ids, CLIP_KEEP + 8);
    if (len <= 0) return -1;
    if (len > CLIP_MAX) len = CLIP_MAX;
    /* an entry identical to an older one just moves to the front */
    for (int i = 0; i < n; i++) {
        int l;
        char *old = clip_get(ids[i], &l);
        int same = old && l == len && !memcmp(old, data, len);
        free(old);
        if (same) return clip_use(ids[i]);
    }
    snprintf(tmp, sizeof tmp, "%s/.tmp%d", clipdir(), (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    int w = 0, r = 0;
    while (w < len && (r = write(fd, data + w, len - w)) > 0) w += r;
    close(fd);
    if (w < len) { unlink(tmp); return -1; }
    path_of(p, sizeof p, n ? ids[0] + 1 : 1);
    if (rename(tmp, p) < 0) { unlink(tmp); return -1; }
    for (int i = CLIP_KEEP - 1; i < n; i++) clip_del(ids[i]);
    return 0;
}

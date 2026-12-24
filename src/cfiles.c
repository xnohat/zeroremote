/* Files on the clipboard: an entry whose lines are all file:// addresses, as desktop file
 * managers write them. This turns such text into a list of files and back. */
#define _GNU_SOURCE
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "zr.h"

#define MAXFILES 5000

void cf_free(struct cfile *f, int n)
{
    for (int i = 0; i < n; i++) { free(f[i].path); free(f[i].rel); }
    free(f);
}

static int hex(int c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }

int cf_paths(const char *s, int len, int plain, char ***out)
{
    char **v = NULL;
    int n = 0;
    const char *end = s + len;
    while (s < end) {
        const char *e = memchr(s, '\n', end - s);
        if (!e) e = end;
        int l = e - s, uri = 0;
        const char *p = s;
        s = e + 1;
        while (l && (p[l - 1] == '\r' || p[l - 1] == 0)) l--;
        if (!l || *p == '#' || (!n && ((l == 4 && !memcmp(p, "copy", 4)) || (l == 3 && !memcmp(p, "cut", 3))))) continue;
        if (l > 7 && !memcmp(p, "file://", 7)) {
            const char *sl = memchr(p + 7, '/', l - 7);     /* file://host/path too */
            if (!sl) goto no;
            l -= sl - p; p = sl; uri = 1;
        } else if (!plain || *p != '/' || l < 2) goto no;
        char *o = malloc(l + 1), **nv = realloc(v, (n + 1) * sizeof *v);
        if (nv) v = nv;
        if (!o || !nv || n >= MAXFILES) { free(o); goto no; }
        int w = 0;
        for (int i = 0; i < l; i++) {
            if (uri && p[i] == '%' && i + 2 < l + 0 && hex(p[i + 1]) >= 0 && hex(p[i + 2]) >= 0) {
                o[w++] = hex(p[i + 1]) << 4 | hex(p[i + 2]);
                i += 2;
            } else o[w++] = p[i];
        }
        o[w] = 0;
        while (w > 1 && o[w - 1] == '/') o[--w] = 0;
        v[n++] = o;
        if ((int)strlen(o) != w || w < 2) goto no;
    }
    *out = v;
    return n;
no:
    for (int i = 0; i < n; i++) free(v[i]);
    free(v);
    return 0;
}

struct list { struct cfile *f; int n, cap, full; };

static void add(struct list *l, const char *path, const char *rel, int depth)
{
    struct stat st;
    if (l->full || stat(path, &st) < 0 || !(S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) return;
    if (l->n >= MAXFILES || depth > 24) { l->full = 1; return; }
    if (l->n == l->cap) {
        struct cfile *nf = realloc(l->f, (l->cap = l->cap ? l->cap * 2 : 16) * sizeof *nf);
        if (!nf) { l->full = 1; return; }
        l->f = nf;
    }
    struct cfile *f = &l->f[l->n];
    *f = (struct cfile){ strdup(path), strdup(rel), S_ISDIR(st.st_mode) ? 0 : st.st_size, st.st_mtime, S_ISDIR(st.st_mode) };
    l->n++;
    if (!f->path || !f->rel) { l->full = 1; return; }
    if (!f->dir) return;
    DIR *d = opendir(path);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        char *p, *r;
        struct stat ls;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (asprintf(&p, "%s/%s", path, e->d_name) < 0) break;
        if (asprintf(&r, "%s/%s", rel, e->d_name) < 0) { free(p); break; }
        /* a linked folder may lead back up */
        if (lstat(p, &ls) == 0 && !(S_ISLNK(ls.st_mode) && stat(p, &ls) == 0 && S_ISDIR(ls.st_mode))) add(l, p, r, depth + 1);
        free(p); free(r);
    }
    if (d) closedir(d);
}

int cf_expand(char **paths, int n, struct cfile **out)
{
    struct list l = {0};
    for (int i = 0; i < n; i++) add(&l, paths[i], strrchr(paths[i], '/') + 1, 0);
    if (l.full) { cf_free(l.f, l.n); return -1; }
    *out = l.f;
    return l.n;
}

int cf_to_clip(char *const *paths, int n)
{
    size_t cap = 1, w = 0;
    for (int i = 0; i < n; i++) cap += strlen(paths[i]) * 3 + 8;
    char *o = malloc(cap);
    if (!o) return -1;
    for (int i = 0; i < n; i++) {
        w += sprintf(o + w, "%sfile://", i ? "\n" : "");
        for (const unsigned char *p = (const unsigned char *)paths[i]; *p; p++) {
            if ((*p >= '0' && *p <= '9') || ((*p | 32) >= 'a' && (*p | 32) <= 'z') || strchr("/-_.~", *p)) o[w++] = *p;
            else w += sprintf(o + w, "%%%02X", *p);
        }
    }
    int rc = w && w <= CLIP_MAX ? clip_add(o, w) : -1;
    free(o);
    return rc;
}

/* Saved machines: ~/.config/zeroremote/hosts.conf, mode 0600. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "zr.h"

struct host hosts[MAXHOST];
int nhosts;
const char *const type_name[NTYPE] = { "RDP", "VNC", "SSH" };
const char *const type_port[NTYPE] = { "3389", "5900", "22" };
/* multiples of the 320x170 screen where possible, so that scaling stays sharp */
const int rdp_sizes[NSIZE][2] = { {640, 340}, {800, 424}, {960, 510}, {1280, 680}, {1600, 850} };

const char *cfg_file(const char *name)
{
    static char p[400];
    const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
    if (x && *x) snprintf(p, sizeof p, "%s", x);
    else snprintf(p, sizeof p, "%s/.config", h ? h : "/tmp");
    mkdir(p, 0700);
    size_t n = strlen(p);
    snprintf(p + n, sizeof p - n, "/zeroremote");
    mkdir(p, 0700);
    n = strlen(p);
    snprintf(p + n, sizeof p - n, "/%s", name);
    return p;
}

const char *share_dir(void)
{
    static char p[300];
    const char *h = getenv("HOME");
    snprintf(p, sizeof p, "%.280s/Downloads", h ? h : "/tmp");
    mkdir(p, 0755);
    return p;
}

int host_port(const struct host *h)
{
    int p = atoi(*h->port ? h->port : type_port[h->type]);
    return p > 0 && p < 65536 ? p : atoi(type_port[h->type]);
}

void hosts_load(void)
{
    char line[256];
    struct host *h = NULL;
    nhosts = 0;
    FILE *f = fopen(cfg_file("hosts.conf"), "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        if (!strcmp(line, "[host]")) {
            if (nhosts == MAXHOST) break;
            h = &hosts[nhosts++];
            memset(h, 0, sizeof *h);
            h->share = 1;
            continue;
        }
        char *v = strchr(line, '=');
        if (!h || !v) continue;
        *v++ = 0;
#define STR(k) else if (!strcmp(line, #k)) snprintf(h->k, sizeof h->k, "%s", v)
        if (!strcmp(line, "type")) {
            for (int i = 0; i < NTYPE; i++) if (!strcmp(v, type_name[i])) h->type = i;
        } else if (!strcmp(line, "size")) {
            h->size = atoi(v);
            if (h->size < 0 || h->size >= NSIZE) h->size = 0;
        }
        else if (!strcmp(line, "share")) h->share = atoi(v) != 0;
        else if (!strcmp(line, "sound")) {
            h->sound = atoi(v);
            if (h->sound < 0 || h->sound >= NSOUND) h->sound = S_HERE;
        }
        STR(name); STR(addr); STR(port); STR(user); STR(pass);
    }
    fclose(f);
}

int hosts_save(void)
{
    char tmp[420], dst[400];
    snprintf(dst, sizeof dst, "%s", cfg_file("hosts.conf"));
    snprintf(tmp, sizeof tmp, "%s.tmp", dst);
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "w");
    if (!f) return -1;
    for (int i = 0; i < nhosts; i++) {
        struct host *h = &hosts[i];
        fprintf(f, "[host]\ntype=%s\nname=%s\naddr=%s\nport=%s\nuser=%s\npass=%s\nsize=%d\nshare=%d\nsound=%d\n\n",
                type_name[h->type], h->name, h->addr, h->port, h->user, h->pass, h->size, h->share, h->sound);
    }
    int bad = fflush(f) || fsync(fd);
    if (fclose(f) || bad) { unlink(tmp); return -1; }
    return rename(tmp, dst);
}

/* evdev keyboard reader.
 *
 * The built-in tca8418c keyboard resolves its Fn and Sym layers in the driver:
 * Fn+F arrives as KEY_UP, Sym+N arrives as code 92 which means '/'. So for that
 * device the vendor symbol table is consulted before the US layout. Any other
 * keyboard (USB, Bluetooth) is decoded as plain US.
 *
 * Shift/Ctrl/Alt are tracked here. Tapping one of them alone latches it for the
 * next key; tapping again locks it; a third tap releases it.
 *
 * The driver also reports the Fn key itself (KEY_DVD): it comes out as K_FN. Other
 * keyboards have no Fn, there the Win/Command key held down gives the same layer.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "zr.h"
#include "vnkeys.h"

#define KEYMAP_FILE "/usr/share/keymaps/tca8418_keypad_m5stack_keymap.map"
#define REPEAT_DELAY 400
#define REPEAT_RATE 45
#define REPEAT_MAX 10000    /* safety stop if a release event is lost */

struct dev { int fd, fn, builtin, kernel_repeat, vnimed; unsigned held; char path[40]; struct vnk_dec vk; };
static struct dev devs[6];
static int ndev, ino = -1;
static uint8_t symmap[128];
static int sticky[3];           /* shift, ctrl, alt: 0 off, 1 next key, 2 locked */
static int tap = -1;            /* modifier pressed with nothing typed since */
static struct { int on, key, mods; long due, start; } rep;

static const struct { uint8_t code; char ch; const char *name; } symdef[] = {
    {26, '!', "exclam"}, {27, '@', "at"}, {39, '#', "numbersign"}, {40, '$', "dollar"},
    {41, '%', "percent"}, {43, '^', "asciicircum"}, {51, '&', "ampersand"}, {52, '*', "asterisk"},
    {53, '(', "parenleft"}, {94, ')', "parenright"}, {55, '~', "asciitilde"}, {69, '`', "grave"},
    {70, '_', "underscore"}, {71, '-', "minus"}, {72, '+', "plus"}, {73, '=', "equal"},
    {74, '[', "bracketleft"}, {75, ']', "bracketright"}, {76, '{', "braceleft"}, {77, '}', "braceright"},
    {79, ';', "semicolon"}, {80, ':', "colon"}, {81, '\'', "apostrophe"}, {82, '"', "quotedbl"},
    {83, '<', "less"}, {85, '>', "greater"}, {86, '\\', "backslash"}, {89, '|', "bar"},
    {90, ',', "comma"}, {91, '.', "period"}, {92, '/', "slash"}, {93, '?', "question"},
};
#define NSYM (int)(sizeof symdef / sizeof symdef[0])

/* US layout, indexed by event code 0..57 */
static const char us_lo[58] = "\0\0" "1234567890-=" "\0\0" "qwertyuiop[]" "\0\0"
                              "asdfghjkl;'`" "\0" "\\" "zxcvbnm,./" "\0" "*" "\0" " ";
static const char us_hi[58] = "\0\0" "!@#$%^&*()_+" "\0\0" "QWERTYUIOP{}" "\0\0"
                              "ASDFGHJKL:\"~" "\0" "|" "ZXCVBNM<>?" "\0" "*" "\0" " ";

static void load_symmap(void)
{
    char line[160], name[32];
    int code;
    for (int i = 0; i < NSYM; i++) symmap[symdef[i].code] = symdef[i].ch;
    FILE *f = fopen(KEYMAP_FILE, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, " keycode %d = %31s", &code, name) == 2 && code > 0 && code < 128)
            for (int i = 0; i < NSYM; i++)
                if (!strcmp(name, symdef[i].name)) symmap[code] = symdef[i].ch;
    fclose(f);
}

static void add_dev(const char *path, int force_builtin)
{
    unsigned long bits[(KEY_MAX + 1) / (8 * sizeof(long)) + 1] = {0};
    char name[64] = "";
    if (ndev >= (int)(sizeof devs / sizeof devs[0])) return;
    for (int i = 0; i < ndev; i++) if (!strcmp(devs[i].path, path)) return;
    int fd = open(path, (force_builtin ? O_RDWR : O_RDONLY) | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;
    if (!force_builtin) {
#define HAS(k) (bits[(k) / (8 * sizeof(long))] >> ((k) % (8 * sizeof(long))) & 1)
        if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof bits), bits) < 0 || !HAS(KEY_Q) || !HAS(KEY_ENTER)) {
            close(fd);
            return;
        }
        ioctl(fd, EVIOCGNAME(sizeof name - 1), name);
    }
    struct dev *d = &devs[ndev++];
    memset(d, 0, sizeof *d);
    d->fd = fd;
    d->builtin = force_builtin || strstr(name, "tca8418") != NULL;
    d->vnimed = strstr(name, VNK_DEV_NAME) != NULL;
    snprintf(d->path, sizeof d->path, "%s", path);
}

void input_rescan(void)
{
    char p[40];
    for (int i = 0; i < 32; i++) {
        snprintf(p, sizeof p, "/dev/input/event%d", i);
        add_dev(p, 0);
    }
}

void input_init(const char *extra)
{
    load_symmap();
    if (extra) add_dev(extra, 1);       /* test hook: raw input_event stream */
    else {
        input_rescan();
        ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (ino >= 0) inotify_add_watch(ino, "/dev/input", IN_CREATE | IN_ATTRIB);
    }
}

int input_fds(int *fds, int max)
{
    int n = 0;
    for (int i = 0; i < ndev && n < max; i++) fds[n++] = devs[i].fd;
    if (ino >= 0 && n < max) fds[n++] = ino;
    return n;
}

int input_vnimed(void)
{
    for (int i = 0; i < ndev; i++) if (devs[i].vnimed) return 1;
    return 0;
}

int input_sticky(void)
{
    int r = 0;
    for (int i = 0; i < 3; i++) if (sticky[i]) r |= (1 << i) << (sticky[i] == 2 ? 4 : 0);
    return r;
}

static int modbit(int code)   /* index into held bits, -1 if not a modifier */
{
    switch (code) {
    case KEY_LEFTSHIFT: return 0; case KEY_RIGHTSHIFT: return 1;
    case KEY_LEFTCTRL: return 2;  case KEY_RIGHTCTRL: return 3;
    case KEY_LEFTALT: return 4;   case KEY_RIGHTALT: return 5;
    }
    return -1;
}

static int fn_layer(int code)   /* what is printed on the Fn layer, for keyboards without one */
{
    switch (code) {
    case KEY_F: return KEY_UP; case KEY_X: return KEY_DOWN;
    case KEY_Z: return KEY_LEFT; case KEY_C: return KEY_RIGHT;
    case KEY_K: return KEY_HOME; case KEY_N: return KEY_END;
    case KEY_L: return KEY_PAGEUP; case KEY_M: return KEY_PAGEDOWN;
    case KEY_H: return KEY_HELP; case KEY_B: return KEY_INSERT;
    case KEY_BACKSPACE: return KEY_DELETE;
    }
    return code;
}

static int decode(struct dev *d, int code, int shift)
{
    if (d->builtin && code < 128 && symmap[code]) return symmap[code];
    switch (code) {
    case KEY_ESC: return 27;
    case KEY_ENTER: case KEY_KPENTER: return '\r';
    case KEY_BACKSPACE: return 127;
    case KEY_TAB: return '\t';
    case KEY_UP: return K_UP; case KEY_DOWN: return K_DOWN;
    case KEY_LEFT: return K_LEFT; case KEY_RIGHT: return K_RIGHT;
    case KEY_HOME: return K_HOME; case KEY_END: return K_END;
    case KEY_PAGEUP: return K_PGUP; case KEY_PAGEDOWN: return K_PGDN;
    case KEY_INSERT: return K_INS; case KEY_DELETE: return K_DEL;
    case KEY_F11: return K_F1 + 10; case KEY_F12: return K_F1 + 11;
    case KEY_HELP: return K_HELP; case KEY_SYSRQ: return K_SHOT;
    case KEY_BRIGHTNESSUP: return K_BRUP; case KEY_BRIGHTNESSDOWN: return K_BRDN;
    case KEY_VOLUMEUP: return K_VOLUP; case KEY_VOLUMEDOWN: return K_VOLDN;
    case KEY_MUTE: return K_MUTE;
    }
    if (code >= KEY_F1 && code <= KEY_F10) return K_F1 + (code - KEY_F1);
    if (code < 58) return shift ? us_hi[code] : us_lo[code];
    return K_NONE;
}

static void drop_dev(struct dev *d)
{
    close(d->fd);
    *d = devs[--ndev];
    rep.on = 0;
    tap = -1;
}

int input_read(int fd, struct keyev *out, int max)
{
    struct input_event ev[16];
    int n = 0;
    if (fd == ino) {
        char junk[512];
        while (read(ino, junk, sizeof junk) > 0) {}
        input_rescan();
        return 0;
    }
    struct dev *d = NULL;
    for (int i = 0; i < ndev; i++) if (devs[i].fd == fd) d = &devs[i];
    if (!d) return 0;
    for (;;) {
        /* each event gives at most one key: never read more than fits, the rest waits for the next poll */
        int room = max - n < 16 ? max - n : 16;
        if (room <= 0) break;
        ssize_t r = read(fd, ev, room * sizeof ev[0]);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == EAGAIN) break;
        if (r <= 0) { drop_dev(d); break; }
        for (unsigned i = 0; i < r / sizeof ev[0]; i++) {
            if (ev[i].type == EV_SYN && ev[i].code == SYN_DROPPED) {
                d->held = 0; rep.on = 0; tap = -1;   /* state unknown: start clean */
                continue;
            }
            if (ev[i].type != EV_KEY) continue;
            int code = ev[i].code, val = ev[i].value, mb = modbit(code);
            if (vnk_code(code)) {       /* text or state from vnimed */
                unsigned cp;
                int r = val == 1 ? vnk_feed(&d->vk, code, &cp) : 0;
                if (!r) continue;
                tap = -1;
                rep.on = 0;
                for (int m = 0; m < 3; m++) if (sticky[m] == 1) sticky[m] = 0;
                if (n < max) {
                    out[n].key = r == 2 ? (int)(K_VNOFF + (cp - VNK_OFF)) : (int)cp;
                    out[n].mods = 0;
                    out[n].val = 1; out[n].fn = 0;
                    n++;
                }
                continue;
            }
            if (code == KEY_DVD || (!d->builtin && (code == KEY_LEFTMETA || code == KEY_RIGHTMETA))) {
                if (val == 2) continue;
                d->fn = val;
                tap = -1;
                out[n].key = K_FN; out[n].mods = 0; out[n].val = val; out[n].fn = val; n++;
                continue;
            }
            if (d->fn && !d->builtin) code = fn_layer(code);
            if (mb >= 0) {
                if (val == 1) { d->held |= 1u << mb; tap = mb / 2; }
                else if (val == 0) {
                    d->held &= ~(1u << mb);
                    if (tap == mb / 2) sticky[tap] = (sticky[tap] + 1) % 3;
                    tap = -1;
                }
                continue;
            }
            if (val == 0) {
                rep.on = 0;
                int rk = decode(d, code, 0);
                if (rk != K_NONE) { out[n].key = rk; out[n].mods = 0; out[n].val = 0; out[n].fn = d->fn; n++; }
                continue;
            }
            if (val == 2) { d->kernel_repeat = 1; rep.on = 0; }
            tap = -1;
            int mods = 0;
            for (int m = 0; m < 3; m++)
                if ((d->held >> (m * 2) & 3) || sticky[m]) mods |= 1 << m;
            int key = decode(d, code, mods & M_SHIFT);
            if (key == K_NONE) continue;
            for (int m = 0; m < 3; m++) if (sticky[m] == 1) sticky[m] = 0;
            if (n < max) { out[n].key = key; out[n].mods = mods; out[n].val = 1; out[n].fn = d->fn; n++; }
            if (val == 1 && !d->kernel_repeat && key != K_HELP && key != K_MUTE && key != K_SHOT) {
                rep.on = 1; rep.key = key; rep.mods = mods;
                rep.start = now_ms(); rep.due = rep.start + REPEAT_DELAY;
            }
        }
    }
    return n;
}

void input_reset(void)
{
    struct input_event ev[16];
    for (int i = 0; i < ndev; i++) {
        while (read(devs[i].fd, ev, sizeof ev) > 0) {}
        devs[i].held = 0;
        devs[i].fn = 0;
    }
    memset(sticky, 0, sizeof sticky);
    tap = -1;
    rep.on = 0;
}

int input_repeat_due(void)
{
    if (!rep.on) return -1;
    long d = rep.due - now_ms();
    return d < 0 ? 0 : (int)d;
}

int input_repeat(struct keyev *out)
{
    long now = now_ms();
    if (!rep.on || now < rep.due) return 0;
    if (now - rep.start > REPEAT_MAX) { rep.on = 0; return 0; }
    rep.due = now + REPEAT_RATE;
    out->key = rep.key; out->mods = rep.mods; out->val = 2; out->fn = 0;
    return 1;
}

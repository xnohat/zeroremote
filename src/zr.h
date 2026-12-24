/* zeroremote - RDP / VNC / SSH / SCP client for the M5 CardputerZero (320x170, keyboard only). */
#ifndef ZR_H
#define ZR_H
#include <stddef.h>
#include <stdint.h>

#define ZR_VERSION "0.3.0"

/* ---- fonts (fonts.c, from zeroterm) ---- */
struct font {
    const char *name;
    uint8_t w, h;
    uint16_t n;
    const uint16_t *cp;
    const uint8_t *bm;
};
extern const struct font zt_fonts[];
extern const int zt_nfonts;
#define F_TINY (&zt_fonts[0])       /* 5x9 */
#define F_SM   (&zt_fonts[1])       /* 6x12 */
#define F_MD   (&zt_fonts[2])       /* 8x16 */

/* ---- framebuffer (fb.c) ---- */
extern int fb_w, fb_h;
#define TRANSPARENT 0x0001
int fb_open(const char *path);
void fb_fill(int x, int y, int w, int h, uint16_t c);
int fb_glyph(const struct font *f, int x, int y, uint32_t ch, uint16_t fg, uint16_t bg);
int fb_text(const struct font *f, int x, int y, const char *utf8, uint16_t fg, uint16_t bg);
int fb_textn(const struct font *f, int x, int y, int xmax, const char *utf8, uint16_t fg, uint16_t bg);
void fb_blit(int x, int y, int w, int h, const uint16_t *src, int sstride);
void fb_blend(int x, int y, int w, int h, uint16_t c);
uint16_t rgb565(int r, int g, int b);
void fb_flush(int y0, int y1);
void fb_pixel(int x, int y, uint16_t c);
int fb_icon(int x, int y, char id, uint16_t c, int scale);
int fb_keybar(int x, int y, int xmax, const char *spec, uint16_t bg);
uint16_t *fb_back(void);
int text_width(const struct font *f, const char *s);
int utf8_len(const char *s);
const char *utf8_next(const char *s, uint32_t *cp);

/* ---- keyboard (input.c, from zeroterm) ---- */
enum {
    K_NONE = 0, K_UP = 0x10000, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_PGUP, K_PGDN,
    K_INS, K_DEL, K_F1, K_F12 = K_F1 + 11, K_HELP, K_SHOT, K_BRUP, K_BRDN, K_VOLUP, K_VOLDN, K_MUTE,
    K_VNOFF, K_VNTELEX, K_VNVNI,    /* vnimed state changes */
    K_FN,                           /* the Fn key itself, val says down or up */
    K_META                          /* only sent to the remote side */
};
enum { M_SHIFT = 1, M_CTRL = 2, M_ALT = 4, M_META = 8 };
struct keyev { int key, mods, val, fn; };   /* val: 1 press, 2 repeat, 0 release */
void input_init(const char *extra);
int input_fds(int *fds, int max);
int input_read(int fd, struct keyev *out, int max);
int input_repeat_due(void);
int input_repeat(struct keyev *out);
void input_rescan(void);
int input_sticky(void);
void input_reset(void);
int input_vnimed(void);

/* ---- clipboard (clip.c, shared with zeroterm and zerobrowser) ---- */
#define CLIP_MAX (256 * 1024)
#define CLIP_KEEP 30
int clip_add(const char *data, int len);
char *clip_get(int id, int *len);
int clip_list(int *ids, int max);
int clip_del(int id);
int clip_use(int id);

/* ---- widgets (ui.c) ---- */
long now_ms(void);
int ui_init(void);                      /* screen + keyboard; -1 on failure */
/* Waits for keys and for xfds; returns the number of keys. *ready gets a bit per ready xfd. */
int ui_wait(struct keyev *q, int max, const int *xfds, const short *xev, int nx, int timeout, unsigned *ready);
extern volatile int ui_resumed;         /* set after SIGCONT: the launcher drew over us */
int ui_key(struct keyev *k);            /* next key press; 0 = repaint everything first */
void ui_bar(const char *title, const char *right);
void ui_foot(const char *spec);
int ui_para(const struct font *f, int x, int y, int xmax, const char *s, uint16_t fg);  /* returns next y */
int ui_edit(char *buf, int cap, struct keyev k);    /* 1 when the key changed the text */
void ui_field(const struct font *f, int x, int y, int xmax, const char *s, int secret, int focus);
int ui_prompt(const char *title, const char *label, char *buf, int cap, int secret);    /* 1 = Enter */
int ui_confirm(const char *title, const char *msg, const char *yes);                    /* 1 = Enter */
void ui_msg(const char *title, const char *msg);
void ui_busy(const char *title, const char *msg);
void ui_help(const char *const *lines, int n);
extern const char *const help_session[], *const help_main[], *const help_files[];
extern const int nhelp_session, nhelp_main, nhelp_files;

#define C_BG      0x0000
#define C_BAR     0x18E3
#define C_FG      0xFFFF
#define C_DIM     0x8410
#define C_ACC     0x05FF
#define C_YEL     0xFFE0
#define C_RED     0xF9C7
#define C_GRN     0x07E0
#define C_SEL     0x2A7F

/* ---- saved machines (hosts.c) ---- */
enum { S_HERE, S_THERE, S_OFF, NSOUND };
enum { T_RDP, T_VNC, T_SSH, NTYPE };
struct host {
    int type, size;                     /* size: index into rdp_sizes */
    int share;                          /* RDP: the remote side sees share_dir() as a drive */
    int sound;                          /* RDP: S_HERE, S_THERE, S_OFF */
    char name[48], addr[128], port[8], user[64], pass[96];
};
#define MAXHOST 64
extern struct host hosts[MAXHOST];
extern int nhosts;
extern const char *const type_name[NTYPE];
extern const char *const type_port[NTYPE];
#define NSIZE 5
extern const int rdp_sizes[NSIZE][2];
void hosts_load(void);
int hosts_save(void);
const char *cfg_file(const char *name);     /* static buffer */
const char *share_dir(void);                /* ~/Downloads, static buffer */
int host_port(const struct host *h);

/* ---- remote screens (session.c + zr-rdp.so / zr-vnc.so) ---- */
struct backend {
    /* runs in its own thread; 0 ok, -1 failed (err filled in), -2 wrong user or password */
    int (*connect)(struct host *h, char *err, int n);
    int (*fds)(int *fds, int max);
    int (*pending)(void);               /* data already buffered: do not wait */
    int (*pump)(char *err, int n);      /* -1 when the connection is gone */
    void (*key)(int key, int mods);     /* a whole key stroke */
    void (*mouse)(int x, int y, int buttons, int changed);  /* bit 0 left, 1 middle, 2 right */
    void (*wheel)(int x, int y, int up);
    void (*clip)(const char *utf8, int len);    /* the clipboard here has new text; may be called early */
    void (*refresh)(void);
    void (*close)(void);
};
int session_run(struct host *h);
/* called by the backends */
void sess_screen(uint16_t *px, int w, int h, int stride);   /* new or resized RGB565 desktop */
void sess_dirty(int x, int y, int w, int h);
void sess_pointer(int x, int y);                            /* the server moved the pointer */
void sess_clip(const char *utf8, int len);                  /* text copied on the remote side */
void sess_toast(const char *s);
char *sess_ask(const char *label, int secret);              /* connect thread only; malloc'd or NULL */
int sess_confirm(const char *msg);                          /* connect thread only */
int us_key(int ch, int *shift);     /* evdev code (= PC scancode) of a character on a US keyboard, 0 = none */

/* ---- ssh helpers and SFTP (sftp.c) ---- */
char *askfile_make(const char *pass);       /* one-shot password file for ssh; malloc'd path */
void askfile_env(const char *path);
int ssh_args(const struct host *h, const char **av, int max);   /* options up to, not including, the host */
struct ent { char *name; long long size; int dir, link, mark; unsigned mode; };
extern char sf_err[320];
extern int sf_cancel;                       /* set by Esc, cleared by the caller */
extern int (*sf_progress)(long long done);
int sf_connect(const struct host *h, const char *pass);     /* 0 ok, -1 failed, -2 needs a password */
void sf_close(void);
int sf_alive(void);
int sf_realpath(const char *p, char *out, int n);
int sf_list(const char *path, struct ent **e);              /* count or -1 */
int sf_stat(const char *path, struct ent *e);               /* name is not filled in */
int sf_mkdir(const char *path);
int sf_unlink(const char *path);
int sf_rmdir(const char *path);
int sf_rename(const char *from, const char *to, int replace);
int sf_get(const char *remote, int fd);
int sf_put(int fd, const char *remote, unsigned mode);

/* ---- two-pane file copy (files.c) ---- */
int files_run(struct host *h);
#endif

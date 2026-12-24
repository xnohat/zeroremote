/* Sound and microphone for VNC, which has neither: one ssh to the same machine carries both.
 * There (Linux with PulseAudio or PipeWire) our microphone shows up as a source of its own. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "zr.h"

static pid_t pid;
static char *ask, errfile[200];

static const char there[] =
    "export LC_ALL=C XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}\n"
    "command -v parec >/dev/null && command -v pactl >/dev/null || { echo 'ZR:may kia thieu parec, pactl (goi pulseaudio-utils)' >&2; exit 3; }\n"
    "o=$(pactl get-default-source 2>/dev/null)\n"
    "p=$XDG_RUNTIME_DIR/zr-mic-$$\n"
    "m=$(pactl load-module module-pipe-source source_name=zeroremote_mic file=$p format=s16le rate=44100 channels=1) || "
    "{ echo 'ZR:may kia khong tao duoc micro ao' >&2; exit 4; }\n"
    "end() { trap - EXIT HUP INT TERM PIPE; kill $a $b 2>/dev/null; [ -n \"$o\" ] && pactl set-default-source \"$o\"; "
    "pactl unload-module $m; rm -f $p; exit 0; }\n"
    "trap end EXIT HUP INT TERM PIPE\n"
    "pactl set-default-source zeroremote_mic\n"
    /* somebody always listens, or old speech would pile up in the pipe */
    "parec -d zeroremote_mic --raw </dev/null >/dev/null 2>&1 & b=$!\n"
    "parec -d @DEFAULT_MONITOR@ --raw --format=s16le --rate=44100 --channels=2 --latency-msec=60 </dev/null & a=$!\n"
    "cat > $p\n";

int voice_on(void) { return pid > 0; }

int voice_start(const struct host *h)
{
    const char *av[48];
    int n = 0;
    if (pid) return 0;
    if (access("/usr/bin/parec", X_OK) || access("/usr/bin/pacat", X_OK)) { snprintf(sf_err, sizeof sf_err, "Máy này thiếu gói pulseaudio-utils"); return -1; }
    if (!(ask = askfile_make(h->pass))) return -1;
    if (!*h->pass) unlink(ask);
    const char *r = getenv("XDG_RUNTIME_DIR");
    snprintf(errfile, sizeof errfile, "%.150s/zr-voice-%d", r && *r && !access(r, W_OK) ? r : "/tmp", (int)getpid());
    unlink(errfile);
    av[n++] = "sh"; av[n++] = "-c";
    av[n++] = "parec --raw --format=s16le --rate=44100 --channels=1 --latency-msec=60 | \"$@\" | "
              "pacat --raw --format=s16le --rate=44100 --channels=2 --latency-msec=150";
    av[n++] = "zeroremote";
    n += ssh_args(h, av + n, 32);
    av[n++] = "-o"; av[n++] = "NumberOfPasswordPrompts=1";
    av[n++] = "-T"; av[n++] = "--"; av[n++] = h->addr; av[n++] = there; av[n] = NULL;
    pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        int nul = open("/dev/null", O_RDWR), ef = open(errfile, O_WRONLY | O_CREAT | O_EXCL, 0600);
        dup2(nul, 0); dup2(nul, 1);
        if (ef >= 0) dup2(ef, 2);
        for (int i = 3; i < 256; i++) close(i);
        askfile_env(ask);
        signal(SIGPIPE, SIG_DFL);
        execv("/bin/sh", (char **)av);
        _exit(127);
    }
    if (pid < 0) { pid = 0; unlink(ask); return -1; }
    setpgid(pid, pid);
    return 0;
}

static void clean(void)
{
    pid = 0;
    unlink(ask);
    free(ask);
    ask = NULL;
    unlink(errfile);
}

void voice_stop(void)
{
    if (!pid) return;
    kill(-pid, SIGTERM);
    waitpid(pid, NULL, 0);
    clean();
}

int voice_check(char *why, int n)
{
    char b[600] = "";
    if (!pid || waitpid(pid, NULL, WNOHANG) != pid) return 0;
    kill(-pid, SIGTERM);
    int fd = open(errfile, O_RDONLY | O_CLOEXEC);
    ssize_t k = fd < 0 ? 0 : read(fd, b, sizeof b - 1);
    if (fd >= 0) close(fd);
    b[k > 0 ? k : 0] = 0;
    char *z = strstr(b, "ZR:");
    if (z) z[strcspn(z, "\r\n")] = 0;
    snprintf(why, n, "%s", z ? z + 3 : "Tiếng và micro đã ngắt");
    clean();
    return 1;
}

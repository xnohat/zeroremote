#!/usr/bin/env python3
"""Off-screen driver: zeroremote against a file "framebuffer" and a FIFO keyboard.
    from zr_test import ZR   (or: python3 -i tools/zr-test.py)
    t = ZR(hosts="..."); t.key("ENTER"); t.shot("/tmp/a.png"); t.close()"""
import os, struct, subprocess, tempfile, time

K = dict(ESC=1, BS=14, TAB=15, ENTER=28, CTRL=29, SHIFT=42, ALT=56, SPACE=57, UP=103, DOWN=108,
         LEFT=105, RIGHT=106, PGUP=104, PGDN=109, HOME=102, END=107, HELP=138, FN=389, DEL=111)
ROWS = {2: "1234567890", 16: "qwertyuiop", 30: "asdfghjkl", 44: "zxcvbnm"}
CODE = {c: b + i for b, s in ROWS.items() for i, c in enumerate(s)}
SYM = {'!': 26, '@': 27, '#': 39, '$': 40, '%': 41, '^': 43, '&': 51, '*': 52, '(': 53, ')': 94, '~': 55, '`': 69,
       '_': 70, '-': 71, '+': 72, '=': 73, '[': 74, ']': 75, '{': 76, '}': 77, ';': 79, ':': 80, "'": 81, '"': 82,
       '<': 83, '>': 85, '\\': 86, '|': 89, ',': 90, '.': 91, '/': 92, '?': 93}


class ZR:
    def __init__(self, hosts="", args=(), env=None, seen=True):
        self.dir = tempfile.mkdtemp(prefix="zr-")
        self.fb, self.fifo = self.dir + "/fb", self.dir + "/kbd"
        os.mkfifo(self.fifo)
        os.makedirs(self.dir + "/cfg/zeroremote")
        open(self.dir + "/cfg/zeroremote/hosts.conf", "w").write(hosts)
        if seen: open(self.dir + "/cfg/zeroremote/guide-seen", "w")
        e = dict(os.environ, ZR_FB=self.fb, ZR_INPUT=self.fifo, ZEROTERM_FB=self.fb, ZEROTERM_INPUT=self.fifo,
                 HOME=self.dir, XDG_CONFIG_HOME=self.dir + "/cfg", XDG_DATA_HOME=self.dir + "/data")
        e.update(env or {})
        exe = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "zeroremote")
        self.p = subprocess.Popen([exe, *args], env=e, cwd=self.dir)
        self.k = os.open(self.fifo, os.O_RDWR)
        time.sleep(0.6)

    def ev(self, code, val):
        os.write(self.k, struct.pack("<qqHHi", 0, 0, 1, K.get(code, code), val) + struct.pack("<qqHHi", 0, 0, 0, 0, 0))

    def key(self, code, *mods, wait=0.15, hold=0):
        code = CODE.get(code, code)
        for m in mods: self.ev(m, 1)
        self.ev(code, 1)
        time.sleep(hold)
        self.ev(code, 0)
        for m in mods: self.ev(m, 0)
        time.sleep(wait)

    def type(self, s, wait=0.2):
        for c in s:
            if c == "\n": self.key("ENTER", wait=.01)
            elif c == " ": self.key("SPACE", wait=.01)
            elif c in SYM: self.key(SYM[c], wait=.01)
            else: self.key(CODE[c.lower()], *(("SHIFT",) if c.isupper() else ()), wait=.01)
        time.sleep(wait)

    def shot(self, path, scale=2):
        from PIL import Image
        Image.frombytes("RGB", (320, 170), open(self.fb, "rb").read(108800), "raw", "BGR;16").resize(
            (320 * scale, 170 * scale), 0).save(path)

    def rss(self):
        out = subprocess.run(["ps", "-eo", "pid,ppid,rss,args"], capture_output=True, text=True).stdout
        return [l for l in out.splitlines() if "zeroremote" in l and "python" not in l]

    def close(self):
        os.close(self.k)
        subprocess.run(["pkill", "-P", str(self.p.pid)])
        self.p.terminate()
        try: self.p.wait(3)
        except Exception: self.p.kill()


def sheet(paths, out):
    """several screenshots on one page"""
    from PIL import Image
    ims = [Image.open(p) for p in paths]
    w, h = ims[0].size
    s = Image.new("RGB", (w * 2 + 6, (h + 6) * ((len(ims) + 1) // 2)), (90, 0, 90))
    for i, im in enumerate(ims): s.paste(im, (i % 2 * (w + 6), i // 2 * (h + 6)))
    s.save(out)

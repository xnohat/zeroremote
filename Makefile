CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -Wno-unused-parameter -ffunction-sections -fdata-sections
VERSION  = 0.6.1
APPDIR   = /usr/share/APPLaunch
LIBDIR   = /usr/lib/zeroremote
OBJ      = src/main.o src/ui.o src/hosts.o src/session.o src/sftp.o src/files.o src/fb.o src/input.o src/clip.o src/cfiles.o src/voice.o src/fonts.o
RDP_CF  := $(shell pkg-config --cflags freerdp-client3 freerdp3 winpr3)
RDP_LD  := $(shell pkg-config --libs freerdp-client3 freerdp3 winpr3)
VNC_CF  := $(shell pkg-config --cflags libvncclient zlib)
VNC_LD  := $(shell pkg-config --libs libvncclient zlib)

X11_LD  := $(shell pkg-config --libs x11 xext xrender)

all: zeroremote zr-rdp.so zr-vnc.so zr-x11.so

# -rdynamic: the two plugins call back into the program
zeroremote: $(OBJ)
	$(CC) -rdynamic -Wl,--gc-sections -o $@ $(OBJ) -ldl -lm -lpthread
	strip $@

src/%.o: src/%.c src/zr.h src/vnkeys.h
	$(CC) $(CFLAGS) -c -o $@ $<

zr-rdp.so: src/rdp.c src/zr.h
	$(CC) $(CFLAGS) -fPIC -shared $(RDP_CF) -o $@ $< $(RDP_LD)
	strip $@

zr-vnc.so: src/vnc.c src/zr.h
	$(CC) $(CFLAGS) -fPIC -shared $(VNC_CF) -o $@ $< $(VNC_LD)
	strip $@

zr-x11.so: src/x11.c src/zr.h
	$(CC) $(CFLAGS) -fPIC -shared -o $@ $< $(X11_LD)
	strip $@

install: all
	install -D -m 755 zeroremote $(DESTDIR)$(APPDIR)/bin/zeroremote
	install -D -m 644 assets/zeroremote.desktop $(DESTDIR)$(APPDIR)/applications/zeroremote.desktop
	install -D -m 644 assets/zeroremote.png $(DESTDIR)$(APPDIR)/share/images/zeroremote.png
	install -D -m 644 zr-rdp.so $(DESTDIR)$(LIBDIR)/zr-rdp.so
	install -D -m 644 zr-vnc.so $(DESTDIR)$(LIBDIR)/zr-vnc.so
	install -D -m 644 zr-x11.so $(DESTDIR)$(LIBDIR)/zr-x11.so
	install -d $(DESTDIR)/usr/bin
	ln -sf $(APPDIR)/bin/zeroremote $(DESTDIR)/usr/bin/zeroremote

deb: all
	rm -rf build/deb
	$(MAKE) install DESTDIR=build/deb
	install -d build/deb/DEBIAN
	printf 'Package: zeroremote\nVersion: $(VERSION)\nArchitecture: arm64\nMaintainer: zeroremote\nDepends: libc6, libfreerdp3-3, libfreerdp-client3-3, libwinpr3-3, libvncclient1, zlib1g, openssh-client\nRecommends: zeroterm, pulseaudio-utils, libspa-0.2-modules, libx11-6, libxext6, libxrender1\nSection: net\nPriority: optional\nDescription: RDP, VNC, SSH and SCP client for the M5 CardputerZero\n Remote desktops scaled for the 320x170 screen, with the pointer on the\n Fn keys, and a two-pane file copy over SSH.\n' > build/deb/DEBIAN/control
	dpkg-deb -Zgzip --build --root-owner-group build/deb zeroremote_$(VERSION)_arm64.deb

clean:
	rm -f zeroremote zr-rdp.so zr-vnc.so zr-x11.so src/*.o
	rm -rf build

.PHONY: all install deb clean

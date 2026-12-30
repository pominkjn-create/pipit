PKGS   = gtk+-3.0 json-glib-1.0 libcurl sdl3 opus libturbojpeg gtk+-wayland-3.0 wayland-client
VERSION ?= dev
DIST    = pipit-$(VERSION)-linux-x86_64
PREFIX ?= $(HOME)/.local
CFLAGS ?= -O2 -g0
PROTO  = $(shell pkg-config --variable=pkgdatadir wayland-protocols)/staging/ext-background-effect/ext-background-effect-v1.xml
SRC    = $(wildcard src/*.c)
pipit: $(SRC) src/pipit.h src/blur.h Makefile
	mkdir -p build
	wayland-scanner client-header $(PROTO) build/background-effect.h
	wayland-scanner private-code $(PROTO) build/background-effect.c
	$(CC) $(CFLAGS) -Wall -Wextra -Wno-deprecated-declarations -Ibuild $(SRC) build/background-effect.c -o $@ $$(pkg-config --cflags --libs $(PKGS)) -lm -Wl,--as-needed -s
install: pipit
	install -Dm755 pipit $(DESTDIR)$(PREFIX)/bin/pipit
	install -Dm644 data/org.pipit.Player.svg $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/org.pipit.Player.svg
	mkdir -p $(DESTDIR)$(PREFIX)/share/applications
	sed 's|@BIN@|$(PREFIX)/bin/pipit|' data/org.pipit.Player.desktop > $(DESTDIR)$(PREFIX)/share/applications/org.pipit.Player.desktop
uninstall:
	rm -f $(PREFIX)/bin/pipit $(PREFIX)/share/applications/org.pipit.Player.desktop $(PREFIX)/share/icons/hicolor/scalable/apps/org.pipit.Player.svg
# Ready-built download for a release: make dist VERSION=1.0
dist:
	$(MAKE) -B pipit CFLAGS="-O2 -g0 -march=x86-64 -mtune=generic"
	# Some distributions' startup files mark every program as needing a newer CPU. Drop that mark.
	objcopy --remove-section .note.gnu.property pipit
	rm -rf build/$(DIST) && mkdir -p build/$(DIST)/data
	cp pipit install.sh README.md LICENSE build/$(DIST)/ && cp data/* build/$(DIST)/data/
	tar -C build --owner=0 --group=0 --numeric-owner -czf build/$(DIST).tar.gz $(DIST)
	cd build && sha256sum $(DIST).tar.gz > SHA256SUMS
clean:
	rm -rf pipit build
.PHONY: dist install uninstall clean

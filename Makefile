PKGS   = gtk+-3.0 json-glib-1.0 libcurl sdl3 opus libturbojpeg gtk+-wayland-3.0 wayland-client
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
clean:
	rm -rf pipit build
.PHONY: install uninstall clean

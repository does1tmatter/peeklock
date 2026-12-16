CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra
PREFIX  ?= /usr/local
VERSION ?= $(shell git describe --tags 2>/dev/null || echo dev)
PKGS     = gtk+-3.0 gtk-layer-shell-0 xkbcommon wayland-client
SCANNER ?= wayland-scanner

PROTOS  = blur ext-background-effect-v1
HEADERS = $(PROTOS:%=%-client-protocol.h)
CODE    = $(PROTOS:%=%-protocol.c)

peeklock: peeklock.c $(HEADERS) $(CODE)
	$(CC) $(CFLAGS) -DSETUP='"$(PREFIX)/lib/peeklock/peeklock-setup"' -DVERSION='"$(VERSION)"' -I. peeklock.c $(CODE) -o $@ $(LDFLAGS) \
		$$(pkg-config --cflags --libs $(PKGS)) -lpam -lm

%-client-protocol.h: protocol/%.xml
	$(SCANNER) client-header $< $@

%-protocol.c: protocol/%.xml
	$(SCANNER) private-code $< $@

install: peeklock
	install -Dm755 peeklock $(DESTDIR)$(PREFIX)/bin/peeklock
	install -Dm755 peeklock-setup $(DESTDIR)$(PREFIX)/lib/peeklock/peeklock-setup

clean:
	rm -f peeklock $(HEADERS) $(CODE)

.PHONY: install clean

PREFIX ?= /usr
CFLAGS ?= -O2
PKG_CONFIG ?= pkg-config
PKGS = libavcodec libavutil x11 xext xv

wrd-view: wrd-view.c
	$(CC) $(CFLAGS) $(CPPFLAGS) `$(PKG_CONFIG) --cflags $(PKGS)` -o $@ wrd-view.c $(LDFLAGS) `$(PKG_CONFIG) --libs $(PKGS)`

install: wrd-view
	install -Dm755 wrd-view $(DESTDIR)$(PREFIX)/bin/wrd-view

clean:
	rm -f wrd-view

.PHONY: install clean

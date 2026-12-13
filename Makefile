PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
WARNINGS = -std=c11 -Wall -Wextra -Wpedantic
SESSION_DEPS = glib-2.0 x11
GTK_DEPS = $(SESSION_DEPS) gdk-x11-3.0
SESSION_SOURCES = xfce-spaces.c layout.c
SESSION_HEADERS = session.h layout.h

.PHONY: all check-deps test install clean

all: xfce-spaces

check-deps:
	@$(PKG_CONFIG) --print-errors --exists $(GTK_DEPS)

xfce-spaces: x11.c $(SESSION_SOURCES) $(SESSION_HEADERS) | check-deps
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) $$($(PKG_CONFIG) --cflags $(GTK_DEPS)) \
		$(LDFLAGS) -o $@ x11.c $(SESSION_SOURCES) $$($(PKG_CONFIG) --libs $(GTK_DEPS)) $(LDLIBS)

test-layout: tests/layout.c layout.c layout.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -I. $$($(PKG_CONFIG) --cflags glib-2.0) \
		$(LDFLAGS) -o $@ tests/layout.c layout.c $$($(PKG_CONFIG) --libs glib-2.0) $(LDLIBS)

test-session: tests/session.c $(SESSION_SOURCES) $(SESSION_HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -I. $$($(PKG_CONFIG) --cflags $(SESSION_DEPS)) \
		$(LDFLAGS) -o $@ tests/session.c $(SESSION_SOURCES) $$($(PKG_CONFIG) --libs $(SESSION_DEPS)) $(LDLIBS)

test: test-layout test-session
	./test-layout
	./test-session

install: xfce-spaces
	install -Dm755 xfce-spaces "$(DESTDIR)/usr/bin/xfce-spaces"
	install -Dm644 xfce-spaces.desktop "$(DESTDIR)/etc/xdg/autostart/xfce-spaces.desktop"
	install -Dm644 config.ini "$(DESTDIR)/usr/share/doc/xfce-spaces/config.ini"

clean:
	rm -f xfce-spaces test-layout test-session

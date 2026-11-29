PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
WARNINGS = -std=c11 -Wall -Wextra -Wpedantic
GTK_DEPS = glib-2.0 gdk-x11-3.0 x11 libxfce4windowing-0 libxfce4windowing-x11-0
CONFIG_DIR = $(if $(XDG_CONFIG_HOME),$(XDG_CONFIG_HOME),$(HOME)/.config)

.PHONY: all check-deps test install clean

all: xfce-spaces

check-deps:
	@$(PKG_CONFIG) --print-errors --exists $(GTK_DEPS) 'libxfce4windowing-x11-0 >= 4.20'

xfce-spaces: xfce-spaces.c layout.c layout.h | check-deps
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) $$($(PKG_CONFIG) --cflags $(GTK_DEPS)) \
		$(LDFLAGS) -o $@ xfce-spaces.c layout.c $$($(PKG_CONFIG) --libs $(GTK_DEPS)) $(LDLIBS)

test-layout: tests/layout.c layout.c layout.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -I. $$($(PKG_CONFIG) --cflags glib-2.0) \
		$(LDFLAGS) -o $@ tests/layout.c layout.c $$($(PKG_CONFIG) --libs glib-2.0) $(LDLIBS)

test: test-layout
	./test-layout

install: xfce-spaces
	DESTDIR="$(DESTDIR)" XDG_CONFIG_HOME="$(CONFIG_DIR)" sh ./install.sh

clean:
	rm -f xfce-spaces test-layout

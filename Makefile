PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
WARNINGS = -std=c11 -Wall -Wextra -Wpedantic
GTK_DEPS = glib-2.0 gdk-x11-3.0 x11 libxfce4windowing-x11-0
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
	install -d "$(DESTDIR)$(HOME)/.local/bin" "$(DESTDIR)$(CONFIG_DIR)/xfce-spaces" "$(DESTDIR)$(CONFIG_DIR)/autostart"
	install -m 755 xfce-spaces "$(DESTDIR)$(HOME)/.local/bin/xfce-spaces"
	@test -e "$(DESTDIR)$(CONFIG_DIR)/xfce-spaces/config.ini" || \
		test -L "$(DESTDIR)$(CONFIG_DIR)/xfce-spaces/config.ini" || \
		install -m 644 config.ini "$(DESTDIR)$(CONFIG_DIR)/xfce-spaces/config.ini"
	install -m 644 xfce-spaces.desktop "$(DESTDIR)$(CONFIG_DIR)/autostart/xfce-spaces.desktop"

clean:
	rm -f xfce-spaces test-layout

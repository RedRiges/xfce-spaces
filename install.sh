#!/bin/sh
set -eu

cd "$(dirname "$0")"
config_dir=${DESTDIR:-}${XDG_CONFIG_HOME:-"$HOME/.config"}
bin_dir=${DESTDIR:-}$HOME/.local/bin

install -d "$bin_dir" "$config_dir/xfce-spaces" "$config_dir/autostart"
install -m 755 xfce-spaces "$bin_dir/xfce-spaces"
if [ ! -e "$config_dir/xfce-spaces/config.ini" ] && [ ! -L "$config_dir/xfce-spaces/config.ini" ]; then
    install -m 644 config.ini "$config_dir/xfce-spaces/config.ini"
fi
install -m 644 xfce-spaces.desktop "$config_dir/autostart/xfce-spaces.desktop"

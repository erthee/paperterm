#!/bin/sh
# build paperterm (GTK3 + VTE, no privileged packages needed)
# Replaces binaries by rename, never in place: paperterm is often the terminal
# running this script, and writing over a live exec gives ETXTBSY.
set -e
cd "$(dirname "$0")"
gcc -O2 -Wall -Wextra -o paperterm.new paperterm.c \
    $(pkg-config --cflags --libs gtk+-3.0 vte-2.91) -lm
mv -f paperterm.new paperterm
install -Dm755 paperterm "$HOME/.local/bin/paperterm.new"
mv -f "$HOME/.local/bin/paperterm.new" "$HOME/.local/bin/paperterm"
echo "built and installed: $HOME/.local/bin/paperterm"

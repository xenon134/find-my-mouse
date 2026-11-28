# find-my-mouse — build/install
#
# Needs: gcc, libwayland-dev, libx11-dev, libxext-dev, and (only to
# regenerate the protocol bindings) wayland-scanner.
#
#   make            build ./find-my-mouse
#   make install    install to ~/.local/bin (PREFIX=... to change)
#   make wlshot     build the little screencopy "camera" used for testing

CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra
PREFIX  ?= $(HOME)/.local
BIN      = find-my-mouse

SRC      = find-my-mouse.c \
           wlr-layer-shell-unstable-v1-protocol.c \
           xdg-shell-protocol.c
HDR      = wlr-layer-shell-unstable-v1-client-protocol.h \
           xdg-shell-client-protocol.h
LIBS     = -lwayland-client -lX11 -lXext -lm

all: $(BIN)

$(BIN): $(SRC) $(HDR)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LIBS)

wlr-layer-shell-unstable-v1-client-protocol.h wlr-layer-shell-unstable-v1-protocol.c &: wlr-layer-shell-unstable-v1.xml
	wayland-scanner client-header $< wlr-layer-shell-unstable-v1-client-protocol.h
	wayland-scanner private-code  $< wlr-layer-shell-unstable-v1-protocol.c

xdg-shell-client-protocol.h xdg-shell-protocol.c &: xdg-shell.xml
	wayland-scanner client-header $< xdg-shell-client-protocol.h
	wayland-scanner private-code  $< xdg-shell-protocol.c

wlr-screencopy-unstable-v1-client-protocol.h wlr-screencopy-unstable-v1-protocol.c &: wlr-screencopy-unstable-v1.xml
	wayland-scanner client-header $< wlr-screencopy-unstable-v1-client-protocol.h
	wayland-scanner private-code  $< wlr-screencopy-unstable-v1-protocol.c

wlshot: wlshot.c wlr-screencopy-unstable-v1-protocol.c wlr-screencopy-unstable-v1-client-protocol.h
	$(CC) $(CFLAGS) -o $@ wlshot.c wlr-screencopy-unstable-v1-protocol.c -lwayland-client

install: $(BIN)
	install -Dm755 $(BIN) $(PREFIX)/bin/$(BIN)

clean:
	rm -f $(BIN) wlshot

.PHONY: all install clean

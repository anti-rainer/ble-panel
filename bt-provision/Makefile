# Makefile for bt-provision: BlueZ 5 BLE WiFi provisioning GATT server (C/GIO).
#
# Build on the target device (arm64, Debian 13). Requires libglib2.0-dev
# (provides gio-2.0 / glib-2.0 via pkg-config).
#
#   apt-get install -y libglib2.0-dev pkg-config
#   make
#
# To cross-compile instead:
#   make CC=aarch64-linux-gnu-gcc PKG_CONFIG_PATH=/usr/lib/aarch64-linux-gnu/pkgconfig

CC       ?= gcc
PKGCFG    ?= pkg-config
CFLAGS   ?= -O2 -Wall -Wextra -Wno-unused-parameter -g $(shell $(PKGCFG) --cflags gio-2.0 glib-2.0)
# -lutil for forkpty (terminal PTY support).
LDLIBS    = $(shell $(PKGCFG) --libs   gio-2.0 glib-2.0) -lutil

# Source files live in src/ next to this Makefile.
SRC_DIR   = src

BIN       = bt-provision
SRCS      = $(addprefix $(SRC_DIR)/,gatt-server.c gatt-objects.c agent.c constants.c session.c wifi.c term.c)
OBJS      = $(SRCS:.c=.o)
HDRS      = $(wildcard $(SRC_DIR)/*.h)

$(BIN): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDLIBS)

$(SRC_DIR)/%.o: $(SRC_DIR)/%.c $(HDRS)
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(BIN) $(OBJS)

.PHONY: clean

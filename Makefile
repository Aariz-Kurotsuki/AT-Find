CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter
LDFLAGS ?=
PREFIX ?= $(HOME)/.local
MANDIR ?= $(PREFIX)/share/man/man1
SYSTEMD_USER_DIR ?= $(HOME)/.config/systemd/user

# Optional zstd compression (v4 index). Build with `make NO_ZSTD=1` for a
# dependency-free binary that writes uncompressed v4 indexes.
ifeq ($(NO_ZSTD),1)
ZSTD_CFLAGS :=
ZSTD_LIBS :=
else
ZSTD_CFLAGS := $(shell pkg-config --exists libzstd 2>/dev/null && echo -DHAVE_ZSTD && pkg-config --cflags libzstd)
ZSTD_LIBS := $(shell pkg-config --exists libzstd 2>/dev/null && pkg-config --libs libzstd || (command -v zstd >/dev/null && echo -lzstd))
endif

all: atfind

atfind: src/atfind.c
	$(CC) $(CFLAGS) $(ZSTD_CFLAGS) -o $@ $< $(LDFLAGS) $(ZSTD_LIBS)

clean:
	rm -f atfind *.o

install: atfind atfind.1
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 atfind $(DESTDIR)$(PREFIX)/bin/atfind
	install -d $(DESTDIR)$(MANDIR)
	install -m 644 atfind.1 $(DESTDIR)$(MANDIR)/atfind.1

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/atfind
	rm -f $(DESTDIR)$(MANDIR)/atfind.1

# Optional: install and enable the 15-minute user timer that runs
# `atfind --refresh --quiet` with idle I/O priority. Omit DESTDIR to enable.
install-timer: install
	install -d $(DESTDIR)$(SYSTEMD_USER_DIR)
	install -m 644 contrib/systemd/atfind-refresh.service contrib/systemd/atfind-refresh.timer $(DESTDIR)$(SYSTEMD_USER_DIR)/
	@if [ -z "$(DESTDIR)" ]; then \
		systemctl --user daemon-reload && systemctl --user enable --now atfind-refresh.timer; \
	fi

check: atfind
	ATFIND_BIN=./atfind python3 tests/test_atfind.py

uninstall-timer:
	@if [ -z "$(DESTDIR)" ]; then systemctl --user disable --now atfind-refresh.timer 2>/dev/null || true; fi
	rm -f $(DESTDIR)$(SYSTEMD_USER_DIR)/atfind-refresh.service $(DESTDIR)$(SYSTEMD_USER_DIR)/atfind-refresh.timer
	@if [ -z "$(DESTDIR)" ]; then systemctl --user daemon-reload 2>/dev/null || true; fi

.PHONY: all clean check install uninstall install-timer uninstall-timer

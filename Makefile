CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter
LDFLAGS ?=
PREFIX ?= $(HOME)/.local
MANDIR ?= $(PREFIX)/share/man/man1

# Optional zstd compression (v4 index). Build with `make NO_ZSTD=1` for a
# dependency-free binary that writes uncompressed v4 indexes.
ifeq ($(NO_ZSTD),1)
ZSTD_CFLAGS :=
ZSTD_LIBS :=
else
ZSTD_CFLAGS := $(shell pkg-config --exists libzstd 2>/dev/null && echo -DHAVE_ZSTD && pkg-config --cflags libzstd)
ZSTD_LIBS := $(shell pkg-config --exists libzstd 2>/dev/null && pkg-config --libs libzstd || (command -v zstd >/dev/null && echo -lzstd))
endif

all: atlas-find

atlas-find: src/atlas_find.c
	$(CC) $(CFLAGS) $(ZSTD_CFLAGS) -o $@ $< $(LDFLAGS) $(ZSTD_LIBS)

clean:
	rm -f atlas-find *.o

install: atlas-find atlas-find.1
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 atlas-find $(DESTDIR)$(PREFIX)/bin/atlas-find
	install -d $(DESTDIR)$(MANDIR)
	install -m 644 atlas-find.1 $(DESTDIR)$(MANDIR)/atlas-find.1

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/atlas-find
	rm -f $(DESTDIR)$(MANDIR)/atlas-find.1

.PHONY: all clean install uninstall

CC      = gcc
CFLAGS  = -O2 -Wall $(shell pkg-config --cflags x11 xft 2>/dev/null || echo "-I/usr/include/freetype2")
LDFLAGS = $(shell pkg-config --libs x11 xft 2>/dev/null || echo "-lX11 -lXft") -lm

# Attempt to statically link Xft+fontconfig while keeping X11 dynamic.
# Falls back to fully dynamic if static libs are unavailable.
LDFLAGS_STATIC = -Wl,-Bstatic -lXft -lfreetype -lfontconfig -lexpat \
                 -Wl,-Bdynamic -lX11 -lm

xenmon: xenmon.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS_STATIC) 2>/dev/null || \
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f xenmon

.PHONY: clean

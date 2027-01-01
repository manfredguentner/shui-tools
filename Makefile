.POSIX:

CC         = cc
BASEFLAGS  = -Os -std=c99 -Wall -Wextra
CFLAGS     = $(BASEFLAGS) -pedantic
LDFLAGS    = -s
X11_LDLIBS = -lX11

TARGETS = shavi shakey shselect shedit shbar shread shjt shmd shpnmv

all: $(TARGETS)

shavi: shavi.c
	$(CC) $(LDFLAGS) $(CFLAGS) shavi.c -o shavi

shakey: shakey.c
	$(CC) $(LDFLAGS) $(CFLAGS) shakey.c -o shakey

shselect: shselect.c
	$(CC) $(LDFLAGS) $(CFLAGS) shselect.c -o shselect

shedit: shedit.c
	$(CC) $(LDFLAGS) $(CFLAGS) shedit.c -o shedit

shbar: shbar.c
	$(CC) $(LDFLAGS) $(CFLAGS) shbar.c -o shbar

shread: shread.c
	$(CC) $(LDFLAGS) $(CFLAGS) shread.c -o shread

shjt: shjt.c cJSON.c
	$(CC) $(LDFLAGS) $(CFLAGS) shjt.c cJSON.c -o shjt

shmd: shmd.c md4c.c
	$(CC) $(LDFLAGS) $(BASEFLAGS) shmd.c md4c.c -o shmd

shpnmv: shpnmv.c
	@if command -v pkg-config >/dev/null 2>&1 && pkg-config --exists x11 2>/dev/null; then \
		X11_CFLAGS="`pkg-config --cflags x11`"; \
		X11_LIBS="`pkg-config --libs x11`"; \
	elif [ -d /usr/X11R7/include/X11 ]; then \
		X11_CFLAGS="-I/usr/X11R7/include"; \
		X11_LIBS="-L/usr/X11R7/lib -Wl,-R/usr/X11R7/lib $(X11_LDLIBS)"; \
	elif [ -d /usr/X11R6/include/X11 ]; then \
		X11_CFLAGS="-I/usr/X11R6/include"; \
		X11_LIBS="-L/usr/X11R6/lib -Wl,-R/usr/X11R6/lib $(X11_LDLIBS)"; \
	elif [ -d /usr/pkg/include/X11 ]; then \
		X11_CFLAGS="-I/usr/pkg/include"; \
		X11_LIBS="-L/usr/pkg/lib -Wl,-R/usr/pkg/lib $(X11_LDLIBS)"; \
	elif [ -d /usr/local/include/X11 ]; then \
		X11_CFLAGS="-I/usr/local/include"; \
		X11_LIBS="-L/usr/local/lib -Wl,-R/usr/local/lib $(X11_LDLIBS)"; \
	else \
		X11_CFLAGS=""; \
		X11_LIBS="$(X11_LDLIBS)"; \
	fi; \
	cmd="$(CC) $$X11_CFLAGS $(LDFLAGS) $(CFLAGS) shpnmv.c -o shpnmv $$X11_LIBS"; \
	echo "$$cmd"; \
	$$cmd

clean:
	rm -f $(TARGETS)


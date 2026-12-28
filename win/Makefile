# SPDX-License-Identifier: GPL-2.0-or-later
WIN_CC ?= aarch64-w64-mingw32-gcc
WIN_RC ?= $(WIN_CC:gcc=windres)
CFLAGS := -std=c11 -Wall -Wextra -O2 -static -s
LIBS   := -lgdi32 -luser32 -lshell32 -lsetupapi -ladvapi32 -lm

.PHONY: all clean

all: emberglass-win.exe emberglass-cli.exe

emberglass.res: emberglass.rc resource.h emberglass.ico
	$(WIN_RC) -O coff -o $@ $<

# The overlay: a windowed program, so Windows never opens a terminal for it.
emberglass-win.exe: emberglass-win.c resource.h emberglass.res
	$(WIN_CC) $(CFLAGS) -mwindows -o $@ $< emberglass.res $(LIBS)

# The same code for a terminal.
emberglass-cli.exe: emberglass-win.c resource.h emberglass.res
	$(WIN_CC) $(CFLAGS) -DEG_CONSOLE -mconsole -o $@ $< emberglass.res $(LIBS)

clean:
	rm -f emberglass-win.exe emberglass-cli.exe emberglass.res

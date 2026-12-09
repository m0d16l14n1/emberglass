# SPDX-License-Identifier: GPL-2.0-or-later
WIN_CC ?= aarch64-w64-mingw32-gcc
CFLAGS := -std=c11 -Wall -Wextra -O2
LIBS   := -lgdi32 -luser32 -lshell32 -lsetupapi -ladvapi32 -lm

.PHONY: all clean

all: emberglass-win.exe

emberglass-win.exe: emberglass-win.c
	$(WIN_CC) $(CFLAGS) -o $@ $< $(LIBS)

clean:
	rm -f emberglass-win.exe

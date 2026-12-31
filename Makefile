# Makefile for autocopy
# Author: Igor Brzezek
# Version: 0.0.9

CC_LINUX = gcc
CFLAGS_LINUX = -Wall -Wextra -O2

CC_WIN = x86_64-w64-mingw32-gcc
CFLAGS_WIN = -Wall -Wextra -O2 -static
LIBS_WIN = -luser32 -lgdi32

LIBS_LINUX = -lX11 -lXtst -lXfixes -lpthread

.PHONY: all linux windows clean

ifeq ($(OS),Windows_NT)
all: windows
else
all: linux
endif

linux: autocopy_linux

autocopy_linux: autocopy_linux.c autocopy_common.h
	$(CC_LINUX) $(CFLAGS_LINUX) autocopy_linux.c -o autocopy_linux $(LIBS_LINUX)

windows: autocopy.exe

autocopy.exe: autocopy.c autocopy_common.h
	$(CC_WIN) $(CFLAGS_WIN) autocopy.c -o autocopy.exe $(LIBS_WIN)

clean:
	rm -f autocopy_linux

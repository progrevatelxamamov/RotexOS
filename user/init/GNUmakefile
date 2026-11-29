# RotexOS Fallback Ring-3 `init` (PID 1) & Arch Linux / KDE Plasma 6 Launcher

CC      ?= cc
CFLAGS  := -O2 -pipe -Wall -Wextra -std=gnu11 -ffreestanding -fno-stack-protector \
           -fno-stack-check -fno-PIC -m64 -march=x86-64 -mno-red-zone -nostdlib -nostdinc \
           -isystem ../../kernel/freestanding-c-hdrs/include
LDFLAGS := -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-z,max-page-size=0x1000 \
           -Wl,-z,noexecstack -Wl,-e,_start

.PHONY: all clean
all: bin/init

bin/init: init.c
	mkdir -p bin
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

clean:
	rm -rf bin

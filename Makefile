CC      ?= gcc
CFLAGS  ?= -O3 -flto -g
CFLAGS  += -std=c11 -Wall -Wextra -Wpedantic -Isrc -pthread

CORE := src/sh2.c src/sh2_dasm.c src/saturn.c src/smpc.c src/scu.c src/vdp1.c src/vdp2.c src/vdp2_render.c \
        src/inflate.c src/lzma.c src/chd.c src/disc.c src/cdblock.c src/m68k.c src/scsp.c
CORE_OBJ := $(CORE:%.c=build/%.o)

all: build/saton

build/%.o: %.c $(wildcard src/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

build/saton: $(CORE_OBJ) build/src/main.o build/src/x11.o build/src/pulse.o
	$(CC) $(CFLAGS) $^ -o $@

build/test_sh2: $(CORE_OBJ) build/tests/test_sh2.o
	$(CC) $(CFLAGS) $^ -o $@

build/test_m68k: $(CORE_OBJ) build/tests/test_m68k.o
	$(CC) $(CFLAGS) $^ -o $@

test: build/test_sh2 build/test_m68k
	./build/test_sh2
	./build/test_m68k

clean:
	rm -rf build

.PHONY: all test clean

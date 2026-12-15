CC       ?= gcc
# Instruction set the build may use. The default asks for AVX2 and what
# came with it (2013 onwards). For the Steam Deck: make ARCH=-march=znver2
ARCH     ?= -mavx2 -mbmi -mbmi2 -mlzcnt -mmovbe -mfma -mf16c -mpopcnt
CFLAGS   ?= -O3 -flto -g $(ARCH)
CFLAGS   += -std=c11 -Wall -Wextra -Wpedantic -Isrc/core -Isrc/hal -Isrc/front -pthread
PLATFORM ?= linux

# The core: no operating system calls, only src/hal/hal.h.
CORE := $(addprefix src/core/, sh2.c sh2_dasm.c saturn.c smpc.c scu.c vdp1.c vdp2.c vdp2_render.c \
          inflate.c lzma.c flac.c chd.c disc.c gamedb.c cdblock.c m68k.c scsp.c sh1.c cdlle.c modem.c)
CORE_OBJ := $(CORE:%.c=build/%.o)

# The platform: what the core needs (SYS) and what the front end needs.
SYS_OBJ      := build/src/platform/$(PLATFORM)/sys.o
PLATFORM_OBJ := $(SYS_OBJ) build/src/platform/$(PLATFORM)/x11.o \
                build/src/platform/$(PLATFORM)/vulkan.o build/src/platform/$(PLATFORM)/pulse.o \
                build/src/platform/$(PLATFORM)/gamepad.o build/src/platform/$(PLATFORM)/ctl.o

# What every front end shares; no operating system calls either.
FRONT_OBJ := build/src/front/sound.o build/src/front/png.o build/src/front/control.o

HEADERS := $(wildcard src/core/*.h src/hal/*.h src/front/*.h src/platform/$(PLATFORM)/*.h)

all: build/saton

build/%.o: %.c $(HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# libvulkan and libxcb are loaded with dlopen when the window opens
build/saton: $(CORE_OBJ) $(FRONT_OBJ) $(PLATFORM_OBJ) build/src/main.o
	$(CC) $(CFLAGS) $^ -o $@ -ldl

build/test_sh2: $(CORE_OBJ) $(SYS_OBJ) build/tests/test_sh2.o
	$(CC) $(CFLAGS) $^ -o $@

build/test_m68k: $(CORE_OBJ) $(SYS_OBJ) build/tests/test_m68k.o
	$(CC) $(CFLAGS) $^ -o $@

build/test_sound: build/src/front/sound.o build/tests/test_sound.o
	$(CC) $(CFLAGS) $^ -o $@

build/test_gamepad: build/src/platform/$(PLATFORM)/gamepad.o build/tests/test_gamepad.o
	$(CC) $(CFLAGS) $^ -o $@

# The core may only call the HAL and the parts of the C library that do
# not touch the system: memory, strings, formatting into buffers.
CORE_ALLOWED := hal_[a-z_]* mem[a-z]* str[a-z]* malloc calloc realloc free snprintf sscanf \
                tolower toupper __ctype_[a-z_]* __isoc99_sscanf __stack_chk_fail \
                __[a-z]*_chk _GLOBAL_OFFSET_TABLE_

check-core:
	@mkdir -p build/check
	@for f in $(CORE); do \
	    $(CC) -O1 -std=c11 -Isrc/core -Isrc/hal -c $$f -o build/check/$$(basename $$f .c).o || exit 1; \
	done
	@ld -r build/check/*.o -o build/check/core.o
	@allowed=$$(echo '$(CORE_ALLOWED)' | sed 's/ /|/g'); \
	bad=$$(nm -u build/check/core.o | awk '{print $$2}' | grep -Ev "^($$allowed)$$"); \
	if [ -n "$$bad" ]; then echo "core calls outside the HAL:"; echo "$$bad"; exit 1; fi; \
	echo "core check: only the HAL and plain C library calls"

test: build/test_sh2 build/test_m68k build/test_sound build/test_gamepad check-core
	./build/test_sh2
	./build/test_m68k
	./build/test_sound
	./build/test_gamepad

clean:
	rm -rf build

.PHONY: all test clean check-core

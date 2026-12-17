CC       ?= gcc
# Instruction set the build may use. The default asks for AVX2 and what
# came with it (2013 onwards). For the Steam Deck: make ARCH=-march=znver2
ARCH     ?= -mavx2 -mbmi -mbmi2 -mlzcnt -mmovbe -mfma -mf16c -mpopcnt
CFLAGS   ?= -O3 -flto -g $(ARCH)
CFLAGS   += -std=c11 -Wall -Wextra -Wpedantic -Isrc/core -Isrc/hal -Isrc/front -pthread
PLATFORM ?= linux
# Where objects and binaries go; the Steam Deck build has its own folder
B        ?= build

# The core: no operating system calls, only src/hal/hal.h.
CORE := $(addprefix src/core/, sh2.c sh2_dasm.c saturn.c smpc.c scu.c vdp1.c vdp2.c vdp2_render.c \
          inflate.c lzma.c flac.c chd.c disc.c gamedb.c cdblock.c m68k.c scsp.c sh1.c cdlle.c modem.c)
CORE_OBJ := $(CORE:%.c=$(B)/%.o)

# The platform: what the core needs (SYS) and what the front end needs.
SYS_OBJ      := $(B)/src/platform/$(PLATFORM)/sys.o
PLATFORM_OBJ := $(SYS_OBJ) $(B)/src/platform/$(PLATFORM)/x11.o \
                $(B)/src/platform/$(PLATFORM)/vulkan.o $(B)/src/platform/$(PLATFORM)/pulse.o \
                $(B)/src/platform/$(PLATFORM)/gamepad.o $(B)/src/platform/$(PLATFORM)/ctl.o

# What every front end shares; no operating system calls either.
FRONT_OBJ := $(B)/src/front/sound.o $(B)/src/front/png.o $(B)/src/front/control.o $(B)/src/front/osd.o

HEADERS := $(wildcard src/core/*.h src/hal/*.h src/front/*.h src/platform/$(PLATFORM)/*.h)

all: $(B)/saton

$(B)/%.o: %.c $(HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# libvulkan and libxcb are loaded with dlopen when the window opens
$(B)/saton: $(CORE_OBJ) $(FRONT_OBJ) $(PLATFORM_OBJ) $(B)/src/main.o
	$(CC) $(CFLAGS) $^ -o $@ -ldl

$(B)/test_sh2: $(CORE_OBJ) $(SYS_OBJ) $(B)/tests/test_sh2.o
	$(CC) $(CFLAGS) $^ -o $@

$(B)/test_m68k: $(CORE_OBJ) $(SYS_OBJ) $(B)/tests/test_m68k.o
	$(CC) $(CFLAGS) $^ -o $@

$(B)/test_sound: $(B)/src/front/sound.o $(B)/tests/test_sound.o
	$(CC) $(CFLAGS) $^ -o $@

$(B)/test_gamepad: $(B)/src/platform/$(PLATFORM)/gamepad.o $(B)/tests/test_gamepad.o
	$(CC) $(CFLAGS) $^ -o $@

# The core may only call the HAL and the parts of the C library that do
# not touch the system: memory, strings, formatting into buffers.
CORE_ALLOWED := hal_[a-z_]* mem[a-z]* str[a-z]* malloc calloc realloc free snprintf sscanf \
                tolower toupper __ctype_[a-z_]* __isoc99_sscanf __stack_chk_fail \
                __[a-z]*_chk _GLOBAL_OFFSET_TABLE_

check-core:
	@mkdir -p $(B)/check
	@for f in $(CORE); do \
	    $(CC) -O1 -std=c11 -Isrc/core -Isrc/hal -c $$f -o $(B)/check/$$(basename $$f .c).o || exit 1; \
	done
	@ld -r $(B)/check/*.o -o $(B)/check/core.o
	@allowed=$$(echo '$(CORE_ALLOWED)' | sed 's/ /|/g'); \
	bad=$$(nm -u $(B)/check/core.o | awk '{print $$2}' | grep -Ev "^($$allowed)$$"); \
	if [ -n "$$bad" ]; then echo "core calls outside the HAL:"; echo "$$bad"; exit 1; fi; \
	echo "core check: only the HAL and plain C library calls"

test: $(B)/test_sh2 $(B)/test_m68k $(B)/test_sound $(B)/test_gamepad check-core
	./$(B)/test_sh2
	./$(B)/test_m68k
	./$(B)/test_sound
	./$(B)/test_gamepad

# The Steam Deck build (Zen 2), in build/deck, next to the usual one.
# tools/deck/install.sh puts it on the Deck.
deck:
	$(MAKE) B=build/deck ARCH=-march=znver2 build/deck/saton

clean:
	rm -rf build

.PHONY: all test clean check-core deck

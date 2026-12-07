# port/Makefile — native build of the Minish Cap port.
#
# Compiles the decompiled game logic (src/**/*.c) together with the port
# layer (port/*.c) into a native executable. The GBA address space is
# mapped at its real addresses via mmap (see port/gba_hw.c), and the
# EWRAM/IWRAM C globals are linked at their real addresses (0x02000000 /
# 0x03000000) so they coincide with the mapped memory.
#
#   make            -> build/native/tmc
#   make run ROM=path/to/rom.gba   -> build the game and run it
#   make clean

CC      ?= gcc
CFLAGS  := -O2 -g -w -fno-strict-aliasing -fno-builtin -fcommon \
           -DUSA -DENGLISH -DREVISION=0 \
           -Iport/include -Iport -Iinclude -Ibuild/native
LDFLAGS := -no-pie -rdynamic \
           -Wl,--section-start=.ewram_data=0x2000000 \
           -Wl,--section-start=.iwram_data=0x3000000 \
           -Wl,--defsym=gGlobalGfxAndPalettes=0x085A2E80 \
           -lm

# All decompiled game C sources except the M4A engine (a silent stub
# backend in port/m4a.c is used for now; the real engine can be swapped in).
SRC_C := $(shell find src -name '*.c' | grep -v '^src/gba/m4a.c$$')
PORT_C := $(shell find port -maxdepth 1 -name '*.c')

OBJ_DIR := build/native
OFFSETS_DIR := $(OBJ_DIR)/assets
OFFSETS := $(OFFSETS_DIR)/map_offsets.h $(OFFSETS_DIR)/gfx_offsets.h

OBJS := $(patsubst %.c,$(OBJ_DIR)/%.o,$(SRC_C) $(PORT_C))

TARGET := $(OBJ_DIR)/tmc

.PHONY: all run clean offsets
all: $(TARGET)

offsets: $(OFFSETS)

$(OFFSETS): port/gen_offsets_real.py
	@mkdir -p $(OFFSETS_DIR)
	python3 port/gen_offsets_real.py $(OFFSETS_DIR)

$(TARGET): $(OBJS) $(OFFSETS)
	@mkdir -p $(dir $@)
	$(CC) $(OBJS) -o $@ $(LDFLAGS)

$(OBJ_DIR)/%.o: %.c $(OFFSETS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

run: $(TARGET)
	$(TARGET) $(ROM)

clean:
	rm -rf build

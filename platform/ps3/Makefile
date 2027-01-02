# TEE IIW CUBE for the PlayStation 3: "make" with PSL1GHT, see BUILDING.md
# Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
# SPDX-License-Identifier: GPL-2.0-only

export PS3DEV  ?= /usr/local/ps3dev
export PSL1GHT ?= $(PS3DEV)

export PATH := $(PS3DEV)/bin:$(PS3DEV)/ppu/bin:$(PS3DEV)/spu/bin:$(PATH)

PPU_CC   := powerpc64-ps3-elf-gcc
PPU_CXX  := powerpc64-ps3-elf-g++
PPU_AS   := powerpc64-ps3-elf-as
PPU_STRIP:= powerpc64-ps3-elf-strip
SPU_CC   := spu-gcc
BIN2S    := $(PS3DEV)/bin/bin2s
SPRX     := $(PS3DEV)/bin/sprxlinker
SELF     := $(PS3DEV)/bin/make_self
SELF_NPDRM := $(PS3DEV)/bin/make_self_npdrm
FSELF    := $(PS3DEV)/bin/fself
SFO      := $(PS3DEV)/bin/sfo.py
PKG      := $(PS3DEV)/bin/pkg.py
PKG_FIN  := $(PS3DEV)/bin/package_finalize
SFOXML   := sfo.xml
ICON0    := ICON0.PNG

TARGET    := harissacube_ps3
TITLE     := TEE IIW CUBE V0.1.5
APPID     := HCUBE0001
CONTENTID := UP0001-$(APPID)_00-0000000000000000
BUILDDIR  := build
ROOT      := ../..
VERSION   := $(shell tr -d '\r\n' < $(ROOT)/VERSION)

COMMON_INC := -I$(ROOT) -I$(PSL1GHT)/ppu/include -I$(PSL1GHT)/ppu/include/simdmath
COMMON_DEF := -DZ_SOLO -DZSTD_DISABLE_ASM -DZSTD_LEGACY_SUPPORT=0 -DCX_VERSION=$(VERSION) -DCX_JIT_WIDE=1

PPU_MACH  := -mcpu=cell -mhard-float -ffunction-sections -fdata-sections
PPU_CFLAGS:= -O2 $(PPU_MACH) $(COMMON_INC) $(COMMON_DEF) -Wall -Wno-unused-function -Wno-sign-compare
PPU_CXXFLAGS := $(PPU_CFLAGS) -std=gnu++11 -fno-exceptions -fno-rtti -DPS3_APPID='"$(APPID)"'

# RPCS3 cannot give out memory for code the way a console does: "make RPCS3_JIT=1" makes a version whose JIT runs there and only there
ifdef RPCS3_JIT
PPU_CXXFLAGS += -DPS3_JIT_RPCS3
endif

# An SPE reads the graphics commands of the game. GXS_TELL=600: a line with its numbers in the log every 600 fields
GXS ?= 1
ifdef GXS
PPU_CXXFLAGS += -DPS3_GXS=$(GXS)
endif
ifdef GXS_TELL
PPU_CXXFLAGS += -DPS3_GXS_TELL=$(GXS_TELL)
endif
ifdef GXS_DOES
PPU_CXXFLAGS += -DPS3_GXS_DOES=$(GXS_DOES)
endif

PPU_LDFLAGS := -T lv2_jit.ld -L$(PSL1GHT)/ppu/lib -Wl,--gc-sections -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=memalign,--wrap=free
PPU_LIBS    := -lpngdec -ljpgdec -lsysmodule -lrsx -lgcm_sys -laudio -lio -lsysutil -llv2 -lm -lstdc++

SPU_CFLAGS  := -O2 -I$(PSL1GHT)/spu/include -I$(PSL1GHT)/spu/include/simdmath -Wall
# -s: the programs for the SPEs without symbols and debug information, they are smaller
SPU_LDFLAGS := -L$(PSL1GHT)/spu/lib -lsputhread -s

# Source lists
CORE_CPP := $(wildcard $(ROOT)/core/*/*.cpp)
PS3_CPP  := main.cpp ps3_menu.cpp ps3_ui.cpp ps3_font.cpp ps3_library.cpp ps3_title.cpp ps3_motion.cpp ps3_blocks.cpp ps3_card.cpp ps3_clicks.cpp ps3_video.cpp ps3_draw.cpp ps3_rsx.cpp ps3_gx.cpp ps3_gx_fp.cpp ps3_gx_vp.cpp ps3_gx_vtx.cpp ps3_gxs.cpp ps3_gxs_spe.cpp ps3_pad.cpp ps3_audio.cpp ps3_spe.cpp ps3_dsp.cpp ps3_thp.cpp ps3_disc.cpp ps3_jit.cpp ps3_fault.cpp ps3_mem.cpp

ZLIB_C := \
	$(ROOT)/third_party/zlib/adler32.c \
	$(ROOT)/third_party/zlib/crc32.c \
	$(ROOT)/third_party/zlib/inffast.c \
	$(ROOT)/third_party/zlib/inflate.c \
	$(ROOT)/third_party/zlib/inftrees.c \
	$(ROOT)/third_party/zlib/zutil.c

ZSTD_C := \
	$(ROOT)/third_party/zstd/lib/common/debug.c \
	$(ROOT)/third_party/zstd/lib/common/entropy_common.c \
	$(ROOT)/third_party/zstd/lib/common/error_private.c \
	$(ROOT)/third_party/zstd/lib/common/fse_decompress.c \
	$(ROOT)/third_party/zstd/lib/common/xxhash.c \
	$(ROOT)/third_party/zstd/lib/common/zstd_common.c \
	$(ROOT)/third_party/zstd/lib/decompress/huf_decompress.c \
	$(ROOT)/third_party/zstd/lib/decompress/zstd_ddict.c \
	$(ROOT)/third_party/zstd/lib/decompress/zstd_decompress.c \
	$(ROOT)/third_party/zstd/lib/decompress/zstd_decompress_block.c

CORE_OBJS := $(patsubst $(ROOT)/%.cpp,$(BUILDDIR)/core/%.o,$(CORE_CPP))
PS3_OBJS  := $(patsubst %.cpp,$(BUILDDIR)/ps3/%.o,$(PS3_CPP))
ZLIB_OBJS := $(patsubst $(ROOT)/%.c,$(BUILDDIR)/tp/%.o,$(ZLIB_C))
ZSTD_OBJS := $(patsubst $(ROOT)/%.c,$(BUILDDIR)/tp/%.o,$(ZSTD_C))
SPU_C     := spe_worker.c spe_ax.c spe_aes.c spe_tex.c spe_vtx.c spe_thp.c
SPU_OBJS  := $(patsubst %.c,$(BUILDDIR)/spu/%.o,$(SPU_C))
SPU_ELF   := $(BUILDDIR)/spe_worker.elf
SPU_BIN_O := $(BUILDDIR)/spe_worker_elf.o
GXS_C     := gxs_main.c gxs_fifo.c gxs_parse.c gxs_rsx.c gxs_prog.c gxs_tex.c gxs_pixel.c gxs_vtx.c gxs_draw.c gxs_copy.c
GXS_OBJS  := $(patsubst %.c,$(BUILDDIR)/spu/%.o,$(GXS_C))
GXS_ELF   := $(BUILDDIR)/gxs.elf
GXS_BIN_O := $(BUILDDIR)/gxs_elf.o

ALL_OBJS  := $(CORE_OBJS) $(PS3_OBJS) $(ZLIB_OBJS) $(ZSTD_OBJS) $(SPU_BIN_O) $(GXS_BIN_O)

.PHONY: all clean pkg self

all: $(TARGET).self $(TARGET).pkg

# --- SPU Kernel -> Embedded Object ---
$(BUILDDIR)/spu/%.o: spu/%.c spu/spe.h spu/spe_shared.h
	@mkdir -p $(dir $@)
	@echo "[SPU-CC] $<"
	@$(SPU_CC) $(SPU_CFLAGS) -c $< -o $@

$(SPU_ELF): $(SPU_OBJS)
	@echo "[SPU-LD] $@"
	@$(SPU_CC) $(SPU_OBJS) $(SPU_LDFLAGS) -o $@

$(SPU_BIN_O): $(SPU_ELF)
	@echo "[BIN2S]  $<"
	@$(BIN2S) -a 128 $< > $(BUILDDIR)/spe_worker_elf.S
	@$(PPU_AS) $(BUILDDIR)/spe_worker_elf.S -o $@

# the graphics front end, a program of its own
$(BUILDDIR)/spu/gxs_%.o: spu/gxs_%.c spu/gxs.h spu/gxs_draw.h spu/gxs_fifo.h spu/gxs_regs.h spu/gxs_shared.h
	@mkdir -p $(dir $@)
	@echo "[SPU-CC] $<"
	@$(SPU_CC) $(SPU_CFLAGS) -c $< -o $@

$(GXS_ELF): $(GXS_OBJS)
	@echo "[SPU-LD] $@"
	@$(SPU_CC) $(GXS_OBJS) $(SPU_LDFLAGS) -o $@

$(GXS_BIN_O): $(GXS_ELF)
	@echo "[BIN2S]  $<"
	@$(BIN2S) -a 128 $< > $(BUILDDIR)/gxs_elf.S
	@$(PPU_AS) $(BUILDDIR)/gxs_elf.S -o $@

$(BUILDDIR)/ps3/ps3_gx.o: ps3_gx_share.inl ps3_gx_share.h spu/gxs_shared.h
$(BUILDDIR)/ps3/ps3_gxs.o $(BUILDDIR)/ps3/ps3_gxs_spe.o: ps3_gxs.h ps3_gx_share.h spu/gxs_shared.h

# --- PPU Objects ---
$(BUILDDIR)/ps3/%.o: %.cpp
	@mkdir -p $(dir $@)
	@echo "[PPU-CXX] $<"
	@$(PPU_CXX) $(PPU_CXXFLAGS) -c $< -o $@

$(BUILDDIR)/core/%.o: $(ROOT)/%.cpp
	@mkdir -p $(dir $@)
	@echo "[CORE]   $<"
	@$(PPU_CXX) $(PPU_CXXFLAGS) -c $< -o $@

# The recompiler works in the middle of the game, on code the game reaches for the first time. Without gaps between its parts more of it
# fits into the 32 KB of the instruction cache: a tenth faster, measured on the console
$(BUILDDIR)/core/core/jit/cx_jit_gen.o: PPU_CXXFLAGS += -finline-functions -falign-functions=128 -fno-align-jumps -fno-align-loops -fno-align-labels

$(BUILDDIR)/tp/%.o: $(ROOT)/%.c
	@mkdir -p $(dir $@)
	@echo "[3RDP]   $<"
	@$(PPU_CC) $(PPU_CFLAGS) -c $< -o $@

# --- Link ELF ---
$(TARGET).elf: $(ALL_OBJS) lv2_jit.ld
	@echo "[LINK]   $@"
	@$(PPU_CXX) $(ALL_OBJS) $(PPU_LDFLAGS) $(PPU_LIBS) -o $@

# --- Sign SELF / FSELF ---
$(TARGET).self: $(TARGET).elf
	@echo "[SELF]   $@"
	@mkdir -p $(BUILDDIR)
	@$(PPU_STRIP) $< -o $(BUILDDIR)/$(TARGET).elf
	@$(SPRX) $(BUILDDIR)/$(TARGET).elf
	@$(SELF) $(BUILDDIR)/$(TARGET).elf $@
	@$(FSELF) $(BUILDDIR)/$(TARGET).elf $(TARGET).fake.self

# --- Package PKG ---
$(TARGET).pkg: $(TARGET).self
	@echo "[PKG]    $@"
	@mkdir -p $(BUILDDIR)/pkg/USRDIR
	@cp $(ICON0) PIC1.PNG $(BUILDDIR)/pkg/
	@mkdir -p $(BUILDDIR)/pkg/USRDIR/data/sys
	@cp $(ROOT)/data/sys/font_*.bin $(ROOT)/data/sys/font-licenses.txt $(BUILDDIR)/pkg/USRDIR/data/sys/
	@cp $(ROOT)/LICENSE $(ROOT)/THIRD_PARTY_NOTICES.txt $(BUILDDIR)/pkg/USRDIR/
	@$(SELF_NPDRM) $(BUILDDIR)/$(TARGET).elf $(BUILDDIR)/pkg/USRDIR/EBOOT.BIN $(CONTENTID) > /dev/null
	@$(SFO) --title "$(TITLE)" --appid "$(APPID)" -f $(SFOXML) $(BUILDDIR)/pkg/PARAM.SFO
	@$(PKG) --contentid $(CONTENTID) $(BUILDDIR)/pkg/ $@ > /dev/null
	@cp $@ $(TARGET).gnpdrm.pkg
	@$(PKG_FIN) $(TARGET).gnpdrm.pkg

clean:
	rm -rf $(BUILDDIR) $(TARGET).elf $(TARGET).self $(TARGET).fake.self $(TARGET).pkg $(TARGET).gnpdrm.pkg

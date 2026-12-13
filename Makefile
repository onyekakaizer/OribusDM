# =============================================================================
#  OribusDM - PS4 homebrew download manager
#  Native macOS / Linux build using the OpenOrbis PS4 toolchain.
#
#    make            build OribusDM.pkg
#    make env        print the detected toolchain paths
#    make assets     regenerate icon0/pic1/pic0 from tools/gen_assets.py
#    make font       regenerate the bitmap font header
#    make clean      remove build artefacts (keeps the packaged pkg)
#    make distclean  remove everything generated, including the .pkg
# =============================================================================

TITLE       := OribusDM
# VERSION is what goes into param.sfo (max 8 chars); SEMVER names the artefact.
VERSION     := 1.18
SEMVER      := 1.0.18
TITLE_ID    := ORBD00001
CONTENT_ID  := IV0000-ORBD00001_00-ORIBUSDM00000000

# OpenOrbis toolchain location ($OO_PS4_TOOLCHAIN wins, else ~/OpenOrbis).
TOOLCHAIN ?= $(OO_PS4_TOOLCHAIN)
ifeq ($(strip $(TOOLCHAIN)),)
TOOLCHAIN := $(HOME)/OpenOrbis
endif

BUILD_DIR   := build
ELF_FILE    := $(BUILD_DIR)/OribusDM.elf
OELF_FILE   := $(BUILD_DIR)/OribusDM.oelf
EBOOT       := eboot.bin
GP4         := pkg.gp4
PKG         := OribusDM.pkg
OBJ_DIR     := $(BUILD_DIR)/obj

# ---------------------------------------------------------------------------
# Toolchain / host detection
# ---------------------------------------------------------------------------
UNAME_S := $(shell uname -s)

LLVM_CANDIDATES := /opt/homebrew/opt/llvm /usr/local/opt/llvm $(HOME)/.llvm
LLVM_PREFIX := $(firstword $(foreach candidate,$(LLVM_CANDIDATES),$(if $(wildcard $(candidate)/bin/clang++),$(candidate))))
ifeq ($(strip $(LLVM_PREFIX)),)
LLVM_PREFIX := $(dir $(patsubst %/,%,$(dir $(shell command -v clang++ 2>/dev/null))))
endif

CC      := $(LLVM_PREFIX)/bin/clang
CXX     := $(LLVM_PREFIX)/bin/clang++

# ld.lld ships with Homebrew's llvm or the standalone lld formula.
LLD_CANDIDATES := $(LLVM_PREFIX)/bin/ld.lld /opt/homebrew/opt/lld/bin/ld.lld \
                  /usr/local/opt/lld/bin/ld.lld /opt/homebrew/bin/ld.lld \
                  /usr/local/bin/ld.lld /usr/bin/ld.lld
LD := $(firstword $(foreach candidate,$(LLD_CANDIDATES),$(if $(wildcard $(candidate)),$(candidate))))
ifeq ($(strip $(LD)),)
LD := ld.lld
endif

ifeq ($(UNAME_S),Darwin)
    PLATFORM_DIR := macos
    FSELF_TOOL   := create-fself-macos
else
    PLATFORM_DIR := linux
    FSELF_TOOL   := create-fself
endif

TOOLS := $(TOOLCHAIN)/bin/$(PLATFORM_DIR)
CREATEGP4   := $(TOOLS)/create-gp4
PKGTOOL     := $(TOOLS)/PkgTool.Core
CREATEFSELF := $(TOOLS)/$(FSELF_TOOL)

# ---------------------------------------------------------------------------
# Sources and flags
# ---------------------------------------------------------------------------
SRC_FILES := $(wildcard src/*.cpp)
OBJ_FILES := $(patsubst src/%.cpp,$(OBJ_DIR)/%.o,$(SRC_FILES))
DEP_FILES := $(OBJ_FILES:.o=.d)

INCLUDES := -Iinclude

BASE_FLAGS := --target=x86_64-pc-freebsd12-elf -fPIC -funwind-tables \
              -isysroot $(TOOLCHAIN) -isystem $(TOOLCHAIN)/include

CXXFLAGS := $(BASE_FLAGS) -isystem $(TOOLCHAIN)/include/c++/v1 \
            $(INCLUDES) -std=c++17 -O2 -g -Wall -Wextra -Wno-unused-parameter \
            -D_GNU_SOURCE -MMD -MP

LDFLAGS = -m elf_x86_64 -pie --script $(TOOLCHAIN)/link.x --eh-frame-hdr \
          -L$(TOOLCHAIN)/lib $(LIBS) $(TOOLCHAIN)/lib/crt1.o

# Only libraries that are provably resident on a retail console (every entry
# here is used by an OpenOrbis sample) are linked statically. Optional modules
# (libSceImeDialog) are loaded at runtime instead, because a missing import
# fails eboot.bin at load time and surfaces as CE-34878-0 before main() runs.
LIBS := -lc -lkernel -lc++ \
        -lSceVideoOut -lSceSysmodule -lScePad -lSceUserService \
        -lSceNet -lSceSsl -lSceHttp -lSceSystemService

ASSETS    := $(wildcard assets/**/*)
MODULES   := $(wildcard sce_module/*)
SYSFILES  := sce_sys/param.sfo sce_sys/icon0.png sce_sys/pic1.png sce_sys/pic0.png \
             sce_sys/about/right.sprx

PKG_FILES := $(EBOOT) $(SYSFILES) $(MODULES) $(ASSETS)

# ---------------------------------------------------------------------------
# Targets
# ---------------------------------------------------------------------------
.PHONY: all clean distclean env assets font check-tools

all: $(PKG)

# PkgTool.Core names its output after the content id, so rename it afterwards.
$(PKG): $(GP4) $(PKGTOOL)
	@echo "==> packaging $(PKG)"
	@$(PKGTOOL) pkg_build $(GP4) . > $(BUILD_DIR)/pkgtool.log 2>&1 || \
		(echo "PkgTool failed:"; tail -20 $(BUILD_DIR)/pkgtool.log; exit 1)
	@mv -f $(CONTENT_ID).pkg $(PKG)
	@test -f $(PKG) || (echo "PkgTool did not produce $(PKG)"; exit 1)
	@echo "==> $(PKG) built: $$(du -h $(PKG) | cut -f1)"

$(GP4): $(ELF_FILE) $(EBOOT) $(SYSFILES) $(MODULES) $(ASSETS)
	@echo "==> generating $@"
	@$(CREATEGP4) -out $(GP4) --content-id=$(CONTENT_ID) --files "$(PKG_FILES)"

$(EBOOT): $(ELF_FILE) $(CREATEFSELF)
	@echo "==> creating eboot.bin"
	@$(CREATEFSELF) -in=$(ELF_FILE) -out=$(OELF_FILE) --eboot "$(EBOOT)" --paid 0x3800000000000011

$(ELF_FILE): $(OBJ_FILES)
	@echo "==> linking $(ELF_FILE)"
	@$(LD) $(OBJ_FILES) -o $(ELF_FILE) $(LDFLAGS)

$(OBJ_DIR)/%.o: src/%.cpp
	@mkdir -p $(OBJ_DIR)
	@echo "==> compiling $<"
	@$(CXX) $(CXXFLAGS) -c $< -o $@

# Generated param.sfo (PkgTool.Core) - pinned values so incremental builds are stable.
sce_sys/param.sfo: Makefile | $(PKGTOOL)
	@echo "==> writing sce_sys/param.sfo"
	@$(PKGTOOL) sfo_new $@ > /dev/null
	@$(PKGTOOL) sfo_setentry $@ APP_TYPE --type Integer --maxsize 4 --value 1 > /dev/null
	@$(PKGTOOL) sfo_setentry $@ APP_VER --type Utf8 --maxsize 8 --value '$(VERSION)' > /dev/null
	@$(PKGTOOL) sfo_setentry $@ ATTRIBUTE --type Integer --maxsize 4 --value 0 > /dev/null
	@$(PKGTOOL) sfo_setentry $@ CATEGORY --type Utf8 --maxsize 4 --value 'gd' > /dev/null
	@$(PKGTOOL) sfo_setentry $@ CONTENT_ID --type Utf8 --maxsize 48 --value '$(CONTENT_ID)' > /dev/null
	@$(PKGTOOL) sfo_setentry $@ DOWNLOAD_DATA_SIZE --type Integer --maxsize 4 --value 0 > /dev/null
	@$(PKGTOOL) sfo_setentry $@ SYSTEM_VER --type Integer --maxsize 4 --value 0 > /dev/null
	@$(PKGTOOL) sfo_setentry $@ TITLE --type Utf8 --maxsize 128 --value '$(TITLE)' > /dev/null
	@$(PKGTOOL) sfo_setentry $@ TITLE_ID --type Utf8 --maxsize 12 --value '$(TITLE_ID)' > /dev/null
	@$(PKGTOOL) sfo_setentry $@ VERSION --type Utf8 --maxsize 8 --value '$(VERSION)' > /dev/null

$(PKGTOOL) $(CREATEGP4) $(CREATEFSELF):
	@test -d $(TOOLCHAIN) || (echo "OpenOrbis toolchain not found at $(TOOLCHAIN)"; echo "set OO_PS4_TOOLCHAIN or install it into ~/OpenOrbis"; exit 1)

assets: sce_sys/icon0.png sce_sys/pic1.png sce_sys/pic0.png

# All three system images are produced by the same generator, so a change to it
# must regenerate every one of them (pic0 included, or the package goes stale).
sce_sys/icon0.png sce_sys/pic1.png sce_sys/pic0.png: tools/gen_assets.py
	@python3 tools/gen_assets.py

font: include/font8x8.hpp

include/font8x8.hpp: tools/gen_font.py
	@python3 tools/gen_font.py 13

# Snapshot the validated package under releases/ (tracked in git).
.PHONY: release
release: $(PKG)
	@mkdir -p releases
	@cp -f $(PKG) releases/$(TITLE)-v$(SEMVER).pkg
	@echo "==> releases/$(TITLE)-v$(SEMVER).pkg ($$(du -h $(PKG) | cut -f1))"
	@shasum -a 256 releases/$(TITLE)-v$(SEMVER).pkg 2>/dev/null || sha256sum releases/$(TITLE)-v$(SEMVER).pkg

env:
	@echo "host:        $(UNAME_S) $$(uname -m)"
	@echo "toolchain:   $(TOOLCHAIN)"
	@echo "cc:          $(CC)"
	@echo "cxx:         $(CXX)"
	@echo "ld:          $(LD)"
	@echo "tools:       $(TOOLS)"
	@echo "pkg:         $(PKG) ($(CONTENT_ID)) v$(SEMVER)"
	@echo "sources:     $(words $(SRC_FILES)) file(s)"

check-tools: $(PKGTOOL) $(CREATEGP4) $(CREATEFSELF)
	@echo "toolchain binaries present in $(TOOLS)"

clean:
	@rm -rf $(BUILD_DIR) $(GP4) $(EBOOT)
	@echo "==> cleaned build artefacts"

distclean: clean
	@rm -f $(PKG) sce_sys/param.sfo
	@echo "==> removed generated package"

-include $(DEP_FILES)

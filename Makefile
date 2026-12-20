# LankeOS Logo — C 构建系统
#
# 目录约定：
#   src/                 标志源模板（2 套图标 + 1 套字标）
#   tools/               构建工具源码 lankeos-build.c
#   third_party/chafa/   git submodule（chafa 1.18.3 源码，只读）
#   build/               全部构建产物：chafa 源码副本与编译树、chafa.a、lankeos-build
#   dist/                最终输出：{svg,png}/{light,dark}/ + ascii/{,fastfetch/}
#
# 并行：JOBS=N make（默认 CPU 线程数）

CC         ?= cc
CFLAGS     ?= -O2
PKG_CONFIG ?= pkg-config
JOBS       ?= $(shell nproc 2>/dev/null || echo 4)

CHAFA_DIR   := third_party/chafa
CHAFA_BUILD := build/chafa-src
CHAFA_LIB   := $(CHAFA_BUILD)/chafa/.libs/libchafa.a
CHAFA_A     := build/chafa.a
BUILD_BIN   := build/lankeos-build
DIST        := dist

CHAFA_CONFIGURE_FLAGS := --disable-shared --enable-static --without-tools --disable-man \
    --without-avif --without-heif --without-jpeg --without-svg --without-tiff \
    --without-webp --without-jxl

CFLAGS += -std=gnu11 -Wall \
          $(shell $(PKG_CONFIG) --cflags glib-2.0 librsvg-2.0 cairo) \
          -I$(CHAFA_DIR)/chafa -I$(CHAFA_BUILD)/chafa
LIBS   := $(CHAFA_A) $(shell $(PKG_CONFIG) --libs glib-2.0 librsvg-2.0 cairo) -lm

.DEFAULT_GOAL := all
.PHONY: all build chafa svg clean rebuild check help

all: build

build: $(BUILD_BIN)
	./$(BUILD_BIN) --jobs $(JOBS)

chafa: $(CHAFA_A)

# 从 submodule 的干净快照（git archive，强 LF）在 build/ 内生成并编译 chafa
$(CHAFA_LIB): $(CHAFA_DIR)/configure.ac Makefile
	rm -rf $(CHAFA_BUILD)
	mkdir -p $(CHAFA_BUILD)
	git -c core.eol=lf -C $(CHAFA_DIR) archive HEAD | tar -x -C $(CHAFA_BUILD)
	cd $(CHAFA_BUILD) && NOCONFIGURE=1 ./autogen.sh >/dev/null 2>&1
	cd $(CHAFA_BUILD) && ./configure $(CHAFA_CONFIGURE_FLAGS) >/dev/null 2>&1
	cd $(CHAFA_BUILD) && $(MAKE) -j$(JOBS) >/dev/null 2>&1

$(CHAFA_A): $(CHAFA_LIB)
	cp $< $@

$(BUILD_BIN): tools/lankeos-build.c $(CHAFA_A)
	$(CC) $(CFLAGS) $< -o $@ $(LIBS)

svg: $(BUILD_BIN)
	./$(BUILD_BIN) --jobs $(JOBS) --svg-only

clean:
	rm -rf $(DIST) build

rebuild: clean build

check:
	@test -d $(DIST) || { echo "dist/ 不存在，先运行 make"; exit 1; }
	@for k in svg png; do \
	  for t in light dark; do \
	    d=$(DIST)/$$k/$$t; \
	    n=$$(ls $$d | wc -l); \
	    f=$$(find $$d -maxdepth 1 -type f | wc -l); \
	    l=$$(find $$d -maxdepth 1 -type l | wc -l); \
	    echo "$$k/$$t: entries=$$n files=$$f links=$$l"; \
	    test $$n -eq 18 || exit 1; \
	  done; \
	  echo "$$k total: files=$$(find $(DIST)/$$k -type f | wc -l) links=$$(find $(DIST)/$$k -type l | wc -l)"; \
	  test $$(find $(DIST)/$$k -type f | wc -l) -eq 27 || exit 1; \
	  test $$(find $(DIST)/$$k -type l | wc -l) -eq 9 || exit 1; \
	done
	@test -z "$$(find $(DIST) -xtype l)" || { echo "有断链"; exit 1; }
	@test $$(find $(DIST)/svg -type f -exec sha256sum {} + | awk '{print $$1}' | sort -u | wc -l) -eq 27 || exit 1
	@test $$(find $(DIST)/png -type f -exec sha256sum {} + | awk '{print $$1}' | sort -u | wc -l) -eq 27 || exit 1
	@test -d $(DIST)/ascii || { echo "dist/ascii 不存在"; exit 1; }
	@n_asc=$$(ls $(DIST)/ascii/*.txt 2>/dev/null | wc -l); \
	 n_ff=$$(ls $(DIST)/ascii/fastfetch/*.txt 2>/dev/null | wc -l); \
	 echo "ascii: $$n_asc txt + $$n_ff fastfetch"; test $$n_asc -eq 3 || exit 1; test $$n_ff -eq 3 || exit 1
	@test -s $(DIST)/ascii/lankeos-icon.txt && test -s $(DIST)/ascii/lankeos-horizontal.txt && test -s $(DIST)/ascii/lankeos-vertical.txt
	@test -s $(DIST)/ascii/fastfetch/lankeos-icon.txt && test -s $(DIST)/ascii/fastfetch/lankeos-horizontal.txt && test -s $(DIST)/ascii/fastfetch/lankeos-vertical.txt
	@grep -q $$'\033\[38;2;' $(DIST)/ascii/lankeos-icon.txt && grep -qF '$$' $(DIST)/ascii/fastfetch/lankeos-icon.txt
	@echo "check ok: svg/png 36 entries (27 unique + 9 symlinks) + 3 ascii (ANSI) + 3 fastfetch"

help:
	@echo "make / make build : 构建 build/chafa.a + build/lankeos-build，生成 dist/"
	@echo "                    JOBS=N make 指定线程数"
	@echo "make chafa        : 只构建 build/chafa.a"
	@echo "make svg          : 只生成 SVG（含去重）"
	@echo "make clean        : 删除 dist/ 与整个 build/"
	@echo "make rebuild      : clean + build"
	@echo "make check        : 校验目录数量、软链接、哈希与 ASCII"

# T113 Web Panel —— BingPi-M2 单文件 C 管理面板
#
# 交叉编译说明
# ============
# 板上是 musl libc，必须用 musl 工具链。产物静态链接，无运行库依赖。
#
# 用法：
#   make TC=/home/alex/t113/Tina-Linux/prebuilt/gcc/linux-x86/arm/toolchain-sunxi-musl/toolchain/bin
#   make deploy                       # 推送到板子 /opt/webpanel
#   make clean
#
# 目录约定（与 t113-h264-player 一致）：
#   src/      源码
#   build/    所有中间产物（.o / .d / 生成的 index_html_def.c），镜像 src/ 结构
#   release/  最终可执行文件
#
# 板上运行配置：二进制 /opt/webpanel、启动脚本 /etc/init.d/S97t113-web-panel、
#       pidfile /var/run/webpanel.pid、进程名 webpanel。

# ---------------------------------------------------------------------------
# 工具链
# ---------------------------------------------------------------------------

TOOLCHAIN ?= $(CURDIR)/toolchain/bin
CROSS     ?= arm-openwrt-linux-

# 允许用 TC=... 直接覆盖工具链 bin 目录（必须在 CC 定义之前处理）
ifdef TC
TOOLCHAIN := $(TC)
endif

# 工具链里的 gcc wrapper 会检查 STAGING_DIR，不设就每步打警告
export STAGING_DIR ?= /home/alex/t113/Tina-Linux/staging_dir/target

CC    := $(TOOLCHAIN)/$(CROSS)gcc
STRIP := $(TOOLCHAIN)/$(CROSS)strip

# adb 在 Windows 侧（D:\Linux\adb_fastboot）；WSL 无法直接执行 Windows exe，
# 所以 deploy 目标要在有 adb 的环境（Git Bash / Windows 侧 make）里跑。
# 用法：ADB=/d/Linux/adb_fastboot/adb make deploy
ADB ?= adb

# ---------------------------------------------------------------------------
# 编译选项
# ---------------------------------------------------------------------------

# -MMD -MP：生成头文件依赖，改 src/cpanel.h（保留的公共头文件名）能正确触发重编。
DEPFLAGS := -MMD -MP

CFLAGS  := -Os -Wall -Wextra -std=gnu11 -D_GNU_SOURCE -static \
           -Isrc -Ibuild

LDFLAGS := -static

# ---------------------------------------------------------------------------
# 目录
# ---------------------------------------------------------------------------

BUILDDIR := build
RELDIR   := release

# ---------------------------------------------------------------------------
# 目标与源文件
# ---------------------------------------------------------------------------

TARGET := $(RELDIR)/webpanel

SRCS := src/main.c src/http.c src/util.c src/sha256.c src/auth.c \
        src/handlers.c src/ops.c src/mdns.c src/led.c

OBJS := $(patsubst src/%.c,$(BUILDDIR)/%.o,$(SRCS))
DEPS := $(OBJS:.o=.d)

# index.html 编成 C 数组（Go embed 的等价物），生成到 build/
GEN_RAW  := $(BUILDDIR)/index_html_raw.h
GEN_SRC  := $(BUILDDIR)/index_html_def.c
GEN_OBJ  := $(BUILDDIR)/index_html_def.o
GEN_DEPS := $(GEN_OBJ:.o=.d)

ALL_OBJS := $(OBJS) $(GEN_OBJ)
ALL_DEPS := $(DEPS) $(GEN_DEPS)

.PHONY: all clean deploy check-env dirs

all: check-env $(TARGET)

# order-only 依赖：目录先建好，但目录时间戳变了不触发重编
$(BUILDDIR) $(RELDIR):
	@mkdir -p $@

# 阻止 make 把 .o 当中间文件删掉（否则增量编译失效，build/ 里只剩 .d）
.SECONDARY: $(ALL_OBJS)

# 主程序
$(TARGET): $(ALL_OBJS) | $(RELDIR)
	$(CC) $(CFLAGS) -o $@ $(ALL_OBJS) $(LDFLAGS)
	@$(STRIP) $@ 2>/dev/null || true
	@printf -- '--- built ---\n'
	@file $@
	@ls -lh $@ | awk '{print "    size:", $$5}'

# 源码 -> 对象文件（镜像到 build/）
$(BUILDDIR)/%.o: src/%.c | $(BUILDDIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c -o $@ $<

# index.html -> C 数组头文件（xxd -i），再生成定义文件
$(GEN_RAW): web/index.html | $(BUILDDIR)
	xxd -i $< > $@

$(GEN_SRC): $(GEN_RAW)
	sed -e 's/web_index_html_len/index_html_len/g' \
	    -e 's/web_index_html/index_html/g' $< > $@

$(GEN_OBJ): $(GEN_SRC) | $(BUILDDIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c -o $@ $<

check-env:
	@test -x "$(CC)" || { \
	    echo "错误：找不到编译器 $(CC)"; \
	    echo "请用 make TC=<toolchain>/bin"; \
	    exit 1; }

deploy: $(TARGET)
	$(ADB) push $(TARGET) /opt/webpanel
	$(ADB) shell chmod +x /opt/webpanel
	@echo "已部署到板子 /opt/webpanel（重启 webpanel 生效）"

clean:
	rm -rf $(BUILDDIR) $(RELDIR)
	@echo "已清理 $(BUILDDIR)/ 和 $(RELDIR)/"

# 首次构建时 .d 还不存在，-include 静默忽略
-include $(ALL_DEPS)

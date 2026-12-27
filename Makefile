# 手机云编译版 Makefile：源码就放在仓库根目录，方便 GitHub 网页直接上传
# 触发方式：GitHub Actions 使用官方 devkitpro/devkitarm 容器

.SUFFIXES:

ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment. export DEVKITARM=<path to>devkitARM")
endif

include $(DEVKITARM)/3ds_rules

PORTLIBS    ?= $(DEVKITPRO)/portlibs/3ds

TARGET      := 3ds-ai-chat
BUILD       := build
INCLUDES    := .

APP_TITLE       := 3DS AI Chat
APP_DESCRIPTION := Chat with an AI on your 3DS
APP_AUTHOR      := Yuanbao

ARCH    := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
CFLAGS  := -g -Wall -O2 -mword-relocations -fomit-frame-pointer -ffast-math $(ARCH)
CFLAGS  += -DARM11 -D_3DS
CFLAGS  += -I$(CURDIR)/$(INCLUDES) -I$(PORTLIBS)/include

LDFLAGS := -specs=3dsx.specs -g $(ARCH) -L$(PORTLIBS)/lib
LIBS    := -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lcitro2d -lcitro3d -lctru -lm

CFILES := main.c
OFILES := $(BUILD)/main.o
DEPS   := $(OFILES:.o=.d)

.PHONY: all clean

all: $(TARGET).3dsx

$(TARGET).3dsx: $(TARGET).elf $(TARGET).smdh
	3dsxtool $< $@ --smdh=$(TARGET).smdh

$(TARGET).smdh:
	smdhtool --create "$(APP_TITLE)" "$(APP_DESCRIPTION)" "$(APP_AUTHOR)" $@

$(TARGET).elf: $(OFILES)
	$(CC) $(LDFLAGS) $^ $(LIBS) -o $@

$(BUILD)/%.o: %.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

-include $(DEPS)

clean:
	rm -rf $(BUILD) $(TARGET).3dsx $(TARGET).smdh $(TARGET).elf

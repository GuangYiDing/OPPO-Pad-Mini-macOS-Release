# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build OPDAudioX.driver (CoreAudio AudioServerPlugIn), opd-audioxd (daemon),
# opd-audiox-cli (WAV test tool), and opd-audiox-ctl (device/scene controller).

CC      ?= clang
CFLAGS  ?= -O2 -Wall -Wextra -Werror -arch arm64
BUILD   ?= build

CORE_SRCS = audiox_elf_loader.c audiox_bionic_shim.c audiox_engine.c

.PHONY: all clean

all: $(BUILD)/OPDAudioX.driver/Contents/MacOS/OPDAudioX $(BUILD)/opd-audioxd $(BUILD)/opd-audiox-cli $(BUILD)/opd-audiox-ctl

$(BUILD)/OPDAudioX.driver/Contents/MacOS/OPDAudioX: audiox_hal_plugin.c audiox_shm.h Info.plist
	@mkdir -p $(BUILD)/OPDAudioX.driver/Contents/MacOS
	cp Info.plist $(BUILD)/OPDAudioX.driver/Contents/Info.plist
	$(CC) $(CFLAGS) -bundle audiox_hal_plugin.c \
		-framework CoreFoundation -framework CoreAudio -lm -lpthread \
		-o $@
	codesign -f -s - $(BUILD)/OPDAudioX.driver

$(BUILD)/opd-audioxd: opd_audioxd.c $(CORE_SRCS) audiox_shm.h audiox_engine.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) opd_audioxd.c $(CORE_SRCS) \
		-framework CoreFoundation -framework CoreAudio -framework AudioToolbox -lm -lpthread \
		-o $@
	codesign -f -s - $@

$(BUILD)/opd-audiox-cli: opd_audiox_cli.c $(CORE_SRCS) audiox_engine.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) opd_audiox_cli.c $(CORE_SRCS) -lm -lpthread -o $@
	codesign -f -s - $@

$(BUILD)/opd-audiox-ctl: opd_audiox_ctl.c audiox_shm.h audiox_engine.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) opd_audiox_ctl.c -framework CoreFoundation -framework CoreAudio -o $@
	codesign -f -s - $@

clean:
	rm -rf $(BUILD)

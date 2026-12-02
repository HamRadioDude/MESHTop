# MESHtop for Linux (Raspberry Pi 3/4/5, or any Linux computer with a screen).
# From the project root:   make -C linux -j4      then   ./linux/build/meshtop
# Needs: g++ (C++20), libsdl2-dev, libcurl4-openssl-dev, and LVGL + ArduinoJson as PlatformIO fetches
# them for the panel build (.pio/libdeps/crowpanel7). Reuses src/core, src/ui, src/app, src/main.cpp,
# src/device/store.cpp and src/device/web.cpp unchanged; only the files in this folder are Linux's own.
ROOT := ..
LIBS := $(ROOT)/.pio/libdeps/crowpanel7
LVGL := $(LIBS)/lvgl
AJSON := $(LIBS)/ArduinoJson/src
BUILD := build
# The first SCOPETHING_VERSION is the CrowPanel 7"'s; the ESP32-P4 builds further down have their own.
VERSION := $(shell sed -n 's/.*-DSCOPETHING_VERSION=\\"\([^\\]*\)\\".*/\1/p' $(ROOT)/platformio.ini | head -n 1)

CFLAGS := -O2 -g -DLV_CONF_INCLUDE_SIMPLE -I$(ROOT)/include -I$(LVGL)
# _FILE_OFFSET_BITS=64: map packs can be bigger than 2 GB, which 32-bit Pi OS can't seek past without
# it (64-bit systems already can; there it changes nothing).
CXXFLAGS := $(CFLAGS) -std=c++20 -D_FILE_OFFSET_BITS=64 -DMESHTOP_LINUX -DSCOPETHING_VERSION=\"$(VERSION)\" -Icompat -I. -I$(ROOT)/src -I$(AJSON) \
            $(shell pkg-config --cflags sdl2 libcurl)
LDLIBS := $(shell pkg-config --libs sdl2 libcurl) -lpthread -lm

# LVGL is built once into a library (it only rebuilds when lv_conf.h changes); the app objects rebuild
# when any header changes, which is crude but keeps this Makefile short.
LV_SRC := $(shell find $(LVGL)/src -name '*.c')
LV_OBJ := $(patsubst $(LVGL)/%.c,$(BUILD)/lvgl/%.o,$(LV_SRC))

SHARED := $(ROOT)/src/main.cpp $(ROOT)/src/device/store.cpp $(ROOT)/src/device/web.cpp \
          $(ROOT)/src/core/model.cpp $(ROOT)/src/core/companion.cpp $(ROOT)/src/core/tiles.cpp \
          $(ROOT)/src/ui/ui.cpp $(ROOT)/src/ui/ui_map.cpp $(ROOT)/src/ui/ui_radio.cpp $(ROOT)/src/ui/emoji_font.cpp \
          $(ROOT)/src/app/demo.cpp $(ROOT)/src/app/radio_bridge.cpp $(ROOT)/sim/extmem_host.cpp
# C files from src/ (the colour emoji pictures, 3.1.32)
SHARED_C := $(ROOT)/src/ui/emoji_data.c
OWN := main_linux.cpp board_linux.cpp net_linux.cpp ble_linux.cpp compat/preferences.cpp compat/webserver.cpp
APP_OBJ := $(patsubst %.cpp,$(BUILD)/shared/%.o,$(notdir $(SHARED))) $(patsubst %.c,$(BUILD)/shared/%.o,$(notdir $(SHARED_C))) $(patsubst %.cpp,$(BUILD)/own/%.o,$(OWN))
HDRS := $(wildcard $(ROOT)/src/*/*.h) $(wildcard *.h) $(wildcard compat/*.h)

all: $(BUILD)/meshtop

ifeq ($(VERSION),)
$(error couldn't read SCOPETHING_VERSION from platformio.ini)
endif
ifeq ($(wildcard $(LVGL)/lvgl.h),)
$(error LVGL not found in $(LVGL): run "pio pkg install -e crowpanel7" (or a panel build) once first)
endif

$(BUILD)/lvgl/%.o: $(LVGL)/%.c $(ROOT)/include/lv_conf.h
	@mkdir -p $(dir $@)
	@$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/liblvgl.a: $(LV_OBJ)
	@ar rcs $@ $^

vpath %.cpp $(ROOT)/src $(ROOT)/src/device $(ROOT)/src/core $(ROOT)/src/ui $(ROOT)/src/app $(ROOT)/sim
$(BUILD)/shared/%.o: %.cpp $(HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

vpath %.c $(ROOT)/src/ui
$(BUILD)/shared/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# Linux's own files get full warnings; the shared files build with the panel's flags, as upstream has them.
$(BUILD)/own/%.o: %.cpp $(HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -Wall -Wextra -c $< -o $@

$(BUILD)/meshtop: $(APP_OBJ) $(BUILD)/liblvgl.a
	$(CXX) -o $@ $(APP_OBJ) $(BUILD)/liblvgl.a $(LDLIBS)

clean:
	rm -rf $(BUILD)

.PHONY: all clean

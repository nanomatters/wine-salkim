# Standalone native Linux tests; not part of Wine's Windows test suite.
CC ?= cc
BUILD_DIR ?= build
CPPFLAGS += -D_GNU_SOURCE -D__WINESRC__ -I../../../include
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Werror -UNDEBUG

.PHONY: all check reader-check monitor-check keyboard-check presentation-check timing-check dmabuf-import-check managed-shm-check output-hdr-check
all: $(BUILD_DIR)/dmabuf

$(BUILD_DIR)/dmabuf: dmabuf.c.test ../dmabuf.h ../../../include/wine/hwnd_dmabuf.h ../../../include/wine/server_protocol.h
	mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -x c dmabuf.c.test -x none $(LDFLAGS) -o $@

check: $(BUILD_DIR)/dmabuf reader-check monitor-check keyboard-check presentation-check
	$(BUILD_DIR)/dmabuf

dmabuf-import-check:
	python3 dmabuf-import.py --build-dir $(BUILD_DIR)/import --cc '$(CC)' --cflags '$(CFLAGS)'

# Generated Vulkan and shader headers can live in the configured source or build tree.
WINE_OBJDIR ?= ../../..
WINE_SRCDIR ?= ../../..
output-hdr-check:
	mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(filter-out -Wextra,$(CFLAGS)) -DWINE_UNIX_LIB -DWINE_NO_DEBUG_MSGS \
	    -DWINE_NO_TRACE_MSGS -Wno-unused-but-set-variable -Wno-unused-const-variable \
	    -ffunction-sections -fdata-sections \
	    -I$(WINE_OBJDIR)/include -I$(WINE_SRCDIR)/include -I$(WINE_OBJDIR)/dlls/winewayland.drv \
	    $(shell pkg-config --cflags libdrm wayland-client) -x c output-hdr.c.test output-hdr-events.c.test \
	    ../generic_output_device.c -x none \
	    $(LDFLAGS) -Wl,--gc-sections,--wrap=opendir,--wrap=fopen,--wrap=fopen64,--wrap=open,--wrap=open64 \
	    -Wl,--wrap=wl_proxy_destroy -lwayland-client -lm -o $(BUILD_DIR)/output-hdr
	$(BUILD_DIR)/output-hdr

managed-shm-check:
	mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(filter-out -Wextra,$(CFLAGS)) -UNDEBUG -DWINE_UNIX_LIB -D_WIN32U_ \
	    -DWINE_NO_DEBUG_MSGS -DWINE_NO_TRACE_MSGS -ffunction-sections -fdata-sections \
	    -I$(WINE_OBJDIR)/include -I$(WINE_SRCDIR)/include \
	    -I$(WINE_OBJDIR)/dlls/win32u -I$(WINE_SRCDIR)/dlls/win32u \
	    -x c managed-shm.c.test -x none $(LDFLAGS) -Wl,--gc-sections -lvulkan -o $(BUILD_DIR)/managed-shm
	$(BUILD_DIR)/managed-shm $(SHM_TEST_ARGS)

reader-check:
	python3 reader-startup.py --build-dir $(BUILD_DIR)/reader --cc '$(CC)' \
	    --cflags '$(CFLAGS) -Wno-unused-parameter'

keyboard-check:
	python3 keyboard-default.py --build-dir $(BUILD_DIR)/keyboard --cc '$(CC)' \
	    --cflags '$(CFLAGS)'
	python3 keyboard-ime.py --build-dir $(BUILD_DIR)/keyboard-ime --cc '$(CC)' \
	    --cflags '$(CFLAGS)'

monitor-check:
	python3 monitor-layout.py --build-dir $(BUILD_DIR)/startup-layout --cc '$(CC)' \
	    --cflags '$(CFLAGS)'
	python3 display-cache.py --build-dir $(BUILD_DIR)/display-cache --cc '$(CC)' \
	    --cflags '$(CFLAGS) -Wno-unused-parameter'
	python3 display-publication.py --build-dir $(BUILD_DIR)/display-publication --cc '$(CC)' \
	    --cflags '$(CFLAGS) -Wno-unused-parameter'
	python3 display-notification.py --build-dir $(BUILD_DIR)/display-notification --cc '$(CC)' \
	    --cflags '$(CFLAGS)'
	python3 output-layout.py --build-dir $(BUILD_DIR)/output-layout --cc '$(CC)' \
	    --cflags '$(CFLAGS) -Wno-unused-parameter'
	python3 fullscreen-outputs.py --build-dir $(BUILD_DIR)/fullscreen --cc '$(CC)' \
	    --cflags '$(CFLAGS) -Wno-unused-parameter'
	python3 monitor-outputs.py --build-dir $(BUILD_DIR)/monitor --cc '$(CC)' \
	    --cflags '$(CFLAGS) -Wno-unused-parameter'

presentation-check: timing-check
	python3 presentation-feedback.py --build-dir $(BUILD_DIR)/presentation --cc '$(CC)' \
	    --cflags '$(CFLAGS)'

timing-check:
	python3 managed-present-timing.py --build-dir $(BUILD_DIR)/managed-timing --cc '$(CC)' \
	    --cflags '$(CFLAGS)'

# Exercise the driver's actual Wayland callbacks with generated protocol headers.
callback_tests := touch pointer cursor coords seat clipboard keymap text-input transfer
keymap-check: LDLIBS += -lxkbcommon
.PHONY: callback-check shape-check dmabuf-geometry-check $(addsuffix -check,$(callback_tests))
callback-check: $(addsuffix -check,$(callback_tests))
shape-check dmabuf-geometry-check $(addsuffix -check,$(callback_tests)): %-check:
	mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(filter-out -Wextra,$(CFLAGS)) -DWINE_UNIX_LIB -DWINE_NO_DEBUG_MSGS \
	    -DWINE_NO_TRACE_MSGS -Wno-unused-but-set-variable -Wno-unused-const-variable \
	    -ffunction-sections -fdata-sections -I$(WINE_OBJDIR)/include -I$(WINE_SRCDIR)/include \
	    -I$(WINE_OBJDIR)/dlls/winewayland.drv $(shell pkg-config --cflags libdrm wayland-client) \
	    -x c $*.c.test -x none $(LDFLAGS) -Wl,--gc-sections -lwayland-client -lm $(LDLIBS) -o $(BUILD_DIR)/$*
	$(BUILD_DIR)/$*

ROOT_DIR ?= $(abspath ..)
include $(ROOT_DIR)/mk/toolchain.mk

VERSION := $(shell cat VERSION)
PKGREL ?= 1
OUT := $(BIN_DIR)/video-backend
OBJ := $(OUT)/obj
LIB_DIR := $(BIN_DIR)/lib
LIBPUREC := $(LIB_DIR)/libpurec.a
CRT0 := $(LIB_DIR)/crt0.o
LINKER_SCRIPT := $(PUREC_ROOT)/linker-userspace.ld

CFLAGS := $(CPPFLAGS) -I$(LIBC_DIR)/include/hosted -I$(CURDIR)/include $(USER_CFLAGS) -O2 -Wall -Wextra $(DEPFLAGS)

PROGRAMS := $(OUT)/videod
LIBVB := $(OUT)/libvb.a

WAYLAND_STAGE := $(BIN_DIR)/wayland-stage/usr
COMPOSITOR := $(OUT)/videod
PROTOCOLS := xdg-shell xdg-decoration-unstable-v1 purec-shell-v1
GEN := $(OBJ)/protocol
SERVER_HEADERS := $(PROTOCOLS:%=$(GEN)/%-server-protocol.h)
CLIENT_HEADERS := $(PROTOCOLS:%=$(GEN)/%-client-protocol.h)
PROTOCOL_OBJECTS := $(PROTOCOLS:%=$(GEN)/%-protocol.o)
COMPOSITOR_OBJECTS := $(addprefix $(OBJ)/compositor/,data.o desktop.o main.o output.o reaper.o seat.o shell.o surface.o)
CFLAGS += -I$(WAYLAND_STAGE)/include -I$(GEN) -DVIDEOD_VERSION='"$(VERSION)"' $(EXTRA_CFLAGS)
WAYLAND_SERVER := $(WAYLAND_STAGE)/lib/libwayland-server.a $(WAYLAND_STAGE)/lib/libffi.a
WAYLAND_CLIENT := $(WAYLAND_STAGE)/lib/libwayland-client.a $(WAYLAND_STAGE)/lib/libffi.a
LIBGCC := $(shell $(CC) -print-libgcc-file-name)
LIBM := $(LIB_DIR)/libm.a

.PHONY: all clean package demo
LIBVB_VERSION := 1.4.0
SOMAJOR := $(firstword $(subst ., ,$(LIBVB_VERSION)))
LIBVB_SO_REAL := $(OUT)/libvb.so.$(LIBVB_VERSION)
LIBVB_SO_NAME := $(OUT)/libvb.so.$(SOMAJOR)
LIBVB_SO := $(OUT)/libvb.so

all: $(PROGRAMS) $(LIBVB) $(LIBVB_SO)

$(OBJ)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

VB_PROTOCOL_OBJECTS := $(GEN)/xdg-shell-protocol.o $(GEN)/purec-shell-v1-protocol.o

$(LIBVB): $(OBJ)/client/vb.o $(VB_PROTOCOL_OBJECTS) $(WAYLAND_CLIENT)
	@mkdir -p $(@D)
	rm -f $@
	printf 'create $@\naddmod $(OBJ)/client/vb.o\naddmod $(GEN)/xdg-shell-protocol.o\naddmod $(GEN)/purec-shell-v1-protocol.o\naddlib $(WAYLAND_STAGE)/lib/libwayland-client.a\naddlib $(WAYLAND_STAGE)/lib/libffi.a\nsave\nend\n' | $(AR) -M

$(OBJ)/client/vb-pic.o: client/vb.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(DYN_CFLAGS) -c $< -o $@

$(GEN)/%-protocol-pic.o: $(GEN)/%-protocol.c
	$(CC) $(CFLAGS) $(DYN_CFLAGS) -c $< -o $@

$(LIBVB_SO_REAL): $(OBJ)/client/vb-pic.o $(VB_PROTOCOL_OBJECTS:%.o=%-pic.o) $(WAYLAND_CLIENT) client/vb.map $(LIB_DIR)/libpurec.so
	@mkdir -p $(@D)
	$(LD) $(SHLIB_LDFLAGS) $(call SHLIB_SONAME,libvb.so.$(SOMAJOR)) --version-script=client/vb.map -L$(LIB_DIR) -o $@ \
		$(filter %.o,$^) $(WAYLAND_CLIENT) $(DYN_LIBPUREC) $(LIBGCC)

$(LIBVB_SO_NAME): $(LIBVB_SO_REAL)
	ln -sf $(notdir $<) $@

$(LIBVB_SO): $(LIBVB_SO_NAME)
	ln -sf $(notdir $<) $@

$(LIB_DIR)/libpurec.so:
	$(MAKE) -C $(LIBC_DIR)

demo: $(OUT)/wl-demo

$(GEN)/%-server-protocol.h: protocol/%.xml
	@mkdir -p $(@D)
	wayland-scanner server-header $< $@

$(GEN)/%-client-protocol.h: protocol/%.xml
	@mkdir -p $(@D)
	wayland-scanner client-header $< $@

$(GEN)/%-protocol.c: protocol/%.xml
	@mkdir -p $(@D)
	wayland-scanner private-code $< $@

$(GEN)/%-protocol.o: $(GEN)/%-protocol.c
	$(CC) $(CFLAGS) -c $< -o $@

$(COMPOSITOR_OBJECTS): $(SERVER_HEADERS)
$(OBJ)/compositor/seat.o: compositor/keymap.xkb
$(OBJ)/demo/wl-demo.o $(OBJ)/client/vb.o $(OBJ)/client/vb-pic.o: $(CLIENT_HEADERS)

$(COMPOSITOR): $(COMPOSITOR_OBJECTS) $(PROTOCOL_OBJECTS) $(WAYLAND_SERVER) $(CRT0) $(LIBPUREC) $(LINKER_SCRIPT)
	$(LD) -T $(LINKER_SCRIPT) -o $@ $(CRT0) $(COMPOSITOR_OBJECTS) $(PROTOCOL_OBJECTS) \
		--start-group $(WAYLAND_SERVER) $(LIBPUREC) $(LIBM) $(LIBGCC) --end-group

$(OUT)/wl-demo: $(OBJ)/demo/wl-demo.o $(PROTOCOL_OBJECTS) $(WAYLAND_CLIENT) $(CRT0) $(LIBPUREC) $(LINKER_SCRIPT)
	$(LD) -T $(LINKER_SCRIPT) -o $@ $(CRT0) $(OBJ)/demo/wl-demo.o $(PROTOCOL_OBJECTS) \
		--start-group $(WAYLAND_CLIENT) $(LIBPUREC) $(LIBM) $(LIBGCC) --end-group

$(CRT0) $(LIBPUREC):
	$(MAKE) -C $(LIBC_DIR)

PKG_FILE := $(OUT)/video-backend-$(VERSION)-$(PKGREL)-x86_64.pkg.tar.gz
SIGN_KEY ?= $(HOME)/.config/purec-pkg/signing.pem

package: all
	rm -f $(OUT)/video-backend-*.pkg.tar.gz*
	python3 $(PUREC_ROOT)/mk/pkg/mkpkg.py --name video-backend --version $(VERSION)-$(PKGREL) \
		--desc "Display server (videod) and its client library" -o $(OUT) --depend "libc" \
		--file usr/bin/videod=$(OUT)/videod \
		--file usr/lib/libvb.a=$(LIBVB) \
		--file usr/lib/libvb.so.$(LIBVB_VERSION)=$(LIBVB_SO_REAL) \
		--link usr/lib/libvb.so.$(SOMAJOR)=libvb.so.$(LIBVB_VERSION) \
		--link usr/lib/libvb.so=libvb.so.$(SOMAJOR) \
		--file usr/include/vb.h=$(CURDIR)/include/vb.h \
		--file usr/include/vb_proto.h=$(CURDIR)/include/vb_proto.h \
		--file usr/lib/init/system/videod.service=$(CURDIR)/units/videod.service \
		--file usr/lib/init/system/graphical.target.wants/videod.service=$(CURDIR)/units/videod.service
	if [ -f "$(SIGN_KEY)" ]; then python3 $(PUREC_ROOT)/mk/pkg/pkgsign.py sign $(SIGN_KEY) $(PKG_FILE) $(PKG_FILE).sig; fi
	@ls -l $(OUT)/video-backend-*

clean:
	rm -rf $(OUT)

-include $(shell find $(OBJ) -name '*.d' 2>/dev/null)

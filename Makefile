# racer-usb-display: Linux driver for RACERTECH "USB DISP" screens (34c7:2114)
#   make            build build/racerd
#   make test       encoder self-checks (C + Python, decodes tiles with libjpeg's djpeg)
#   make deb        build build/racer-usb-display_<version>_amd64.deb
#   sudo make install / uninstall   install without packaging (prefix /usr/local)

VERSION  := 1.3.0
CC       ?= gcc
CFLAGS   ?= -O2 -g -Wall -Wextra
LDLIBS   := -ljpeg -lusb-1.0 -levdi -lpthread -lm
PREFIX   ?= /usr/local
BUILD    := build
ARCH     := $(shell dpkg --print-architecture 2>/dev/null || echo amd64)
DEB      := $(BUILD)/racer-usb-display_$(VERSION)_$(ARCH).deb

EXT := racer-brightness@racer-usb-display
SRC := src/racerd.c src/racer_enc.c
HDR := src/racer_enc.h

all: $(BUILD)/racerd $(BUILD)/racerctl

$(BUILD):
	mkdir -p $@

$(BUILD)/racerd: $(SRC) $(HDR) Makefile | $(BUILD)
	$(CC) $(CFLAGS) -DRACERD_VERSION='"$(VERSION)"' $(SRC) $(LDLIBS) -o $@

$(BUILD)/racerctl: src/racerctl.c Makefile | $(BUILD)
	$(CC) $(CFLAGS) src/racerctl.c -o $@

$(BUILD)/racer_enc_test: src/racer_enc.c $(HDR) | $(BUILD)
	$(CC) $(CFLAGS) -DRACER_ENC_TEST src/racer_enc.c -ljpeg -lpthread -o $@

test: $(BUILD)/racer_enc_test
	$(BUILD)/racer_enc_test $(BUILD)/bars_c.bin $(BUILD)/bars_tint.bin
	python3 tests/test_racer_encoder.py

# Files as they land on the system: $(1) = staging root, $(2) = prefix, $(3) = dir for the
# systemd unit, udev rule and modules-load file (/usr/lib for the package, /etc for make install).
define stage
	install -Dm755 $(BUILD)/racerd             $(1)$(2)/bin/racerd
	install -Dm755 $(BUILD)/racerctl           $(1)$(2)/bin/racerctl
	install -Dm644 data/racerd.service         $(1)$(3)/systemd/system/racerd.service
	install -Dm755 data/racerd-nightlight      $(1)$(2)/libexec/racerd-nightlight
	install -Dm644 data/racerd-nightlight.service $(1)$(3)/systemd/user/racerd-nightlight.service
	install -Dm644 data/70-racer-usb-display.rules $(1)$(3)/udev/rules.d/70-racer-usb-display.rules
	install -Dm644 data/evdi-modules-load.conf $(1)$(3)/modules-load.d/racer-usb-display.conf
	install -Dm644 data/racerd.conf            $(1)/etc/racerd.conf
	install -Dm644 docs/PROTOCOL.md            $(1)$(2)/share/doc/racer-usb-display/PROTOCOL.md
	install -Dm644 README.md                   $(1)$(2)/share/doc/racer-usb-display/README.md
	install -Dm644 LICENSE                     $(1)$(2)/share/doc/racer-usb-display/copyright
	install -Dm644 -t $(1)$(2)/share/gnome-shell/extensions/$(EXT) data/gnome-extension/$(EXT)/extension.js \
	    data/gnome-extension/$(EXT)/metadata.json
	sed -i 's|/usr/bin/racerd|$(2)/bin/racerd|' $(1)$(3)/systemd/system/racerd.service
	sed -i 's|/usr/libexec/racerd-nightlight|$(2)/libexec/racerd-nightlight|' $(1)$(3)/systemd/user/racerd-nightlight.service
endef

install: $(BUILD)/racerd $(BUILD)/racerctl
	$(call stage,$(DESTDIR),$(PREFIX),/etc)
	systemctl daemon-reload && udevadm control --reload && systemctl enable --now racerd
	systemctl --global enable racerd-nightlight.service

uninstall:
	-systemctl disable --now racerd
	-systemctl --global disable racerd-nightlight.service
	rm -f $(PREFIX)/bin/racerd $(PREFIX)/bin/racerctl /etc/systemd/system/racerd.service /etc/udev/rules.d/70-racer-usb-display.rules \
	      /etc/modules-load.d/racer-usb-display.conf $(PREFIX)/libexec/racerd-nightlight \
	      /etc/systemd/user/racerd-nightlight.service
	rm -rf $(PREFIX)/share/doc/racer-usb-display $(PREFIX)/share/gnome-shell/extensions/$(EXT)
	systemctl daemon-reload && udevadm control --reload

deb: $(BUILD)/racerd $(BUILD)/racerctl
	rm -rf $(BUILD)/pkg
	$(call stage,$(BUILD)/pkg,/usr,/usr/lib)
	strip --strip-unneeded $(BUILD)/pkg/usr/bin/racerd $(BUILD)/pkg/usr/bin/racerctl
	install -d $(BUILD)/pkg/DEBIAN
	sed -e 's/@VERSION@/$(VERSION)/' -e 's/@ARCH@/$(ARCH)/' \
	    -e "s/@SIZE@/$$(du -sk $(BUILD)/pkg | cut -f1)/" packaging/control > $(BUILD)/pkg/DEBIAN/control
	install -m644 packaging/conffiles $(BUILD)/pkg/DEBIAN/conffiles
	install -m755 packaging/postinst packaging/prerm packaging/postrm $(BUILD)/pkg/DEBIAN/
	dpkg-deb --root-owner-group --build $(BUILD)/pkg $(DEB)
	@echo "built $(DEB)"

clean:
	rm -rf $(BUILD) tools/__pycache__ tests/__pycache__ tools/colourbars_1920x1080.bin

.PHONY: all test install uninstall deb clean

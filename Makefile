# NX-Realtek: top-level build (pure RTL8152B 0BDA:8152 CDC-ECM sysmodule)

TID           := 4200000000000E7C
VERSION       := 0.1.0
SYSMODULE_NSP := sysmodule/out/nintendo_nx_arm64_armv8a/release/sysmodule.nsp

.PHONY: all sysmodule dist clean

all: sysmodule

sysmodule:
	$(MAKE) -C sysmodule

dist: sysmodule
	rm -rf dist nx-realtek-$(VERSION).zip
	mkdir -p dist/atmosphere/contents/$(TID)/flags
	cp $(SYSMODULE_NSP) dist/atmosphere/contents/$(TID)/exefs.nsp
	touch dist/atmosphere/contents/$(TID)/flags/boot2.flag
	printf 'usb:hs\n' > dist/atmosphere/contents/$(TID)/mitm.lst
	cp sysmodule/toolbox.json dist/atmosphere/contents/$(TID)/toolbox.json
	cd dist && zip -r ../nx-realtek-$(VERSION).zip .

clean:
	$(MAKE) -C sysmodule clean
	rm -rf dist nx-realtek-*.zip

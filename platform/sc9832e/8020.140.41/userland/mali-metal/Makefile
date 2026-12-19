# SPDX-License-Identifier: MIT
SHELL := /bin/bash
.SHELLFLAGS := -eu -o pipefail -c
.SILENT:
.DELETE_ON_ERROR:
.DEFAULT_GOAL := all
ROOT := $(abspath ../../../../..)
HOST := $(shell uname -s)-$(shell uname -m)
MESA_SOURCE ?= $(abspath $(OUT)/../mesa)
XNU_SOURCE ?=
OUT ?= $(ROOT)/out/host/$(HOST)/mali-metal
VENV ?= $(ROOT)/out/host/$(HOST)/gpu-venv
JOBS ?= 4
SDK ?= watchos
ARCH ?= armv7k
DEPLOYMENT_TARGET ?= 8.0
HEADER_SDK ?= iphoneos
FRAMEWORKS ?=
CACHE ?=
TRUSTCACHE ?=
LAUNCHD_PLIST ?=
JETSAM_PLIST ?=
JETSAM_MEMORY_LIMIT_MB ?= 256
PRELINK := $(ROOT)/out/host/$(HOST)/xnu_prelink
MESON_CROSS :=
PLUGIN_TARGET :=
ifeq ($(shell uname -s),Darwin)
MESON_CROSS := --cross-file=$(OUT)/watchos.cross -Dpanfrost-iokit-headers=$(XNU_SOURCE)/iokit
ifneq ($(FRAMEWORKS),)
MESON_CROSS += -Dmetal-sdk-headers=$(OUT)/headers -Dmetal-runtime-frameworks=$(OUT)/stubs/System/Library/Frameworks
PLUGIN_TARGET := src/gallium/targets/mali-metal/MaliMetal.so
GPU_COMMAND := src/gallium/targets/mali-metal/air2nir-gpu
endif
endif

.PHONY: all configure cache-stubs package stage image-stage
stage: all
	test -n "$(PLUGIN_TARGET)" && test -n "$(TRUSTCACHE)" && test -r "$(TRUSTCACHE)"
	test -n "$(LAUNCHD_PLIST)" && test -r "$(LAUNCHD_PLIST)"
	codesign --force --sign - --digest-algorithm=sha1,sha256 "$(OUT)/MaliMetal.bundle" >&2
	codesign --force --sign - --digest-algorithm=sha1,sha256 "$(OUT)/air2nir-gpu" >&2
	codesign --verify --strict "$(OUT)/MaliMetal.bundle" >&2
	codesign --verify --strict "$(OUT)/air2nir-gpu" >&2
	arguments=(); \
	for binary in "$(OUT)/MaliMetal.bundle/MaliMetal" "$(OUT)/air2nir-gpu"; do \
		signature=$$(codesign -d --verbose=4 "$$binary" 2>&1); \
		while read -r type hash; do \
			case $$type in sha1) type=1;; sha256) type=2;; sha256-truncated) type=3;; sha384) type=4;; *) printf 'Unsupported CodeDirectory hash type: %s\n' "$$type" >&2; exit 1;; esac; \
			[[ $${#hash} == 40 ]] || { printf 'Missing CodeDirectory cdhash\n' >&2; exit 1; }; \
			arguments+=("$$hash" "$$type"); \
		done <<< "$$(sed -n 's/^CandidateCDHash \([^=]*\)=\(.*\)$$/\1 \2/p' <<< "$$signature")"; \
	done; \
	"$(PRELINK)" trustcache-add "$(TRUSTCACHE)" "$(OUT)/MaliMetal.trustcache" "$${arguments[@]}"
	mkdir -p "$(OUT)/root/System/Library/Extensions" "$(OUT)/root/System/Library/LaunchDaemons" "$(OUT)/root/usr/local/bin"
	ditto "$(OUT)/MaliMetal.bundle" "$(OUT)/root/System/Library/Extensions/MaliMetal.bundle"
	install -m 755 "$(OUT)/air2nir-gpu" "$(OUT)/root/usr/local/bin/air2nir-gpu"
	install -m 644 "$(CURDIR)/org.edk2sprd.panfrost-info.plist" "$(OUT)/root/System/Library/LaunchDaemons/org.edk2sprd.panfrost-info.plist"
	mkdir -p "$(OUT)/root/System/Library/xpc"
	python3 -c 'import pathlib, plistlib, sys; source, job, output = map(pathlib.Path, sys.argv[1:]); cache = plistlib.loads(source.read_bytes()); cache["LaunchDaemons"].pop("/Library/LaunchDaemons/" + job.name, None); cache["LaunchDaemons"]["/System/Library/LaunchDaemons/" + job.name] = plistlib.loads(job.read_bytes()); output.write_bytes(plistlib.dumps(cache, fmt=plistlib.FMT_BINARY, sort_keys=False))' "$(LAUNCHD_PLIST)" "$(CURDIR)/org.edk2sprd.panfrost-info.plist" "$(OUT)/root/System/Library/xpc/launchd.plist"

image-stage: stage
	tar --uid 0 --gid 0 --uname root --gname wheel -cf "$(OUT)/MaliMetal-stage.tar" -C "$(OUT)/root" \
		./System/Library/Extensions/MaliMetal.bundle ./usr/local/bin/air2nir-gpu \
		./System/Library/LaunchDaemons/org.edk2sprd.panfrost-info.plist

package: stage
	codesign --force --sign - --pagesize 4096 --digest-algorithm sha256 --identifier com.apple.xpc.launchd.cache --detached "$(OUT)/root/System/Library/xpc/launchd.plist.sig" "$(OUT)/root/System/Library/xpc/launchd.plist" >&2
	codesign --verify --strict --detached "$(OUT)/root/System/Library/xpc/launchd.plist.sig" "$(OUT)/root/System/Library/xpc/launchd.plist" >&2
	signature=$$(codesign -d --verbose=4 --detached "$(OUT)/root/System/Library/xpc/launchd.plist.sig" "$(OUT)/root/System/Library/xpc/launchd.plist" 2>&1); \
	hash=$$(sed -n 's/^CDHash=//p' <<< "$$signature"); \
	"$(PRELINK)" trustcache-add "$(OUT)/MaliMetal.trustcache" "$(OUT)/MaliMetal.trustcache" "$$hash" 2
	if [[ -n "$(JETSAM_PLIST)" ]]; then \
		python3 -c 'import pathlib, plistlib, sys; source, output, limit = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), int(sys.argv[3]); data = plistlib.loads(source.read_bytes()); limits = {key: limit for key in ("ActiveSoftMemoryLimit", "ActiveHardMemoryLimit", "InactiveSoftMemoryLimit", "InactiveHardMemoryLimit")}; exec("for config in data[\"Version4\"].values():\n    if \"Default\" not in config: continue\n    config.setdefault(\"Override\", {}).setdefault(\"Global\", {}).update(limits)\n"); output.write_bytes(plistlib.dumps(data, fmt=plistlib.FMT_BINARY, sort_keys=False))' "$(JETSAM_PLIST)" "$(OUT)/root/System/Library/LaunchDaemons/$(notdir $(JETSAM_PLIST))" "$(JETSAM_MEMORY_LIMIT_MB)"; \
	fi
	tar --uid 0 --gid 0 --uname root --gname wheel -cf "$(OUT)/MaliMetal-root.tar" -C "$(OUT)/root" \
		./System/Library/Extensions/MaliMetal.bundle ./usr/local/bin/air2nir-gpu \
		./System/Library/LaunchDaemons/org.edk2sprd.panfrost-info.plist \
		./System/Library/xpc/launchd.plist ./System/Library/xpc/launchd.plist.sig \
		$(if $(JETSAM_PLIST),./System/Library/LaunchDaemons/$(notdir $(JETSAM_PLIST)))

all: configure
	PATH="$(VENV)/bin:$$PATH" env -u CPATH -u C_INCLUDE_PATH -u CPLUS_INCLUDE_PATH -u OBJC_INCLUDE_PATH "$(VENV)/bin/ninja" -j"$(JOBS)" -C "$(OUT)/build" \
		src/gallium/targets/mali-metal/libmali-metal-gallium.a \
		src/panfrost/midgard/libpanfrost_midgard.a src/gallium/drivers/panfrost/libpanfrost.a \
		$(if $(MESON_CROSS),src/gallium/targets/mali-metal/libmali-metal-transport.a) $(PLUGIN_TARGET) $(GPU_COMMAND) >&2
	if [[ -n "$(PLUGIN_TARGET)" ]]; then \
		mkdir -p "$(OUT)/MaliMetal.bundle"; \
		cp "$(OUT)/build/$(PLUGIN_TARGET)" "$(OUT)/MaliMetal.bundle/MaliMetal"; \
		cp "$(CURDIR)/Info.plist" "$(OUT)/MaliMetal.bundle/Info.plist"; \
		cp "$(OUT)/build/$(GPU_COMMAND)" "$(OUT)/air2nir-gpu"; \
	fi

$(VENV)/requirements.stamp: ../air2nir/requirements.txt
	$(MAKE) --no-print-directory -C ../air2nir prepare "VENV=$(VENV)" "MESA_SOURCE=$(MESA_SOURCE)"

$(OUT)/watchos.cross: Makefile
	mkdir -p "$(OUT)"
	sdk_path=$$(xcrun --sdk "$(SDK)" --show-sdk-path); \
	printf "[binaries]\nc = ['xcrun', '--sdk', '$(SDK)', 'clang']\ncpp = ['xcrun', '--sdk', '$(SDK)', 'clang++']\nobjc = ['xcrun', '--sdk', '$(SDK)', 'clang']\nar = ['xcrun', 'ar']\nstrip = ['xcrun', 'strip']\npkg-config = '/usr/bin/false'\n[host_machine]\nsystem = 'darwin'\ncpu_family = 'arm'\ncpu = '$(ARCH)'\nendian = 'little'\n[properties]\nneeds_exe_wrapper = true\n[built-in options]\nc_args = ['-target', '$(ARCH)-apple-watchos$(DEPLOYMENT_TARGET)', '-isysroot', '%s']\ncpp_args = ['-target', '$(ARCH)-apple-watchos$(DEPLOYMENT_TARGET)', '-isysroot', '%s']\nobjc_args = ['-target', '$(ARCH)-apple-watchos$(DEPLOYMENT_TARGET)', '-isysroot', '%s']\nc_link_args = ['-target', '$(ARCH)-apple-watchos$(DEPLOYMENT_TARGET)', '-isysroot', '%s']\ncpp_link_args = ['-target', '$(ARCH)-apple-watchos$(DEPLOYMENT_TARGET)', '-isysroot', '%s']\n" "$$sdk_path" "$$sdk_path" "$$sdk_path" "$$sdk_path" "$$sdk_path" > "$@"

$(OUT)/headers/.prepared:
	mkdir -p "$(OUT)/headers"
	sdk_path=$$(xcrun --sdk "$(HEADER_SDK)" --show-sdk-path); \
	for framework in Metal IOSurface; do \
		ln -s "$$sdk_path/System/Library/Frameworks/$$framework.framework/Headers" "$(OUT)/headers/$$framework"; \
	done
	touch "$@"

cache-stubs:
	test -n "$(CACHE)" && test -r "$(CACHE)"
	$(MAKE) --no-print-directory -C "$(ROOT)/tools" "OUT=$(patsubst %/,%,$(dir $(PRELINK)))" >&2
	"$(PRELINK)" cache-stubs "$(CACHE)" "$(abspath $(FRAMEWORKS)/../../..)" "$(OUT)/stubs" \
		/System/Library/Frameworks/Foundation.framework/Foundation \
		/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation \
		/System/Library/Frameworks/Metal.framework/Metal \
		/System/Library/Frameworks/IOSurface.framework/IOSurface \
		/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit
	if [[ ! -L "$(OUT)/stubs/System/Library/Frameworks/IOKit.framework/IOKit.tbd" ]]; then \
		ln -s Versions/A/IOKit.tbd "$(OUT)/stubs/System/Library/Frameworks/IOKit.framework/IOKit.tbd"; \
	fi
	test "$$(readlink "$(OUT)/stubs/System/Library/Frameworks/IOKit.framework/IOKit.tbd")" = Versions/A/IOKit.tbd

configure: $(VENV)/requirements.stamp Makefile meson.build $(MESA_SOURCE)/meson.build $(if $(MESON_CROSS),$(OUT)/watchos.cross) $(if $(PLUGIN_TARGET),$(OUT)/headers/.prepared cache-stubs)
	PATH="$(VENV)/bin:$$PATH" env -u CPATH -u C_INCLUDE_PATH -u CPLUS_INCLUDE_PATH -u OBJC_INCLUDE_PATH "$(VENV)/bin/meson" setup $(if $(wildcard $(OUT)/build/meson-private/coredata.dat),--reconfigure) "$(OUT)/build" "$(MESA_SOURCE)" $(MESON_CROSS) \
		--buildtype=release -Dplatforms= -Dgallium-drivers=panfrost -Dvulkan-drivers= \
		-Dglx=disabled -Degl=disabled -Dgbm=disabled -Dllvm=disabled \
		-Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dtools= \
		-Dbuild-tests=false -Dvideo-codecs= -Dglvnd=disabled -Dgallium-xa=disabled \
		-Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled >&2


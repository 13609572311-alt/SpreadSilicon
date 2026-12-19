# SPDX-License-Identifier: BSD-2-Clause-Patent
SHELL := /bin/bash
.SHELLFLAGS := -eu -o pipefail -c
.SILENT:
.DELETE_ON_ERROR:
ROOT := $(abspath ../../../../..)
OUT ?= $(ROOT)/out/host/$(shell uname -s)-$(shell uname -m)/usb-console
SDK ?= watchos
ARCH ?= armv7k
DEPLOYMENT_TARGET ?= 8.0
IOKIT_FRAMEWORKS ?= $(ROOT)/out/host/Darwin-x86_64/mali-metal/stubs/System/Library/Frameworks
TRUSTCACHE ?=
LAUNCHD_PLIST ?=
PRELINK := $(ROOT)/out/host/$(shell uname -s)-$(shell uname -m)/xnu_prelink

.PHONY: all package
all: $(OUT)/usb-console $(OUT)/usb-console-host

$(OUT)/usb-console.o: usb-console.c
	mkdir -p "$(OUT)"
	env -u CPATH -u C_INCLUDE_PATH -u CPLUS_INCLUDE_PATH -u OBJC_INCLUDE_PATH xcrun --sdk "$(SDK)" clang -target "$(ARCH)-apple-watchos$(DEPLOYMENT_TARGET)" -std=c11 -O2 -Wall -Wextra -Werror -c "$<" -o "$@" >&2

$(OUT)/usb-console: $(OUT)/usb-console.o
	xcrun --sdk "$(SDK)" clang -target "$(ARCH)-apple-watchos$(DEPLOYMENT_TARGET)" "$<" -F"$(IOKIT_FRAMEWORKS)" -framework IOKit -framework CoreFoundation -lproc -o "$@" >&2

$(OUT)/usb-console-host: usb-console.c
	mkdir -p "$(OUT)"
	xcrun --sdk macosx clang -std=c11 -O2 -Wall -Wextra -Werror "$<" -framework IOKit -framework CoreFoundation -lproc -o "$@" >&2

package: all
	test -n "$(TRUSTCACHE)" && test -r "$(TRUSTCACHE)"
	test -n "$(LAUNCHD_PLIST)" && test -r "$(LAUNCHD_PLIST)"
	codesign --force --sign - --digest-algorithm=sha1,sha256 "$(OUT)/usb-console" >&2
	codesign --verify --strict "$(OUT)/usb-console" >&2
	signature=$$(codesign -d --verbose=4 "$(OUT)/usb-console" 2>&1); \
	arguments=(); \
	while read -r type hash; do \
		case $$type in sha1) type=1;; sha256) type=2;; sha256-truncated) type=3;; sha384) type=4;; *) printf 'Unsupported CodeDirectory hash type\n' >&2; exit 1;; esac; \
		[[ $${#hash} == 40 ]] || { printf 'Missing CodeDirectory cdhash\n' >&2; exit 1; }; \
		arguments+=("$$hash" "$$type"); \
	done <<< "$$(sed -n 's/^CandidateCDHash \([^=]*\)=\(.*\)$$/\1 \2/p' <<< "$$signature")"; \
	"$(PRELINK)" trustcache-add "$(TRUSTCACHE)" "$(OUT)/usb-console.trustcache" "$${arguments[@]}"
	mkdir -p "$(OUT)/root/usr/local/bin" "$(OUT)/root/System/Library/LaunchDaemons"
	install -m 755 "$(OUT)/usb-console" "$(OUT)/root/usr/local/bin/usb-console"
	install -m 644 "$(CURDIR)/org.edk2sprd.usb-console.plist" "$(OUT)/root/System/Library/LaunchDaemons/org.edk2sprd.usb-console.plist"
	mkdir -p "$(OUT)/root/System/Library/xpc"
	python3 -c 'import pathlib, plistlib, sys; source, job, output = map(pathlib.Path, sys.argv[1:]); cache = plistlib.loads(source.read_bytes()); cache["LaunchDaemons"].pop("/Library/LaunchDaemons/" + job.name, None); cache["LaunchDaemons"]["/System/Library/LaunchDaemons/" + job.name] = plistlib.loads(job.read_bytes()); output.write_bytes(plistlib.dumps(cache, fmt=plistlib.FMT_BINARY, sort_keys=False))' "$(LAUNCHD_PLIST)" "$(CURDIR)/org.edk2sprd.usb-console.plist" "$(OUT)/root/System/Library/xpc/launchd.plist"
	codesign --force --sign - --pagesize 4096 --digest-algorithm sha256 --identifier com.apple.xpc.launchd.cache --detached "$(OUT)/root/System/Library/xpc/launchd.plist.sig" "$(OUT)/root/System/Library/xpc/launchd.plist" >&2
	codesign --verify --strict --detached "$(OUT)/root/System/Library/xpc/launchd.plist.sig" "$(OUT)/root/System/Library/xpc/launchd.plist" >&2
	signature=$$(codesign -d --verbose=4 --detached "$(OUT)/root/System/Library/xpc/launchd.plist.sig" "$(OUT)/root/System/Library/xpc/launchd.plist" 2>&1); \
	hash=$$(sed -n 's/^CDHash=//p' <<< "$$signature"); \
	"$(PRELINK)" trustcache-add "$(OUT)/usb-console.trustcache" "$(OUT)/usb-console.trustcache" "$$hash" 2
	tar --uid 0 --gid 0 --uname root --gname wheel -cf "$(OUT)/usb-console-root.tar" -C "$(OUT)/root" ./System ./usr

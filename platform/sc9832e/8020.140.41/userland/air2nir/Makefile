# SPDX-License-Identifier: MIT
SHELL := /bin/bash
.SHELLFLAGS := -eu -o pipefail -c
.SILENT:
.DELETE_ON_ERROR:
ROOT := $(abspath ../../../../..)
HOST := $(shell uname -s)-$(shell uname -m)
MESA_SOURCE ?= $(abspath $(OUT)/../mesa)
OUT ?= $(ROOT)/out/host/$(HOST)/air2nir
VENV ?= $(ROOT)/out/host/$(HOST)/gpu-venv
PYTHON ?= python3
JOBS ?= 4
MESON := $(VENV)/bin/meson
NINJA := $(VENV)/bin/ninja

.PHONY: all configure prepare
all: configure
	PATH="$(VENV)/bin:$$PATH" "$(NINJA)" -j"$(JOBS)" -C "$(OUT)/build" src/compiler/air/air2nir >&2

$(VENV)/requirements.stamp: requirements.txt
	$(PYTHON) -m venv "$(VENV)" >&2
	"$(VENV)/bin/python3" -m pip install --upgrade --only-binary=:all: pip==24.3.1 >&2
	"$(VENV)/bin/python3" -m pip install --only-binary=:all: --requirement "$(CURDIR)/requirements.txt" >&2
	touch "$@"

prepare: $(VENV)/requirements.stamp
	test -f "$(MESA_SOURCE)/meson.build"
	test "$(MESA_SOURCE)/src/compiler/air" -ef "$(CURDIR)"

configure: $(VENV)/requirements.stamp Makefile meson.build $(MESA_SOURCE)/meson.build
	PATH="$(VENV)/bin:$$PATH" "$(MESON)" setup $(if $(wildcard $(OUT)/build/meson-private/coredata.dat),--reconfigure) "$(OUT)/build" "$(MESA_SOURCE)" \
		--buildtype=release -Dplatforms= -Dgallium-drivers= -Dvulkan-drivers= \
		-Dglx=disabled -Degl=disabled -Dgbm=disabled -Dllvm=disabled \
		-Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dtools= \
		-Dbuild-tests=false -Dvideo-codecs= -Dglvnd=disabled \
		-Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled >&2


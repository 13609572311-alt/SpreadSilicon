# SPDX-License-Identifier: BSD-2-Clause-Patent
HOST := $(shell uname -s)-$(shell uname -m)
OUT ?= ../out/host/$(HOST)
CC ?= cc
SOURCES := xnu_prelink/main.c xnu_prelink/kext.c xnu_prelink/cache.c xnu_prelink/trustcache.c xnu_prelink/support.c xnu_prelink/config.c xnu_prelink/macho.c xnu_prelink/plist.c xnu_prelink/plan.c xnu_prelink/instructions.c xnu_prelink/emit.c xnu_prelink/vendor/yyjson/yyjson.c
OBJECTS := $(SOURCES:%.c=$(OUT)/obj/%.o)
CPPFLAGS += -D_DEFAULT_SOURCE
CFLAGS += -std=c11 -O2 -Wall -Wextra -Werror -MMD -MP
ifeq ($(shell uname -s),Darwin)
SDK := $(shell xcrun --sdk macosx --show-sdk-path)
export SDKROOT := $(SDK)
CPPFLAGS += -I$(SDK)/usr/include/libxml2
LDLIBS += -lxml2
else
CPPFLAGS += $(shell pkg-config --cflags libxml-2.0)
LDLIBS += $(shell pkg-config --libs libxml-2.0)
endif

.PHONY: all
all: $(OUT)/xnu_prelink $(OUT)/xdtc

$(OUT)/xnu_prelink: $(OBJECTS)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(OUT)/obj/xnu_prelink/%.o: xnu_prelink/%.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

-include $(OBJECTS:.o=.d)

XDTC_DIR := xdtc
XDTC_OBJ := $(OUT)/obj/xdtc
XDTC_SOURCES := checks data dtc flattree fstree livetree srcpos treesource util appletree
XDTC_OBJECTS := $(addprefix $(XDTC_OBJ)/,$(addsuffix .o,$(XDTC_SOURCES))) $(XDTC_OBJ)/dtc-parser.tab.o $(XDTC_OBJ)/dtc-lexer.lex.o
XDTC_CPPFLAGS := -D_GNU_SOURCE -DNO_YAML -I$(XDTC_DIR) -I$(XDTC_DIR)/libfdt -I$(XDTC_OBJ)
XDTC_CFLAGS := -std=c11 -O2 -Wall -Werror -MMD -MP

$(OUT)/xdtc: $(XDTC_OBJECTS)
	$(CC) $(LDFLAGS) $^ -o $@

$(XDTC_OBJ)/version_gen.h: $(XDTC_DIR)/VERSION.txt
	@mkdir -p $(@D)
	printf '#define DTC_VERSION "xdtc %s"\n' "$$(cat $<)" > $@

$(XDTC_OBJ)/dtc-parser.tab.c: $(XDTC_DIR)/dtc-parser.y
	@mkdir -p $(@D)
	bison -d -o $@ $<

$(XDTC_OBJ)/dtc-parser.tab.h: $(XDTC_OBJ)/dtc-parser.tab.c
	@if test ! -f $@; then bison -d -o $(XDTC_OBJ)/dtc-parser.tab.c $(XDTC_DIR)/dtc-parser.y; fi

$(XDTC_OBJ)/dtc-lexer.lex.c: $(XDTC_DIR)/dtc-lexer.l $(XDTC_OBJ)/dtc-parser.tab.h
	flex -o $@ $<

$(XDTC_OBJ)/%.o: $(XDTC_DIR)/%.c $(XDTC_OBJ)/version_gen.h $(XDTC_OBJ)/dtc-parser.tab.h
	@mkdir -p $(@D)
	$(CC) $(XDTC_CPPFLAGS) $(XDTC_CFLAGS) -c $< -o $@

$(XDTC_OBJ)/%.o: $(XDTC_OBJ)/%.c $(XDTC_OBJ)/version_gen.h $(XDTC_OBJ)/dtc-parser.tab.h
	$(CC) $(XDTC_CPPFLAGS) $(XDTC_CFLAGS) -c $< -o $@

-include $(XDTC_OBJECTS:.o=.d)

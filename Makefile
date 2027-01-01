# Makefile for langwb

DEBUG    ?= 1
OPTIMIZE ?= 1
USE_LLVM ?= 1

CXX      ?= clang++
CC       ?= clang
AR       ?= llvm-ar

OS_TYPE := $(shell uname -s | awk '{ split($$1,a,"_"); printf("%s", a[1]); }')

# Subtree directories ---------------------------------------------------------

DPARSER_DIR = dparser
IFA_DIR     = ifa
PLIB_DIR    = $(IFA_DIR)/common

DPARSER_LIBS = $(DPARSER_DIR)/libmkdparse_gc.a $(DPARSER_DIR)/libdparse_gc.a $(DPARSER_DIR)/version.o
IFA_LIB      = $(IFA_DIR)/libifa_gc.a

# Compiler & linker flags -----------------------------------------------------

CXXFLAGS += -std=c++23 -Wall -MMD -MP -Wno-register -DUSE_GC
ifeq ($(DEBUG),1)
  CXXFLAGS += -g -DDEBUG=1
endif
ifeq ($(OPTIMIZE),1)
  CXXFLAGS += -O3 -march=native
endif

EXTRA_INC_DIRS := $(wildcard /opt/homebrew/include /usr/local/include)
EXTRA_LIB_DIRS := $(wildcard /opt/homebrew/lib /usr/local/lib)

INCLUDES += -Isrc \
            -I$(DPARSER_DIR) \
            -I$(PLIB_DIR) -I$(IFA_DIR) -I$(IFA_DIR)/if1 -I$(IFA_DIR)/frontend \
            -I$(IFA_DIR)/analysis -I$(IFA_DIR)/codegen -I$(IFA_DIR)/optimize \
            $(addprefix -I,$(EXTRA_INC_DIRS))

CXXFLAGS += $(INCLUDES) -DLANGWB_RT_LIB="\"$(CURDIR)/liblangwb_rt.a\"" \
            -DLANGWB_RT_NC_LIB="\"$(CURDIR)/liblangwb_rt_nc.a\""

LDFLAGS  += $(addprefix -L,$(EXTRA_LIB_DIRS))
LIBS     += $(IFA_LIB) $(DPARSER_LIBS) -lgc -lgccpp -lm

# SQLite, for the compilation record (Step 13). macOS's SDK has it but no
# pkg-config, so fall back to -lsqlite3.
SQLITE_CFLAGS := $(shell pkg-config --cflags sqlite3 2>/dev/null)
SQLITE_LIBS   := $(shell pkg-config --libs sqlite3 2>/dev/null || echo -lsqlite3)
CXXFLAGS += $(SQLITE_CFLAGS)
LIBS     += $(SQLITE_LIBS)

ifneq ($(OS_TYPE),Darwin)
  LIBS += -lrt -lpthread -ldl
endif

ifeq ($(USE_LLVM),1)
  ifeq ($(origin LLVM_CONFIG),undefined)
    LLVM_CONFIG := $(shell command -v llvm-config 2>/dev/null || echo /opt/homebrew/opt/llvm/bin/llvm-config)
  endif
  LLVM_INCLUDE_DIR := $(shell $(LLVM_CONFIG) --includedir)
  LLVM_LIBDIR      := $(shell $(LLVM_CONFIG) --libdir)
  LLVM_LIBS        := $(shell $(LLVM_CONFIG) --libs core irreader executionengine orcjit mcjit native target CodeGen AsmPrinter AsmParser passes linker ipo)
  LLVM_BINDIR      := $(shell $(LLVM_CONFIG) --bindir)
  CXXFLAGS         += -I$(LLVM_INCLUDE_DIR) -DUSE_LLVM=1 -fno-exceptions -funwind-tables \
                      -D_GNU_SOURCE -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS \
                      -D__STDC_LIMIT_MACROS
  LDFLAGS          += -rdynamic
  LIBS             += -L$(LLVM_LIBDIR) $(LLVM_LIBS)
  # `langwb build` compiles the .ll this LLVM prints, so it needs the clang
  # of the same LLVM: an older one (e.g. Xcode's) may not parse it.
  CXXFLAGS         += -DLANGWB_CLANG="\"$(LLVM_BINDIR)/clang\""
endif

# Sources ---------------------------------------------------------------------

SRCS = src/diag/diagnostic.cc \
       src/parse/parse.cc \
       src/parse/grammar_def.cc \
       src/parse/disk_cache.cc \
       src/syntax/syntax.cc \
       src/macro/expander.cc \
       src/ifa_bridge/prim_registry.cc \
       src/ifa_bridge/meta_abi.cc \
       src/ifa_bridge/resolve.cc \
       src/ifa_bridge/lower.cc \
       src/ifa_bridge/post_analyses.cc \
       src/ifa_bridge/attrs_extract.cc \
       src/ifa_bridge/emit_print.cc \
       src/ifa_bridge/bridge.cc \
       src/workbench/compilation.cc \
       src/workbench/sqlite_recorder.cc \
       src/explore/record_db.cc \
       src/explore/explore_server.cc \
       src/workbench/explore_site.cc \
       src/workbench/workbench.cc \
       src/workbench/contour_clone.cc \
       src/workbench/lsp.cc \
       src/cli/main.cc

OBJS = $(SRCS:%.cc=%.o)

# The explorer app's assets (src/explore/site/); see the rule after `all`.
SITE_INC = src/explore/site/index.html.inc src/explore/site/app.js.inc src/explore/site/app.css.inc \
           src/explore/site/ifa-theme.css.inc
DEPS = $(OBJS:%.o=%.d)

TARGET = langwb
RT_LIB = liblangwb_rt.a
RT_OBJ = src/runtime/langwb_rt.o
# Step 19: the runtime for a language with no collector (no libgc).
RT_NC_LIB = liblangwb_rt_nc.a
RT_NC_OBJ = src/runtime/langwb_rt_nc.o
RT_CFLAGS := -O2 -Wall -MMD -MP $(if $(filter 1,$(DEBUG)),-g) $(addprefix -I,$(EXTRA_INC_DIRS))
DEPS += $(RT_OBJ:%.o=%.d) $(RT_NC_OBJ:%.o=%.d)

# Targets ---------------------------------------------------------------------

.PHONY: all clean distclean deps test \
        pull-ifa push-ifa pull-dparser push-dparser

all: $(TARGET) $(RT_LIB) $(RT_NC_LIB)

# Each explorer asset wrapped in a C++ raw string literal that
# src/workbench/explore_site.cc #includes.
src/explore/site/%.inc: src/explore/site/%
	{ printf 'R"LWSITE('; cat $<; printf ')LWSITE"\n'; } > $@
src/workbench/explore_site.o: $(SITE_INC)

deps: $(DPARSER_LIBS) $(IFA_LIB)

# The sub-makes decide what is stale: each library rule always runs its
# sub-make (FORCE), and make relinks langwb only if an archive's mtime actually
# changed. Listing the sub-directories' sources here instead re-ran a sub-make
# on every build whenever a file outside the library (a dparser test, say) was
# newer than the archive the sub-make rightly left alone.
FORCE:
.PHONY: FORCE

$(DPARSER_DIR)/libdparse_gc.a: FORCE
	$(MAKE) -C $(DPARSER_DIR) D_USE_GC=1 D_DEBUG=$(DEBUG) D_OPTIMIZE=$(OPTIMIZE) \
		libdparse_gc.a libmkdparse_gc.a version.o

# Built by the sub-make above. The empty recipe stops make from applying its
# built-in %.o: %.c rule to version.o: the sub-make writes version.o before it
# archives libdparse_gc.a, so version.o is always older than its prerequisite,
# and the built-in rule would recompile it without dparser's
# -DD_MAJOR_VERSION / -DD_MINOR_VERSION and fail.
$(DPARSER_DIR)/libmkdparse_gc.a $(DPARSER_DIR)/version.o: $(DPARSER_DIR)/libdparse_gc.a ;

# ifa builds against dparser's headers and libraries, so it runs after it.
$(IFA_LIB): FORCE | $(DPARSER_LIBS)
	$(MAKE) -C $(IFA_DIR) DEBUG=$(DEBUG) OPTIMIZE=$(OPTIMIZE) libifa_gc.a

$(RT_OBJ): src/runtime/langwb_rt.c
	$(CC) $(RT_CFLAGS) -c $< -o $@

$(RT_LIB): $(RT_OBJ)
	$(AR) rcs $@ $<

$(RT_NC_OBJ): src/runtime/langwb_rt.c
	$(CC) $(RT_CFLAGS) -DWB_NO_COLLECTOR -c $< -o $@

$(RT_NC_LIB): $(RT_NC_OBJ)
	$(AR) rcs $@ $<

$(TARGET): $(OBJS) $(RT_OBJ) $(IFA_LIB) $(DPARSER_LIBS)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(RT_OBJ) $(LIBS)

%.o: %.cc
	$(CXX) $(CXXFLAGS) -c $< -o $@

test: $(TARGET) $(RT_LIB) $(RT_NC_LIB)
	./$(TARGET) --smoke
	@test "$$(./$(TARGET) examples/minilang/hello.ml)" = "13"
	@test "$$(./$(TARGET) examples/minilang/reflect.ml)" = "42"
	@test "$$(./$(TARGET) examples/minilang/comptime.ml)" = "8"
	@test "$$(./$(TARGET) examples/minilang/dsl.ml)" = "42"
	@test "$$(./$(TARGET) examples/minilang/prim_ffi.ml)" = "23"
	@test "$$(./$(TARGET) examples/minilang/use_mydsl.ml)" = "42"
	@test "$$(./$(TARGET) examples/minilang/use_scaled.ml)" = "50"
	@test "$$(./$(TARGET) examples/minilang/use_racket_demo.ml)" = "42"
	@test "$$(./$(TARGET) examples/minilang/contour_spec.ml)" = "42"
	@test "$$(./$(TARGET) examples/minilang/scoped_glr.ml)" = "42"
	@test "$$(./$(TARGET) examples/minilang/step6_demo.ml)" = "{ rec_total: 22, lst_total: 20, grand: 42 }"
	@test "$$(./$(TARGET) examples/minilang/step7_checks.ml)" = "42"
	@test "$$(./$(TARGET) examples/minilang/simplify.ml | tail -1)" = "Num(0)"
	@echo "examples/minilang/*.ml passed"
	bash tests/golden.sh ./$(TARGET)
	bash tests/run_tests.sh ./$(TARGET)

clean:
	rm -f $(OBJS) $(DEPS) $(TARGET) $(RT_OBJ) $(RT_LIB) $(RT_NC_OBJ) $(RT_NC_LIB) $(SITE_INC)

distclean: clean
	$(MAKE) -C $(DPARSER_DIR) clean
	$(MAKE) -C $(IFA_DIR) clean

# Git subtree helpers ---------------------------------------------------------

IFA_REMOTE     ?= ifa-remote
IFA_BRANCH     ?= main
DPARSER_REMOTE ?= dparser-remote
DPARSER_BRANCH ?= main

pull-ifa:
	git subtree pull --prefix=$(IFA_DIR) $(IFA_REMOTE) $(IFA_BRANCH) --squash

push-ifa:
	git subtree push --prefix=$(IFA_DIR) $(IFA_REMOTE) $(IFA_BRANCH)

pull-dparser:
	git subtree pull --prefix=$(DPARSER_DIR) $(DPARSER_REMOTE) $(DPARSER_BRANCH) --squash

push-dparser:
	git subtree push --prefix=$(DPARSER_DIR) $(DPARSER_REMOTE) $(DPARSER_BRANCH)

-include $(DEPS)

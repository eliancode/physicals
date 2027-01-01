# The server in C. `make` builds it, `make test` runs every test, `make help` lists the rest.
#
#   make                      debug build with Clang (fast to compile)
#   make MODE=release         optimized for this machine
#   make test-gcode           build and run the tests of one component, with the sanitizers
#   make test-gcode T=arcs    only the test (or the tests file) named arcs
#   make check                formatting, clang-tidy, and a build with GCC, all without warnings
#   make B=build/mine ...     another build folder, so parallel builds do not mix
#
# A component is a folder in src/. Its tests are the programs tests/<component>/*.c; each links the component and the
# components it needs (DEPS below). Adding a file needs no change here. Everything built goes to build/.

MODE ?= debug
B ?= build
O := $(B)/$(MODE)
UNAME := $(shell uname -s)
# linux, mac or win. `make SYS=win CC=... CXX=...` builds for Windows elsewhere.
SYS ?= $(if $(filter Darwin,$(UNAME)),mac,$(if $(findstring MINGW,$(UNAME))$(findstring MSYS,$(UNAME)),win,linux))
.DEFAULT_GOAL := all
include dev/$(SYS).mk
CC := $(if $(filter default,$(origin CC)),$(CC_$(SYS)),$(CC))
CXX := $(if $(filter default,$(origin CXX)),$(CXX_$(SYS)),$(CXX))

COMMON := $(SYS_CFLAGS) -Isrc -Ivendor -I. -Itests -D_GNU_SOURCE -DPHYSICAL_VERSION='"0.2.0"' \
          -DPHYSICAL_ROOT='"$(ROOT)"' --embed-dir=src/sims/locks/$(LOCKS) -g -pthread -ffp-contract=off -fno-strict-aliasing -fstack-protector-strong
DEPFLAGS := -MMD -MP
WARN := -Wall -Wextra -Werror -Wshadow -Wvla -Wpointer-arith -Wwrite-strings -Wundef -Wno-unused-parameter \
        -Wno-missing-field-initializers -Wno-sign-compare
WARN_C := -Wstrict-prototypes -Wmissing-prototypes
FLAGS_debug := -O0
FLAGS_san := -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined
FLAGS_release := -O2 $(NATIVE) -D_FORTIFY_SOURCE=3
LINK_san := -fsanitize=address,undefined
# OpenCASCADE's own headers read misaligned list nodes.
FLAGS_CXX_san := -fno-sanitize=alignment
FLAGS := $(FLAGS_$(MODE))
CFLAGS_ALL := -std=gnu23 $(COMMON) $(DEPFLAGS) $(WARN) $(WARN_C) $(FLAGS) $(CFLAGS)

# OpenCASCADE, only for the CAD program. dev/<system>.mk says where it is.
OCCT_LIBS ?= $(OCCT_DIR) -lTKDESTEP -lTKXCAF -lTKLCAF -lTKCAF -lTKCDF -lTKDE -lTKV3d -lTKService -lTKXSBase -lTKHLR -lTKFillet -lTKOffset -lTKFeat -lTKBool -lTKBO -lTKPrim -lTKMesh \
             -lTKShHealing -lTKTopAlgo -lTKGeomAlgo -lTKBRep -lTKGeomBase -lTKG3d -lTKG2d -lTKMath -lTKernel
CXXFLAGS_ALL := -std=c++20 $(COMMON) $(DEPFLAGS) $(WARN) $(FLAGS) $(FLAGS_CXX_$(MODE)) -isystem $(OCCT_INC) $(CXXFLAGS)
LIBS := $(SYS_LIBS) -lssl -lcrypto -lm $(SYS_LAST_LIBS)

# What each component needs, directly or not. `cad` is a program of its own.
DEPS_base :=
DEPS_codec := base
DEPS_net := base
DEPS_types := base
DEPS_store := types base
DEPS_gcode := types base
DEPS_device := types net base
DEPS_cc2 := device types net base
DEPS_printing := store device gcode types net base
DEPS_workers := gcode store types codec base
DEPS_simres := codec base
DEPS_sims := net codec base
DEPS_tools := printing workers simres sims store device gcode types net codec base
DEPS_api := printing store device gcode types net base
DEPS_server := api tools cc2 printing workers simres sims store device gcode types net codec base
DEPS_cad := codec base
COMPONENTS := base codec net types store gcode device cc2 printing workers simres sims tools api server cad

# A file named *_linux.c, *_mac.c, *_posix.c (both of these) or *_win.c is only for that system. The component `mac` or
# `win` fills in what the system lacks of POSIX, and belongs to `base`.
OTHERS_linux := mac win
OTHERS_mac := linux win
OTHERS_win := linux mac posix
srcs = $(filter-out $(foreach s,$(OTHERS_$(SYS)),%_$(s).c),$(wildcard src/$(1)/*.c)) \
       $(if $(filter base,$(1)),$(wildcard src/$(SYS)/*.c))
objs = $(patsubst src/%.c,$(O)/%.o,$(foreach c,$(1),$(call srcs,$(c))))
SQLITE_O := $(B)/sqlite3-$(if $(filter release,$(MODE)),release,dev).o

.PHONY: all test check format tidy gcc help
CAD := $(if $(wildcard $(OCCT_INC)/Standard.hxx),$(O)/physical-cad$(EXE))
all: $(O)/physical-server$(EXE) $(CAD) $(SYS_ALL)

# physical-serverw is the same program for Windows without a console window: what the installed service runs.
$(O)/physical-serverw$(EXE): LINK_SERVER := -Wl,--subsystem,windows
$(O)/physical-server$(EXE) $(O)/physical-serverw$(EXE): $(call objs,server $(DEPS_server)) $(SQLITE_O) $(SYS_OBJS)
	$(CC) $(SYS_LINK) $(LINK_SERVER) $(LINK_$(MODE)) -pthread -o $@ $^ $(LIBS)

CAD_CXX := $(patsubst src/%.cc,$(O)/%.o,$(wildcard src/cad/*.cc))
# EXPORT: the agent's part is a shared library that uses the functions of cad.h from this program.
$(O)/physical-cad$(EXE): $(call objs,cad $(DEPS_cad)) $(CAD_CXX) $(SYS_OBJS)
	$(CXX) $(LINK_$(MODE)) -pthread $(call EXPORT,$@) -o $@ $^ $(SYS_LIBS) $(OCCT_LIBS) -lm $(SYS_LAST_LIBS)

# Which compiler built this: parts are compiled with it when no other is found.
CC_PATH = $(shell command -v $(firstword $(CC)))
$(O)/cad/compile.o: CFLAGS += -DPHYSICAL_CC='"$(if $(filter win,$(SYS)),$(shell cygpath -m "$(CC_PATH)" 2>/dev/null).exe,$(CC_PATH))"'

# Writes the engines' lockfiles (dev/lock_sims.c). A developer's tool: not part of `all`, never installed.
.PHONY: lock-sims
lock-sims: $(O)/lock-sims
$(O)/lock-sims: dev/lock_sims.c $(call objs,base codec net) $(patsubst %,$(O)/sims/%.o,catalog errors tables)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS_ALL) $(LINK_$(MODE)) -o $@ $(filter %.c %.o,$^) $(LIBS)

# Tries a server that runs, as an agent uses it (dev/try_server.c).
.PHONY: try-server
try-server: $(O)/try-server$(EXE)
$(O)/try-server$(EXE): dev/try_server.c $(call objs,base codec net) $(SYS_OBJS)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS_ALL) $(SYS_LINK) $(LINK_$(MODE)) -o $@ $(filter %.c %.o,$^) $(LIBS)

# The flags and the version are in the Makefile: an object older than it is out of date.
$(O)/%.o: src/%.c Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS_ALL) -c -o $@ $<
$(O)/%.o: src/%.cc Makefile
	@mkdir -p $(@D)
	$(CXX) $(filter-out $(NOT_CXX),$(CXXFLAGS_ALL)) -c -o $@ $<
$(SQLITE_O): vendor/sqlite3.c
	@mkdir -p $(@D)
	$(CC) -w $(if $(filter release,$(MODE)),-O2 $(NATIVE),-O1) -DSQLITE_THREADSAFE=2 -DSQLITE_DQS=0 \
	  -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_DEPRECATED -DSQLITE_DEFAULT_MEMSTATUS=0 -c -o $@ $<

# ---- tests ----
# Every tests/<component>/<name>.c is a program, except names starting with an underscore, which are linked into the
# others of that folder. `make -j8 -O test` runs that many side by side.
test:
	@$(MAKE) --no-print-directory MODE=$(TEST_MODE) $(addprefix run-,$(COMPONENTS))
define component_test
.PHONY: test-$(1) run-$(1)
test-$(1):
	@$$(MAKE) --no-print-directory MODE=$(TEST_MODE) run-$(1)
TESTS_$(1) := $$(patsubst tests/$(1)/%.c,%,$$(filter-out tests/$(1)/_% $$(foreach s,$(OTHERS_$(SYS)),%_$$(s).c),$$(wildcard tests/$(1)/*.c)))
HELPERS_$(1) := $$(patsubst tests/%.c,$(O)/tests/%.o,$$(wildcard tests/$(1)/_*.c))
.PHONY: $$(addprefix run/$(1)/,$$(TESTS_$(1)))
# T: a program, or a test in one of them.
CHOSEN_$(1) = $$(or $$(filter $$(T),$$(TESTS_$(1))),$$(filter $$(TESTS_$(1)),$$(basename $$(notdir $$(shell \
              grep -l "^TEST($$(T))" tests/$(1)/*.c)))),no-test-named-$$(T))
run-$(1): $$(addprefix run/$(1)/,$$(if $$(T),$$(CHOSEN_$(1)),$$(TESTS_$(1))))
$$(addprefix run/$(1)/,$$(TESTS_$(1))): run/$(1)/%: $(O)/tests/$(1)/%$(EXE)
	@echo "== $(1)/$$*"; ASAN_OPTIONS=detect_leaks=0:detect_stack_use_after_return=1 UBSAN_OPTIONS=print_stacktrace=1 \
	  $(RUN) $$< $$(if $$(filter $$(T),$$(TESTS_$(1))),,$$(T))
$$(addsuffix $(EXE),$$(addprefix $(O)/tests/$(1)/,$$(TESTS_$(1)))): $(O)/tests/$(1)/%$(EXE): \
    $(O)/tests/$(1)/%.o $$(HELPERS_$(1)) $(SYS_OBJS) \
    $$(filter-out $(O)/server/main.o $(O)/cad/main.o,$$(call objs,$(1) $$(DEPS_$(1)))) \
    $$(if $$(filter store,$(1) $$(DEPS_$(1))),$(SQLITE_O)) $$(if $$(filter cad,$(1)),$(CAD_CXX))
	$$(if $$(filter cad,$(1)),$(CXX) $$(call EXPORT,$$@),$(CC) $(SYS_LINK)) $(LINK_$(MODE)) -pthread -o $$@ $$^ \
	  $$(if $$(filter cad,$(1)),$$(OCCT_LIBS)) $(LIBS)
endef
$(foreach c,$(COMPONENTS),$(eval $(call component_test,$(c))))
$(O)/tests/%.o: tests/%.c Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS_ALL) -Wno-unused-function -Wno-missing-prototypes -c -o $@ $<

# ---- checks ----
C_FILES := $(wildcard src/*/*.c src/*/*.h src/win/include/*.h src/win/include/*/*.h tests/*/*.c tests/*.h)
format:
	clang-format -i $(C_FILES) $(wildcard src/cad/*.cc)
tidy: $(patsubst %,tidy-%,$(COMPONENTS))
tidy-%:
	@files="$(call srcs,$*)"; [ -z "$$files" ] || \
	  clang-tidy --quiet --warnings-as-errors='*' $$files -- -std=gnu23 $(COMMON)
gcc:
	@$(MAKE) --no-print-directory CC=gcc CXX=g++ B=$(B)/gcc all
check:
	clang-format --dry-run -Werror $(C_FILES)
	@$(MAKE) --no-print-directory tidy
	@$(MAKE) --no-print-directory gcc
help:
	@sed -n '3,9p' Makefile
.SECONDARY:
-include $(shell find $(O) -name '*.d' 2>/dev/null)

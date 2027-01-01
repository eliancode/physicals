# What is Windows's own in the build. It is made in MSYS2's CLANG64 shell, whose packages have the compiler and the
# libraries; the programs themselves are ordinary Windows programs and know nothing of MSYS2:
#   pacman -S make mingw-w64-clang-x86_64-{clang,lld,llvm-tools,openssl,opencascade}
CC_win := clang
CXX_win := clang++
WINDRES ?= llvm-windres
EXE := .exe
# Windows's own form of the path, "C:/...", which is what the programs read.
ROOT := $(shell cygpath -m "$(CURDIR)" 2>/dev/null || echo "$(CURDIR)")
NATIVE := $(if $(filter aarch64% ARM64%,$(MSYSTEM_CARCH)),-mcpu=native,-march=native)
# The lockfiles of simulators for this platform, by its conda name.
LOCKS := $(if $(filter aarch64% ARM64%,$(MSYSTEM_CARCH)),win-arm64,win-64)
TEST_MODE ?= debug
SYS_CFLAGS := -Isrc/win/include -D_WIN32_WINNT=0x0A00 -D_FILE_OFFSET_BITS=64 -D_POSIX_THREAD_SAFE_FUNCTIONS
# The C++ files only talk to OpenCASCADE, which expects the C runtime as it is.
NOT_CXX := -Isrc/win/include
# All but the CAD program carry their libraries inside, so they run from any folder.
SYS_LINK := -static
SYS_LAST_LIBS := -lole32 -lshell32 -lgdi32 -ladvapi32 -lws2_32 -lbcrypt -lcrypt32 -lntdll -luser32
OCCT_INC ?= $(MINGW_PREFIX)/include/opencascade
# Parts link against the import library that is written beside the program.
EXPORT = -Wl,--export-all-symbols -Wl,--out-implib,$(1:.exe=.lib)
# What `make` builds besides: the service's program and, in MSYS2, a copy of the libraries physical-cad needs. With them
# beside it, it runs from any shell and `physical-server install` finds all it installs in one folder.
SYS_ALL = $(O)/physical-serverw.exe $(if $(MSYSTEM_CARCH),$(CAD:.exe=.libraries))
$(O)/physical-cad.libraries: $(O)/physical-cad.exe
	ldd $< | grep -o '$(MINGW_PREFIX)/bin/[^ ]*' | sort -u | tee $@ | xargs -d '\n' cp -t $(O)
# The manifest every program carries: text in UTF-8, long paths.
SYS_OBJS := $(O)/win/app.o
$(O)/win/app.o: src/win/app.rc src/win/app.manifest
	@mkdir -p $(@D)
	$(WINDRES) -I src/win -o $@ $<

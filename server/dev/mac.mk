# What is macOS's own in the build. The libraries and the compiler come from Homebrew:
#   brew install llvm openssl@3 opencascade
BREW ?= $(shell brew --prefix 2>/dev/null || echo /opt/homebrew)
# Apple's own compiler does when it is new enough (Clang 19: #embed and constexpr).
LLVM ?= $(wildcard $(BREW)/opt/llvm/bin)
CC_mac := $(if $(LLVM),$(LLVM)/clang,clang)
CXX_mac := $(if $(LLVM),$(LLVM)/clang++,clang++)
ROOT := $(CURDIR)
# Clang spells it so on Apple's processors.
NATIVE := $(if $(filter arm64,$(shell uname -m)),-mcpu=native,-march=native)
# The lockfiles of simulators for this platform, by its conda name.
LOCKS := $(if $(filter arm64,$(shell uname -m)),osx-arm64,osx-64)
TEST_MODE ?= san
SYS_CFLAGS := -include src/mac/gaps.h -I$(BREW)/opt/openssl@3/include
SYS_LIBS := -L$(BREW)/opt/openssl@3/lib
OCCT_INC ?= $(BREW)/opt/opencascade/include/opencascade
OCCT_DIR ?= -L$(BREW)/opt/opencascade/lib
EXPORT = -rdynamic

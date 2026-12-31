# What is Linux's own in the build.
CC_linux := $(shell command -v clang || echo gcc)
CXX_linux := $(shell command -v clang++ || echo g++)
ROOT := $(CURDIR)
NATIVE := -march=native
# The lockfiles of simulators for this platform, by its conda name.
LOCKS := $(if $(filter x86_64,$(shell uname -m)),linux-64,linux-aarch64)
TEST_MODE ?= san
SYS_LAST_LIBS := -ldl
OCCT_INC ?= /usr/include/opencascade
EXPORT = -rdynamic

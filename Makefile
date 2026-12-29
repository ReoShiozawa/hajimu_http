HAJIMU ?= ../../../jp/nihongo
CXXFLAGS ?= -O2 -Wall -Wextra -std=c++17
TARGET := hajimu_http.hjp
PYTHON ?= python3
PKG_CONFIG ?= pkg-config
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
LDLIBS += -lcurl
else
DEP_CFLAGS := $(shell $(PKG_CONFIG) --cflags libcurl)
LDLIBS += $(shell $(PKG_CONFIG) --libs libcurl)
endif
ifeq ($(filter MSYS% MINGW% UCRT%,$(UNAME_S)),)
PICFLAGS := -fPIC
endif
.PHONY: all test
all: $(TARGET)
$(TARGET): plugin.cpp $(wildcard *.hpp *.h) Makefile
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -I. $(DEP_CFLAGS) $(PICFLAGS) -shared $(LDFLAGS) plugin.cpp $(LDLIBS) -o $@
test: all
	$(PYTHON) tests/regression.py "$(HAJIMU)"

HAJIMU ?= ../../../jp/nihongo
CXXFLAGS ?= -O2 -Wall -Wextra -std=c++17
TARGET := hajimu_http.hjp
LDLIBS += -lcurl
.PHONY: all test
all: $(TARGET)
$(TARGET): plugin.cpp $(wildcard *.hpp *.h) Makefile
	$(CXX) $(CXXFLAGS) -I. -fPIC -shared plugin.cpp $(LDLIBS) -o $@
test: all
	python3 tests/regression.py "$(HAJIMU)"

CXX ?= g++
WIN_CXX ?= x86_64-w64-mingw32-g++
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra

OUT_DIR ?= ../../../out/tools
SRCS = main.cpp rc_prepare.cpp
HEADERS = rc_prepare.h

all: linux windows

linux: $(OUT_DIR)/rc_prepare

windows: $(OUT_DIR)/rc_prepare.exe

$(OUT_DIR)/rc_prepare: $(SRCS) $(HEADERS)
	@mkdir -p $(OUT_DIR)
	$(CXX) $(CXXFLAGS) $(SRCS) -o $@

$(OUT_DIR)/rc_prepare.exe: $(SRCS) $(HEADERS)
	@mkdir -p $(OUT_DIR)
	$(WIN_CXX) $(CXXFLAGS) $(SRCS) -o $@

clean:
	rm -f $(OUT_DIR)/rc_prepare $(OUT_DIR)/rc_prepare.exe

.PHONY: all linux windows clean

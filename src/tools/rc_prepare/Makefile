CXX ?= g++
WIN_CXX ?= x86_64-w64-mingw32-g++
WINDRES ?= x86_64-w64-mingw32-windres
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra
WIN_CXXFLAGS ?= $(CXXFLAGS) -s -static-libgcc -static-libstdc++ -pthread -DRCPREPARE_NO_PSEUDO_RELOC -Wl,--disable-runtime-pseudo-reloc

OUT_DIR ?= ../../../out/tools
SRCS = main.cpp rc_prepare.cpp
HEADERS = rc_prepare.h
RES_OBJ = $(OUT_DIR)/.rc_prepare_res.o

all: linux windows

linux: $(OUT_DIR)/rc_prepare

windows: $(OUT_DIR)/rc_prepare.exe

$(OUT_DIR)/rc_prepare: $(SRCS) $(HEADERS)
	@mkdir -p $(OUT_DIR)
	$(CXX) $(CXXFLAGS) $(SRCS) -o $@

$(OUT_DIR)/rc_prepare.exe: $(SRCS) $(HEADERS) rc_prepare.rc rc_prepare.manifest
	@mkdir -p $(OUT_DIR)
	$(WINDRES) rc_prepare.rc -O coff -o $(RES_OBJ)
	$(WIN_CXX) $(WIN_CXXFLAGS) $(SRCS) $(RES_OBJ) -o $@
	@rm -f $(RES_OBJ)

clean:
	rm -f $(OUT_DIR)/rc_prepare $(OUT_DIR)/rc_prepare.exe $(RES_OBJ)

.PHONY: all linux windows clean

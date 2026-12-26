PREFIX ?= $(HOME)/.local
BINDIR ?= $(PREFIX)/bin

CXX ?= g++
CC  ?= gcc
WAYLAND_SCANNER ?= wayland-scanner
PKG_CONFIG ?= pkg-config

WITH_SYSTEMD ?= auto

WL_CFLAGS := $(shell $(PKG_CONFIG) --cflags wayland-client)
WL_LIBS   := $(shell $(PKG_CONFIG) --libs wayland-client)

ifeq ($(WITH_SYSTEMD),auto)
  HAVE_SYSTEMD := $(shell $(PKG_CONFIG) --exists libsystemd && echo 1 || echo 0)
else
  HAVE_SYSTEMD := $(WITH_SYSTEMD)
endif

ifeq ($(HAVE_SYSTEMD),1)
  SD_CFLAGS := -DHAVE_SYSTEMD $(shell $(PKG_CONFIG) --cflags libsystemd)
  SD_LIBS   := $(shell $(PKG_CONFIG) --libs libsystemd)
else
  SD_CFLAGS :=
  SD_LIBS   :=
endif

CXXFLAGS ?= -O2 -Wall -Wextra -Wpedantic
CXXFLAGS += -std=c++20 -Ibuild $(WL_CFLAGS) $(SD_CFLAGS)
CFLAGS   ?= -O2 -Wall -Wextra
CFLAGS   += -Ibuild $(WL_CFLAGS)

TARGET    := wl-gamma-loader
BUILD_DIR := build
PROTO_XML := protocols/wlr-gamma-control-unstable-v1.xml
PROTO_H   := $(BUILD_DIR)/wlr-gamma-control-unstable-v1-client-protocol.h
PROTO_C   := $(BUILD_DIR)/wlr-gamma-control-unstable-v1-client-protocol.c
PROTO_O   := $(BUILD_DIR)/wlr-gamma-control-unstable-v1-client-protocol.o

CPP_SRCS  := src/main.cpp src/icc_vcgt.cpp
CPP_OBJS  := $(patsubst src/%.cpp,$(BUILD_DIR)/%.o,$(CPP_SRCS))

.PHONY: all clean install uninstall

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(PROTO_H): $(PROTO_XML) | $(BUILD_DIR)
	$(WAYLAND_SCANNER) client-header $< $@

$(PROTO_C): $(PROTO_XML) | $(BUILD_DIR)
	$(WAYLAND_SCANNER) private-code $< $@

$(PROTO_O): $(PROTO_C) $(PROTO_H)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: src/%.cpp $(PROTO_H) src/icc_vcgt.hpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(TARGET): $(CPP_OBJS) $(PROTO_O)
	$(CXX) $(CPP_OBJS) $(PROTO_O) -o $@ $(WL_LIBS) $(SD_LIBS)

install: $(TARGET)
	install -Dm755 $(TARGET) $(BINDIR)/$(TARGET)

uninstall:
	rm -f $(BINDIR)/$(TARGET)

clean:
	rm -rf $(BUILD_DIR) $(TARGET)

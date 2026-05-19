# Top-level Makefile for the rme project.
# SPDX-License-Identifier: GPL-2.0-or-later

PKG       := libusb-1.0
CFLAGS    ?= -O2 -g
CFLAGS    += -Wall -Wextra -Wshadow -std=c11 -Itools/common $(shell pkg-config --cflags $(PKG))
LDLIBS    += $(shell pkg-config --libs $(PKG))

COMMON_SRC := tools/common/ff-usb.c tools/common/ff-channels.c
COMMON_OBJ := $(COMMON_SRC:.c=.o)

FF_INFO    := tools/ff-info/ff-info
FF_INFO_OBJ := tools/ff-info/main.o $(COMMON_OBJ)

FF_CTL     := tools/ff-ctl/ff-ctl
FF_CTL_OBJ := tools/ff-ctl/main.o $(COMMON_OBJ)

FF_CAPTURE     := tools/ff-capture/ff-capture
FF_CAPTURE_OBJ := tools/ff-capture/main.o $(COMMON_OBJ)

FF_PLAY     := tools/ff-play/ff-play
FF_PLAY_OBJ := tools/ff-play/main.o $(COMMON_OBJ)

FF_DUPLEX     := tools/ff-duplex/ff-duplex
FF_DUPLEX_OBJ := tools/ff-duplex/main.o $(COMMON_OBJ)

FF_METERS     := tools/ff-meters/ff-meters
FF_METERS_OBJ := tools/ff-meters/main.o $(COMMON_OBJ)

BINS := $(FF_INFO) $(FF_CTL) $(FF_CAPTURE) $(FF_PLAY) $(FF_DUPLEX) $(FF_METERS)

.PHONY: all clean check-deps run-info

all: check-deps $(BINS)

check-deps:
	@pkg-config --exists $(PKG) || { \
		echo "ERROR: $(PKG) not found. Install with:"; \
		echo "  sudo dnf install libusb1-devel pkgconf-pkg-config"; \
		exit 1; }

$(FF_INFO): $(FF_INFO_OBJ)
	$(CC) $^ -o $@ $(LDLIBS)

$(FF_CTL): $(FF_CTL_OBJ)
	$(CC) $^ -o $@ $(LDLIBS)

$(FF_CAPTURE): $(FF_CAPTURE_OBJ)
	$(CC) $^ -o $@ $(LDLIBS) -lm

$(FF_PLAY): $(FF_PLAY_OBJ)
	$(CC) $^ -o $@ $(LDLIBS) -lm

$(FF_DUPLEX): $(FF_DUPLEX_OBJ)
	$(CC) $^ -o $@ $(LDLIBS) -lm

$(FF_METERS): $(FF_METERS_OBJ)
	$(CC) $^ -o $@ $(LDLIBS) -lm

%.o: %.c tools/common/ff-usb.h
	$(CC) $(CFLAGS) -c $< -o $@

run-info: $(FF_INFO)
	./$(FF_INFO)

clean:
	find tools -name '*.o' -delete
	rm -f $(BINS)

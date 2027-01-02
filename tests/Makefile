# SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
# Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2
CPPFLAGS := -DNPU40_NO_LINUX_HEADERS -I.. -I../uapi

TARGET := test_npu40
SRCS := test_npu40.c ../npu40_logic.c ../npu40_ddr.c

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(SRCS) ../npu40_hw.h ../npu40_logic.h ../npu40_ddr.h ../uapi/npu40_open_uapi.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(SRCS)

test: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET)

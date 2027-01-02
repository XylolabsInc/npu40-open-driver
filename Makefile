# SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
# Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

ifneq ($(KERNELRELEASE),)

obj-m := npu40_open.o
npu40_open-y := \
	npu40_main.o \
	npu40_irq.o \
	npu40_dma.o \
	npu40_core.o \
	npu40_cdev.o \
	npu40_sysfs.o \
	npu40_logic.o \
	npu40_ddr.o

ccflags-y := -I$(src) -I$(src)/uapi -Wall

else

KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build
UDEV_RULES_DIR ?= /etc/udev/rules.d
UDEV_RULE := 99-npu40-open.rules

.PHONY: all modules clean install uninstall test

all: modules

modules:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	$(MAKE) -C tests clean

install: modules
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules_install
	depmod -a $(KVER)
	install -d -m 0755 $(DESTDIR)$(UDEV_RULES_DIR)
	install -m 0644 $(UDEV_RULE) $(DESTDIR)$(UDEV_RULES_DIR)/$(UDEV_RULE)
	@if [ -z "$(DESTDIR)" ] && command -v udevadm >/dev/null 2>&1; then \
		udevadm control --reload-rules && udevadm trigger --subsystem-match=npu40; \
	fi

uninstall:
	rm -f $(DESTDIR)/lib/modules/$(KVER)/extra/npu40_open.ko*
	rm -f $(DESTDIR)/lib/modules/$(KVER)/updates/npu40_open.ko*
	rm -f $(DESTDIR)$(UDEV_RULES_DIR)/$(UDEV_RULE)
	@if [ -z "$(DESTDIR)" ]; then \
		depmod -a $(KVER); \
		if command -v udevadm >/dev/null 2>&1; then \
			udevadm control --reload-rules; \
		fi; \
	fi

test:
	$(MAKE) -C tests test

endif

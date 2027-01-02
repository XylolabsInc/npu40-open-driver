#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
# Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

set -euo pipefail

PACKAGE_NAME="npu40-open"
PACKAGE_VERSION="2.0.0"
MODULE_NAME="npu40_open"
SRC_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DKMS_DIR="/usr/src/${PACKAGE_NAME}-${PACKAGE_VERSION}"
UDEV_RULE_DST="/etc/udev/rules.d/99-npu40-open.rules"

if [ "${EUID:-$(id -u)}" -ne 0 ]; then
	echo "Error: run this script as root (e.g. sudo $0)" >&2
	exit 1
fi

if ! command -v dkms >/dev/null 2>&1; then
	echo "Error: dkms is not installed" >&2
	exit 1
fi

uninstall_pkg() {
	if lsmod | grep -q "^${MODULE_NAME} "; then
		rmmod "${MODULE_NAME}" || true
	fi
	if dkms status -m "${PACKAGE_NAME}" -v "${PACKAGE_VERSION}" | grep -q "${PACKAGE_NAME}"; then
		dkms remove -m "${PACKAGE_NAME}" -v "${PACKAGE_VERSION}" --all
	fi
	rm -rf "${DKMS_DIR}"
	rm -f "${UDEV_RULE_DST}"
	if command -v udevadm >/dev/null 2>&1; then
		udevadm control --reload-rules || true
	fi
	echo "Uninstalled ${PACKAGE_NAME}/${PACKAGE_VERSION}"
}

if [ "${1:-}" = "--uninstall" ]; then
	uninstall_pkg
	exit 0
fi

if dkms status -m "${PACKAGE_NAME}" -v "${PACKAGE_VERSION}" | grep -q "${PACKAGE_NAME}"; then
	dkms remove -m "${PACKAGE_NAME}" -v "${PACKAGE_VERSION}" --all
fi

rm -rf "${DKMS_DIR}"
install -d -m 0755 "${DKMS_DIR}/uapi"

install -m 0644 \
	"${SRC_DIR}/Makefile" \
	"${SRC_DIR}/dkms.conf" \
	"${SRC_DIR}/99-npu40-open.rules" \
	"${SRC_DIR}"/*.c \
	"${SRC_DIR}"/*.h \
	"${DKMS_DIR}/"
install -m 0644 "${SRC_DIR}"/uapi/*.h "${DKMS_DIR}/uapi/"

dkms add -m "${PACKAGE_NAME}" -v "${PACKAGE_VERSION}"
dkms build -m "${PACKAGE_NAME}" -v "${PACKAGE_VERSION}"
dkms install -m "${PACKAGE_NAME}" -v "${PACKAGE_VERSION}"

install -d -m 0755 "$(dirname "${UDEV_RULE_DST}")"
install -m 0644 "${SRC_DIR}/99-npu40-open.rules" "${UDEV_RULE_DST}"
if command -v udevadm >/dev/null 2>&1; then
	udevadm control --reload-rules || true
	udevadm trigger --subsystem-match=npu40 || true
fi

modprobe "${MODULE_NAME}"
echo "Installed and loaded ${MODULE_NAME} (${PACKAGE_NAME}/${PACKAGE_VERSION})"

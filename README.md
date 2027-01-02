<!-- SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0 -->
<!-- Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc. -->

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/xylolabs-lockup-dark.svg">
    <img src="assets/xylolabs-lockup.svg" alt="Xylolabs" width="360">
  </picture>
</p>

<h1 align="center">npu40-open-driver</h1>

Out-of-tree Linux PCIe accelerator kernel driver (`GPL-2.0-only OR Apache-2.0`) for `npu40-r2`
(hardware rev2, PCIe device ID `0x0002`, driver v2.0.0) on 64-bit little-endian systems
(`x86_64`, `aarch64`, Linux 5.15 through 7.0). Rev1 hardware (`0x0000`) is unsupported.

## Build and install

Requires kernel headers matching the running kernel (`linux-headers-$(uname -r)`).

```sh
make                          # or make KDIR=/path/to/kernel/build
make test                     # host-side pure logic unit tests (no device or headers needed)
sudo ./install.sh             # DKMS install (recommended); --uninstall removes it
```

Direct install without DKMS:

```sh
sudo make install && sudo modprobe npu40_open
# Uninstall: sudo rmmod npu40_open && sudo make uninstall
```

## Documentation

Device nodes, permissions, UAPI header, module parameters, sysfs, and `hwmon`
interfaces are documented in the
[unified runtime documentation](https://github.com/XylolabsInc/xylo-npu-runtime/blob/main/docs/device-interface.md#npu40-pcie-driver-interface).

## License

Licensed under GPL-2.0-only OR Apache-2.0, at your choice: [Apache-2.0](LICENSE-APACHE-2.0), [GPL-2.0](LICENSE-GPL-2.0). Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

<!-- SPDX-License-Identifier: GPL-2.0-only -->
<!-- Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc. -->

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/xylolabs-lockup-dark.svg">
    <img src="assets/xylolabs-lockup.svg" alt="Xylolabs" width="360">
  </picture>
</p>

<h1 align="center">npu40-open-driver</h1>

Out-of-tree Linux PCIe accelerator kernel driver (`GPL-2.0-only`) for 64-bit
little-endian systems (`x86_64`, `aarch64`, Linux 5.15 through 7.0).

## Build

Requires kernel headers matching the running kernel (`linux-headers-$(uname -r)`).

```sh
make
```

To build against a specific kernel tree:

```sh
make KDIR=/path/to/kernel/build
```

To run the host-side pure logic unit tests (no device or kernel headers needed):

```sh
make test
```

## Install

### DKMS (recommended)

```sh
sudo ./install.sh
```

To remove a DKMS installation:

```sh
sudo ./install.sh --uninstall
```

### Direct install

```sh
sudo make install
sudo modprobe npu40_open
```

To uninstall:

```sh
sudo rmmod npu40_open
sudo make uninstall
```

## Usage & User-Visible Interface

### Device nodes

Each bound device exposes `/dev/npu40_<N>` (`N = 0..255`) in class `npu40`,
with permissions `0660` and group `render` via `99-npu40-open.rules`. Add users
to the `render` group to access devices without root privileges.

- Active session: open with `O_RDWR` for execution, memory management, DMA, and
  `mmap`.
- Monitor session: open with `O_RDONLY | O_SYNC` for read-only status,
  telemetry, and process snapshots.

### Public UAPI header

User-space applications include `uapi/npu40_open_uapi.h` for `ioctl` command
numbers (`'A'` magic), capability flags, and request/response structures.

### Module parameters

Parameters are exposed under `/sys/module/npu40_open/parameters/`:

- `max_dma_bytes` (`0644`, `ulong`): maximum single DMA buffer or transfer size.
- `poll_dma_threshold` (`0644`, `uint`): byte threshold below which DMA uses
  polled completion (`0` disables polling).
- `msi_vectors` (`0444`, `uint`): requested MSI/MSI-X vector count at load time.

### Sysfs and hwmon

- Class device attributes under `/sys/class/npu40/npu40_<N>/`:
  `device_type`, `product_type`, `board_type`, `dram_capacity`, `power_total`,
  `power_npu`, `clock_npu`, `clock_bus`, `temperature`, `version`, `crc`,
  `fast_abi_version`, and per-unit state and inference counters under `npus/`.
- Standard Linux `hwmon` sensor interface registered with chip name
  `npu40_open` (temperature, power, voltage, current, and fan PWM attributes).

## License

GPL-2.0-only. See [LICENSE](LICENSE). Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

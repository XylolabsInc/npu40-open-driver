/* SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0 */
/* Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc. */

#ifndef _NPU40_LOGIC_H
#define _NPU40_LOGIC_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/errno.h>
#include <linux/limits.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <errno.h>
#include <limits.h>
#endif

#include "npu40_hw.h"

struct npu40_subsys_info {
	uint16_t minor;
	uint8_t major;
	uint8_t dram_type;
	uint8_t board_type;
	uint8_t product_type;
	uint8_t revision_number;
	uint8_t device_type;
	uint32_t dram_total_gib;
	uint32_t dram_banks;
};

enum npu40_mmap_region {
	NPU40_MMAP_INVALID = 0,
	NPU40_MMAP_BAR2_REG = 1,
	NPU40_MMAP_BAR4_SRAM = 2,
};

struct npu40_mmap_spec {
	enum npu40_mmap_region region;
	uint64_t bar_offset;
};

struct npu40_power_reading {
	int32_t power_mw;
	int32_t voltage_mv;
	int32_t current_ma;
};

/* Subsystem ID decoding and DRAM sizing */
void npu40_decode_subsys(uint16_t sub_vid, uint16_t sub_did,
			 struct npu40_subsys_info *out);

/* Upstream PCI bridge FNV-1a hash */
uint32_t npu40_upstream_hash(const uint8_t *devfns, size_t bridge_count,
			     uint8_t root_bus, uint32_t domain);

/* MMIO & mmap range checks */
int npu40_validate_mmap_range(uint64_t phys_addr, uint64_t length,
			      struct npu40_mmap_spec *spec);
int npu40_validate_rw_range(uint64_t phys_addr, size_t count,
			    struct npu40_mmap_spec *spec);

/* DMA range, bounds, chunking, and timeout arithmetic */
bool npu40_dma_phys_valid(uint64_t phy_addr, uint64_t byte_size,
			  uint32_t ddr_banks);
int npu40_dma_bounds_valid(uint64_t reg_size, uint32_t byte_offset,
			   uint64_t byte_size, uint64_t max_dma_bytes);
uint64_t npu40_dma_chunk_count(uint64_t seg_len);
uint32_t npu40_dma_desc_control(uint64_t chunk_len);
uint32_t npu40_dma_desc_next_l(uint64_t next_dma, bool is_last);
uint32_t npu40_dma_irq_timeout_ms(uint64_t byte_size);
uint32_t npu40_dma_clamp_poll_us(uint32_t requested_us);
uint64_t npu40_clamp_max_dma_bytes(uint64_t val, uint64_t page_size);
uint64_t npu40_dev_pin_quota_bytes(uint64_t total_ram_bytes);

/* Core topology and lock validation */
void npu40_core_topology(uint32_t seq, uint32_t *cluster, uint32_t *hw_core);
uint64_t npu40_core_base_phys(uint32_t seq);
uint32_t npu40_normalize_core_sel(uint8_t cores[10]);
void npu40_mask_to_core_sel(uint32_t mask, uint8_t cores[10]);
int npu40_validate_lock_req(uint32_t mask, uint32_t mode);
uint32_t npu40_select_grant_mask(uint32_t req_mask, uint32_t mode,
				 uint32_t avail_mask);

/* Firmware predicates and power sensor decoding */
bool npu40_fw_is_legacy(uint32_t fw_ver, uint32_t fw_patch);
bool npu40_fw_supports_power(uint32_t fw_ver);
bool npu40_fw_supports_irq(uint32_t fw_ver);
int npu40_decode_power_sensor(uint32_t reg0, uint32_t reg1,
			      struct npu40_power_reading *out,
			      uint16_t *mfg_id_out);
long npu40_mw_to_uw_clamped(int32_t mw);
int32_t npu40_fan_pct_to_pwm(uint32_t pct);

#endif /* _NPU40_LOGIC_H */

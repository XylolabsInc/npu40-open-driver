// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#include "npu40_logic.h"

#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

void npu40_decode_subsys(uint16_t sub_vid, uint16_t sub_did,
			 struct npu40_subsys_info *out)
{
	uint32_t word = (uint32_t)sub_vid | ((uint32_t)sub_did << 16);
	uint32_t gib;
	uint32_t banks;

	memset(out, 0, sizeof(*out));
	out->minor = (uint16_t)(word & 0x3FFU);
	out->major = (uint8_t)((word >> 10) & 0x3FU);
	out->dram_type = (uint8_t)((word >> 16) & 0x7U);
	out->board_type = (uint8_t)((word >> 19) & 0x7U);
	out->product_type = (uint8_t)((word >> 22) & 0x3U);
	out->revision_number = (uint8_t)((word >> 24) & 0xFU);
	out->device_type = (uint8_t)((word >> 28) & 0xFU);

	gib = 1U << (out->dram_type + 1U);
	banks = gib / 4U;
	if (banks < NPU40_DRAM_MIN_BANKS)
		banks = NPU40_DRAM_MIN_BANKS;
	if (banks > NPU40_DRAM_MAX_BANKS)
		banks = NPU40_DRAM_MAX_BANKS;

	out->dram_total_gib = gib;
	out->dram_banks = banks;
}

uint32_t npu40_upstream_hash(const uint8_t *devfns, size_t bridge_count,
			     uint8_t root_bus, uint32_t domain)
{
	static const uint32_t fnv_basis = 0x811C9DC5U;
	static const uint32_t fnv_prime = 0x01000193U;
	uint32_t h = fnv_basis;
	size_t i;

	if (!devfns || bridge_count < 3U)
		return 0U;

	/* Start 2 hops above the device (index 1) up to the root port. */
	for (i = 1U; i < bridge_count; i++) {
		h ^= (uint32_t)devfns[i];
		h *= fnv_prime;
	}

	h ^= (uint32_t)root_bus;
	h *= fnv_prime;

	for (i = 0U; i < 4U; i++) {
		h ^= (domain >> (i * 8U)) & 0xFFU;
		h *= fnv_prime;
	}

	return (h == 0U) ? 1U : h;
}

int npu40_validate_mmap_range(uint64_t phys_addr, uint64_t length,
			      struct npu40_mmap_spec *spec)
{
	uint64_t end;

	if (spec) {
		spec->region = NPU40_MMAP_INVALID;
		spec->bar_offset = 0;
	}

	if (length == 0ULL || phys_addr > UINT64_MAX - length)
		return -EINVAL;

	end = phys_addr + length;

	if (phys_addr >= NPU40_PHYS_REG_START && end <= NPU40_PHYS_REG_END) {
		if (spec) {
			spec->region = NPU40_MMAP_BAR2_REG;
			spec->bar_offset = NPU40_BAR2_REG_OFFSET +
					   (phys_addr - NPU40_PHYS_REG_START);
		}
		return 0;
	}

	if (phys_addr >= NPU40_PHYS_SRAM_START && end <= NPU40_PHYS_SRAM_END) {
		if (spec) {
			spec->region = NPU40_MMAP_BAR4_SRAM;
			spec->bar_offset = phys_addr - NPU40_PHYS_SRAM_START;
		}
		return 0;
	}

	return -EINVAL;
}

int npu40_validate_rw_range(uint64_t phys_addr, size_t count,
			    struct npu40_mmap_spec *spec)
{
	if (count != 4U || (phys_addr & 3ULL) != 0ULL)
		return -EINVAL;

	return npu40_validate_mmap_range(phys_addr, 4ULL, spec);
}

bool npu40_dma_phys_valid(uint64_t phy_addr, uint64_t byte_size,
			  uint32_t ddr_banks)
{
	uint64_t end;
	uint64_t dram_end;

	if (byte_size == 0ULL || phy_addr > UINT64_MAX - byte_size)
		return false;

	end = phy_addr + byte_size;

	if (phy_addr >= NPU40_PHYS_SRAM_START && end <= NPU40_PHYS_SRAM_END) {
		if (phy_addr < NPU40_DMA_DENY0_END && end > NPU40_DMA_DENY0_START)
			return false;
		if (phy_addr < NPU40_DMA_DENY1_END && end > NPU40_DMA_DENY1_START)
			return false;
		return true;
	}

	if (ddr_banks >= NPU40_DRAM_MIN_BANKS &&
	    ddr_banks <= NPU40_DRAM_MAX_BANKS) {
		dram_end = NPU40_PHYS_DRAM_START +
			   (uint64_t)ddr_banks * NPU40_DRAM_BANK_BYTES;
		if (phy_addr >= NPU40_PHYS_DRAM_START && end <= dram_end)
			return true;
	}

	return false;
}

int npu40_dma_bounds_valid(uint64_t reg_size, uint32_t byte_offset,
			   uint64_t byte_size, uint64_t max_dma_bytes)
{
	uint64_t off = (uint64_t)byte_offset;

	if (byte_size == 0ULL || byte_size > max_dma_bytes)
		return -EINVAL;
	if (off > UINT64_MAX - byte_size)
		return -EINVAL;
	if (off + byte_size > reg_size)
		return -EINVAL;

	return 0;
}

uint64_t npu40_dma_chunk_count(uint64_t seg_len)
{
	if (seg_len == 0ULL)
		return 0ULL;

	return ((seg_len - 1ULL) / NPU40_DMA_MAX_CHUNK) + 1ULL;
}

uint32_t npu40_dma_desc_control(uint64_t chunk_len)
{
	/* Rev2: length in [23:0] (full 16 MiB = 0), valid tag in bit 31. */
	return (uint32_t)(chunk_len & 0x00FFFFFFULL) | NPU40_DMA_DESC_CTRL_VALID;
}

uint32_t npu40_dma_desc_next_l(uint64_t next_dma, bool is_last)
{
	if (is_last)
		return NPU40_DMA_DESC_NEXT_FLAGS | NPU40_DMA_DESC_NEXT_LAST;

	return ((uint32_t)next_dma & 0xFFFFFFE0U) | NPU40_DMA_DESC_NEXT_FLAGS;
}

uint32_t npu40_dma_irq_timeout_ms(uint64_t byte_size)
{
	uint64_t ms = 5000ULL + 50ULL * (byte_size >> 20);

	if (ms > 60000ULL)
		return 60000U;
	return (uint32_t)ms;
}

uint32_t npu40_dma_clamp_poll_us(uint32_t requested_us)
{
	if (requested_us == 0U)
		return NPU40_DMA_DEFAULT_POLL_US;
	if (requested_us > NPU40_DMA_MAX_POLL_US)
		return NPU40_DMA_MAX_POLL_US;
	return requested_us;
}

uint64_t npu40_clamp_max_dma_bytes(uint64_t val, uint64_t page_size)
{
	if (page_size == 0ULL)
		page_size = 4096ULL;
	if (val < page_size)
		return page_size;
	if (val > NPU40_DMA_MAX_CAP_BYTES)
		return NPU40_DMA_MAX_CAP_BYTES;
	return val;
}

uint64_t npu40_dev_pin_quota_bytes(uint64_t total_ram_bytes)
{
	uint64_t quarter = total_ram_bytes / 4ULL;

	if (quarter < NPU40_DMA_DEV_MIN_QUOTA_BYTES)
		return NPU40_DMA_DEV_MIN_QUOTA_BYTES;
	return quarter;
}

void npu40_core_topology(uint32_t seq, uint32_t *cluster, uint32_t *hw_core)
{
	uint32_t idx = seq % 5U;

	if (cluster)
		*cluster = seq / 5U;
	if (hw_core)
		*hw_core = (idx == 0U) ? 8U : (idx - 1U);
}

uint64_t npu40_core_base_phys(uint32_t seq)
{
	uint32_t cl = 0;
	uint32_t hw = 0;

	npu40_core_topology(seq, &cl, &hw);
	return NPU40_PHYS_REG_START + ((uint64_t)cl * 0x1000ULL) +
	       ((uint64_t)hw * 0x100ULL);
}

uint32_t npu40_normalize_core_sel(uint8_t cores[10])
{
	uint32_t mask = 0U;
	uint32_t i;

	for (i = 0U; i < 10U; i++) {
		if (cores[i] != 0U) {
			cores[i] = 1U;
			mask |= (1U << i);
		} else {
			cores[i] = 0U;
		}
	}

	return mask;
}

void npu40_mask_to_core_sel(uint32_t mask, uint8_t cores[10])
{
	uint32_t i;

	for (i = 0U; i < 10U; i++)
		cores[i] = (mask & (1U << i)) ? 1U : 0U;
}

int npu40_validate_lock_req(uint32_t mask, uint32_t mode)
{
	if ((mask & ~NPU40_CORE_MASK_ALL) != 0U)
		return -EINVAL;

	switch (mode) {
	case 0U: /* Single */
		if ((mask & NPU40_CORE_MASK_GLOBALS) != 0U)
			return -EINVAL;
		if (mask == 0U)
			return -EINVAL;
		return 0;

	case 1U: /* Cluster */ {
		uint32_t cl0 = mask & NPU40_CORE_MASK_CL0;
		uint32_t cl1 = mask & NPU40_CORE_MASK_CL1;

		if ((mask & NPU40_CORE_MASK_GLOBALS) == 0U)
			return -EINVAL;
		if (cl0 != 0U && cl0 != NPU40_CORE_MASK_CL0)
			return -EINVAL;
		if (cl1 != 0U && cl1 != NPU40_CORE_MASK_CL1)
			return -EINVAL;
		return 0;
	}

	case 2U: /* All */
		if (mask != NPU40_CORE_MASK_ALL)
			return -EINVAL;
		return 0;

	default:
		return -EINVAL;
	}
}

uint32_t npu40_select_grant_mask(uint32_t req_mask, uint32_t mode,
				 uint32_t avail_mask)
{
	uint32_t eligible = req_mask & avail_mask & NPU40_CORE_MASK_ALL;
	uint32_t i;

	switch (mode) {
	case 0U: /* Single */
		eligible &= ~NPU40_CORE_MASK_GLOBALS;
		for (i = 0U; i < 10U; i++) {
			if (eligible & (1U << i))
				return (1U << i);
		}
		return 0U;

	case 1U: /* Cluster */
		if ((eligible & NPU40_CORE_MASK_CL0) == NPU40_CORE_MASK_CL0)
			return NPU40_CORE_MASK_CL0;
		if ((eligible & NPU40_CORE_MASK_CL1) == NPU40_CORE_MASK_CL1)
			return NPU40_CORE_MASK_CL1;
		return 0U;

	case 2U: /* All */
		if (eligible == NPU40_CORE_MASK_ALL)
			return NPU40_CORE_MASK_ALL;
		return 0U;

	default:
		return 0U;
	}
}

bool npu40_fw_is_legacy(uint32_t fw_ver, uint32_t fw_patch)
{
	if (fw_ver < NPU40_FW_VER_MODERN_BASE)
		return true;
	if (fw_ver == NPU40_FW_VER_MODERN_BASE &&
	    fw_patch < NPU40_FW_PATCH_MODERN_MIN)
		return true;
	return false;
}

bool npu40_fw_supports_power(uint32_t fw_ver)
{
	return fw_ver >= NPU40_FW_VER_PWR_MIN;
}

bool npu40_fw_supports_irq(uint32_t fw_ver)
{
	return fw_ver >= NPU40_FW_VER_IRQ_MIN;
}

int npu40_decode_power_sensor(uint32_t reg0, uint32_t reg1,
			      struct npu40_power_reading *out,
			      uint16_t *mfg_id_out)
{
	uint16_t power_raw = (uint16_t)(reg0 & 0xFFFFU);
	uint16_t voltage_raw = (uint16_t)(reg0 >> 16);
	uint16_t current_raw = (uint16_t)(reg1 & 0xFFFFU);
	uint16_t mfg_id = (uint16_t)(reg1 >> 16);

	if (mfg_id_out)
		*mfg_id_out = mfg_id;
	if (!out)
		return -EINVAL;

	memset(out, 0, sizeof(*out));

	if (mfg_id == 0U)
		return 0;

	switch (mfg_id) {
	case 0x5449U:
		out->power_mw = (int32_t)((uint32_t)power_raw * 25U);
		out->voltage_mv = (int32_t)(((uint32_t)voltage_raw * 125U) / 100U);
		out->current_ma = (int32_t)current_raw;
		return 0;

	case 0x2586U:
		out->power_mw = (int32_t)((uint32_t)power_raw * 500U);
		out->voltage_mv = (int32_t)voltage_raw;
		out->current_ma = (int32_t)((uint32_t)current_raw * 250U);
		return 0;

	case 0x2260U:
		out->power_mw = (int32_t)(((uint64_t)voltage_raw *
					   (uint64_t)current_raw * 4595ULL) /
					  10000000ULL);
		out->voltage_mv = (int32_t)(((uint32_t)voltage_raw * 125U) / 100U);
		out->current_ma = (int32_t)(((uint32_t)current_raw * 3676U) / 10000U);
		return 0;

	case 0xA480U: {
		uint32_t v = (uint32_t)(voltage_raw >> 4);
		uint32_t c = (uint32_t)(current_raw >> 4);

		out->power_mw = (int32_t)(((uint64_t)v * (uint64_t)c * 15058ULL) /
					  100000ULL);
		out->voltage_mv = (int32_t)((v * 256U) / 10U);
		out->current_ma = (int32_t)((c * 5882U) / 1000U);
		return 0;
	}

	case 0xA700U: {
		int32_t mv = (int32_t)(((uint32_t)voltage_raw * 3125U) / 1000U);
		int32_t c_signed = (int32_t)(int16_t)current_raw;
		int32_t ma = (c_signed * 480) / 1000;

		if (ma < 0)
			ma = 0;
		out->voltage_mv = mv;
		out->current_ma = ma;
		out->power_mw = (int32_t)(((uint64_t)(uint32_t)mv *
					   (uint64_t)(uint32_t)ma) / 1000ULL);
		return 0;
	}

	case 0x49D2U:
		out->power_mw = (int32_t)(((uint64_t)voltage_raw *
					   (uint64_t)current_raw) / 10ULL);
		out->voltage_mv = (int32_t)voltage_raw;
		out->current_ma = (int32_t)((uint32_t)current_raw * 100U);
		return 0;

	case 0x546EU: {
		int32_t mant = (int32_t)(current_raw & 0x7FFU);
		int32_t exp = (int32_t)((current_raw >> 11) & 0x1FU);
		int32_t ma = 0;
		uint64_t pw;

		if (mant & 0x400)
			mant -= 0x800;
		if (exp & 0x10)
			exp -= 0x20;

		if (mant > 0) {
			uint64_t val = (uint64_t)(uint32_t)mant * 1000ULL;

			if (exp < 0) {
				uint32_t sh = (uint32_t)(-exp);

				val = (sh >= 64U) ? 0ULL : (val >> sh);
			} else if (exp < 16) {
				val <<= (uint32_t)exp;
			} else {
				val = (uint64_t)INT_MAX;
			}

			if (val > (uint64_t)INT_MAX)
				val = (uint64_t)INT_MAX;
			ma = (int32_t)val;
		}

		pw = ((uint64_t)voltage_raw * (uint64_t)(uint32_t)ma) / 1000ULL;
		if (pw > (uint64_t)INT_MAX)
			pw = (uint64_t)INT_MAX;

		out->voltage_mv = (int32_t)voltage_raw;
		out->current_ma = ma;
		out->power_mw = (int32_t)pw;
		return 0;
	}

	default:
		return -EOPNOTSUPP;
	}
}

long npu40_mw_to_uw_clamped(int32_t mw)
{
	if (mw <= 0)
		return 0;
#if __SIZEOF_LONG__ < 8
	if ((long)mw > LONG_MAX / 1000L)
		return LONG_MAX;
#endif
	return (long)mw * 1000L;
}

int32_t npu40_fan_pct_to_pwm(uint32_t pct)
{
	uint32_t pwm;

	if (pct > 100U)
		pct = 100U;
	pwm = (pct * 255U) / 100U;
	if (pwm > 255U)
		pwm = 255U;
	return (int32_t)pwm;
}

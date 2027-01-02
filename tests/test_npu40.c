// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "npu40_open_uapi.h"
#include "npu40_hw.h"
#include "npu40_logic.h"
#include "npu40_ddr.h"

static int g_failures;

#define EXPECT_TRUE(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		g_failures++; \
	} \
} while (0)

#define EXPECT_EQ_U64(got, want) do { \
	uint64_t _g = (uint64_t)(got); \
	uint64_t _w = (uint64_t)(want); \
	if (_g != _w) { \
		fprintf(stderr, "FAIL %s:%d: %s == 0x%llx, expected 0x%llx\n", \
			__FILE__, __LINE__, #got, \
			(unsigned long long)_g, (unsigned long long)_w); \
		g_failures++; \
	} \
} while (0)

#define EXPECT_EQ_I64(got, want) do { \
	int64_t _g = (int64_t)(got); \
	int64_t _w = (int64_t)(want); \
	if (_g != _w) { \
		fprintf(stderr, "FAIL %s:%d: %s == %lld, expected %lld\n", \
			__FILE__, __LINE__, #got, \
			(long long)_g, (long long)_w); \
		g_failures++; \
	} \
} while (0)

static void test_uapi_abi(void)
{
	EXPECT_EQ_U64(sizeof(struct npu40_driver_info), 128);
	EXPECT_EQ_U64(offsetof(struct npu40_driver_info, pcie), 0x10);
	EXPECT_EQ_U64(offsetof(struct npu40_driver_info, driver), 0x20);
	EXPECT_EQ_U64(offsetof(struct npu40_driver_info, slot), 0x40);
	EXPECT_EQ_U64(offsetof(struct npu40_driver_info, slot[4]), 0x50);
	EXPECT_EQ_U64(offsetof(struct npu40_driver_info, reserved), 0x54);

	EXPECT_EQ_U64(sizeof(struct npu40_core_sel), 10);
	EXPECT_EQ_U64(sizeof(struct npu40_core_lock), 32);
	EXPECT_EQ_U64(offsetof(struct npu40_core_lock, mode), 0x0C);
	EXPECT_EQ_U64(offsetof(struct npu40_core_lock, last_lock_count), 0x10);
	EXPECT_EQ_U64(offsetof(struct npu40_core_lock, current_lock_count), 0x18);

	EXPECT_EQ_U64(sizeof(struct npu40_core_wait), 24);
	EXPECT_EQ_U64(offsetof(struct npu40_core_wait, timeout_ms), 0x10);

	EXPECT_EQ_U64(sizeof(struct npu40_core_cq), 16);
	EXPECT_EQ_U64(offsetof(struct npu40_core_cq, cq_value), 0x0C);

	EXPECT_EQ_U64(sizeof(struct npu40_snap_res), 24);
	EXPECT_EQ_U64(offsetof(struct npu40_snap_res, pid), 0x08);
	EXPECT_EQ_U64(offsetof(struct npu40_snap_res, infer_count), 0x0C);
	EXPECT_EQ_U64(offsetof(struct npu40_snap_res, mem_used), 0x10);

	EXPECT_EQ_U64(sizeof(struct npu40_ddr_req), 32);
	EXPECT_EQ_U64(sizeof(struct npu40_dma_mem), 32);
	EXPECT_EQ_U64(sizeof(struct npu40_dma_job), 40);
	EXPECT_EQ_U64(sizeof(struct npu40_fast_info), 72);
	EXPECT_EQ_U64(offsetof(struct npu40_fast_info, max_dma_bytes), 0x34);
	EXPECT_EQ_U64(sizeof(struct npu40_dma_poll), 40);
	EXPECT_EQ_U64(sizeof(struct npu40_cq_op), 16);
	EXPECT_EQ_U64(sizeof(struct npu40_cq_batch), 528);
	EXPECT_EQ_U64(sizeof(struct npu40_sg_desc), 32);
	EXPECT_EQ_U64(offsetof(struct npu40_sg_desc, src_l), 0x00);
	EXPECT_EQ_U64(offsetof(struct npu40_sg_desc, dst_l), 0x08);
	EXPECT_EQ_U64(offsetof(struct npu40_sg_desc, next_l), 0x10);
	EXPECT_EQ_U64(offsetof(struct npu40_sg_desc, control), 0x18);
	EXPECT_EQ_U64(offsetof(struct npu40_sg_desc, status), 0x1C);
	EXPECT_EQ_U64(NPU40_PCI_DEVICE_ID, 0x0002U);
	EXPECT_EQ_U64(NPU40_CCTRL_STOP, 0x01U);
	EXPECT_EQ_U64(NPU40_CCTRL_DIRECT_LAUNCH, 0x04U);
	EXPECT_EQ_U64(NPU40_CCTRL_SOFT_RESET, 0x10U);
	EXPECT_EQ_U64(NPU40_CCTRL_CQ_LAUNCH, 0x40U);
	EXPECT_EQ_U64(NPU40_CQ_HEADER_W0, 0xA2U);
	EXPECT_EQ_U64(NPU40_CQ_HEADER_W1, 0x52U);
	EXPECT_EQ_U64(NPU40_CQ_TRAILER_W3, 0x02U);

	/* Exact hex ioctl codes */
	EXPECT_EQ_U64(NPU40_IOC_DRIVER_INFO, 0x80804101U);
	EXPECT_EQ_U64(NPU40_IOC_POST_INFER, 0x400a4104U);
	EXPECT_EQ_U64(NPU40_IOC_WAIT_DONE, 0x40184105U);
	EXPECT_EQ_U64(NPU40_IOC_GET_TEMP, 0x00004107U);
	EXPECT_EQ_U64(NPU40_IOC_GET_CLK_NPU, 0x00004108U);
	EXPECT_EQ_U64(NPU40_IOC_GET_CLK_NOC, 0x00004109U);
	EXPECT_EQ_U64(NPU40_IOC_GET_CRC, 0x0000410bU);
	EXPECT_EQ_U64(NPU40_IOC_GET_PWR_TOTAL, 0x0000410eU);
	EXPECT_EQ_U64(NPU40_IOC_GET_CURR_TOTAL, 0x0000410fU);
	EXPECT_EQ_U64(NPU40_IOC_GET_PWR_EXTRA, 0x00004110U);
	EXPECT_EQ_U64(NPU40_IOC_GET_CURR_EXTRA, 0x00004111U);
	EXPECT_EQ_U64(NPU40_IOC_POST_INFER_CQ, 0x40104118U);
	EXPECT_EQ_U64(NPU40_IOC_GET_FD_COUNT, 0x00004119U);
	EXPECT_EQ_U64(NPU40_IOC_GET_VOLT_EXTRA, 0x0000411eU);
	EXPECT_EQ_U64(NPU40_IOC_GET_VOLT_TOTAL, 0x0000411fU);
	EXPECT_EQ_U64(NPU40_IOC_GET_FAN_DUTY, 0x00004120U);
	EXPECT_EQ_U64(NPU40_IOC_LOCK_CORES, 0xc0204121U);
	EXPECT_EQ_U64(NPU40_IOC_UNLOCK_CORES, 0x400a4122U);
	EXPECT_EQ_U64(NPU40_IOC_ALLOC_DDR, 0xc0204123U);
	EXPECT_EQ_U64(NPU40_IOC_FREE_DDR, 0x40204124U);
	EXPECT_EQ_U64(NPU40_IOC_SNAP_CAPTURE, 0x00004125U);
	EXPECT_EQ_U64(NPU40_IOC_SNAP_RELEASE, 0x00004126U);
	EXPECT_EQ_U64(NPU40_IOC_SNAP_READ, 0x80184127U);
	EXPECT_EQ_U64(NPU40_IOC_GET_TEMP_MISC, 0x00004128U);
	EXPECT_EQ_U64(NPU40_IOC_GET_CHIP_ID, 0x00004129U);
	EXPECT_EQ_U64(NPU40_IOC_DMA_ALLOC, 0x4020412aU);
	EXPECT_EQ_U64(NPU40_IOC_DMA_FREE, 0x4020412bU);
	EXPECT_EQ_U64(NPU40_IOC_DMA_XFER, 0x4028412cU);
	EXPECT_EQ_U64(NPU40_IOC_FAST_INFO, 0x80484180U);
	EXPECT_EQ_U64(NPU40_IOC_DMA_POLL, 0x40284181U);
	EXPECT_EQ_U64(NPU40_IOC_SUBMIT_BATCH, 0xc2104182U);
}

static void test_mmap_and_rw_ranges(void)
{
	struct npu40_mmap_spec spec;

	/* Valid BAR2 register window */
	EXPECT_EQ_I64(npu40_validate_mmap_range(0x10302000ULL, 4096ULL, &spec), 0);
	EXPECT_EQ_I64(spec.region, NPU40_MMAP_BAR2_REG);
	EXPECT_EQ_U64(spec.bar_offset, 0x0FC12000ULL);

	EXPECT_EQ_I64(npu40_validate_mmap_range(0x10300000ULL, 0x10000ULL, &spec), 0);
	EXPECT_EQ_I64(spec.region, NPU40_MMAP_BAR2_REG);
	EXPECT_EQ_U64(spec.bar_offset, 0x0FC10000ULL);

	/* Valid BAR4 SRAM window */
	EXPECT_EQ_I64(npu40_validate_mmap_range(0x100000000ULL, 0x20000000ULL, &spec), 0);
	EXPECT_EQ_I64(spec.region, NPU40_MMAP_BAR4_SRAM);
	EXPECT_EQ_U64(spec.bar_offset, 0ULL);

	EXPECT_EQ_I64(npu40_validate_mmap_range(0x11FFF0000ULL, 0x10000ULL, &spec), 0);
	EXPECT_EQ_I64(spec.region, NPU40_MMAP_BAR4_SRAM);
	EXPECT_EQ_U64(spec.bar_offset, 0x1FFF0000ULL);

	/* Invalid ranges: zero, overflow, BAR0, DRAM, straddling boundaries */
	EXPECT_EQ_I64(npu40_validate_mmap_range(0x10300000ULL, 0ULL, &spec), -EINVAL);
	EXPECT_EQ_I64(npu40_validate_mmap_range(0x1030F000ULL, 0x2000ULL, &spec), -EINVAL);
	EXPECT_EQ_I64(npu40_validate_mmap_range(0x0ULL, 0x1000ULL, &spec), -EINVAL);
	EXPECT_EQ_I64(npu40_validate_mmap_range(0x800000000ULL, 0x1000ULL, &spec), -EINVAL);
	EXPECT_EQ_I64(npu40_validate_mmap_range(UINT64_MAX - 15ULL, 32ULL, &spec), -EINVAL);

	/* pread/pwrite 4-byte aligned validation */
	EXPECT_EQ_I64(npu40_validate_rw_range(0x1030207CULL, 4, &spec), 0);
	EXPECT_EQ_U64(spec.bar_offset, 0x0FC1207CULL);
	EXPECT_EQ_I64(npu40_validate_rw_range(0x1030207EULL, 4, &spec), -EINVAL);
	EXPECT_EQ_I64(npu40_validate_rw_range(0x1030207CULL, 8, &spec), -EINVAL);
	EXPECT_EQ_I64(npu40_validate_rw_range(0x1030207CULL, 2, &spec), -EINVAL);
}

static void test_dma_ranges_and_math(void)
{
	/* Valid SRAM outside refused sub-ranges */
	EXPECT_TRUE(npu40_dma_phys_valid(0x100000000ULL, 0x09000000ULL, 4));
	EXPECT_TRUE(npu40_dma_phys_valid(0x10A000000ULL, 0x0F000000ULL, 4));
	EXPECT_TRUE(npu40_dma_phys_valid(0x11A000000ULL, 0x06000000ULL, 4));

	/* Refused SRAM sub-ranges: exact, edge overlap, spanning */
	EXPECT_TRUE(!npu40_dma_phys_valid(0x109000000ULL, 4ULL, 4));
	EXPECT_TRUE(!npu40_dma_phys_valid(0x108FFFFFCULL, 8ULL, 4));
	EXPECT_TRUE(!npu40_dma_phys_valid(0x109FFFFFCULL, 8ULL, 4));
	EXPECT_TRUE(!npu40_dma_phys_valid(0x108000000ULL, 0x03000000ULL, 4));
	EXPECT_TRUE(!npu40_dma_phys_valid(0x119000000ULL, 0x01000000ULL, 4));
	EXPECT_TRUE(!npu40_dma_phys_valid(0x118FFFFF0ULL, 32ULL, 4));
	EXPECT_TRUE(!npu40_dma_phys_valid(0x119FFFFF0ULL, 32ULL, 4));

	/* DRAM window checks */
	EXPECT_TRUE(npu40_dma_phys_valid(0x800000000ULL, 0x100000000ULL, 4));
	EXPECT_TRUE(npu40_dma_phys_valid(0xB00000000ULL, 0x100000000ULL, 4));
	EXPECT_TRUE(!npu40_dma_phys_valid(0xC00000000ULL, 4096ULL, 4));
	EXPECT_TRUE(npu40_dma_phys_valid(0xF00000000ULL, 0x100000000ULL, 8));
	EXPECT_TRUE(!npu40_dma_phys_valid(0x1000000000ULL, 4096ULL, 8));
	EXPECT_TRUE(!npu40_dma_phys_valid(0x10300000ULL, 4096ULL, 4));
	EXPECT_TRUE(!npu40_dma_phys_valid(0x800000000ULL, 0ULL, 4));
	EXPECT_TRUE(!npu40_dma_phys_valid(UINT64_MAX - 10ULL, 100ULL, 4));

	/* Host offset/size bounds */
	EXPECT_EQ_I64(npu40_dma_bounds_valid(4096ULL, 0U, 4096ULL, 1ULL << 28), 0);
	EXPECT_EQ_I64(npu40_dma_bounds_valid(4096ULL, 1024U, 3072ULL, 1ULL << 28), 0);
	EXPECT_EQ_I64(npu40_dma_bounds_valid(4096ULL, 1024U, 3073ULL, 1ULL << 28), -EINVAL);
	EXPECT_EQ_I64(npu40_dma_bounds_valid(4096ULL, 0U, 0ULL, 1ULL << 28), -EINVAL);
	EXPECT_EQ_I64(npu40_dma_bounds_valid(1ULL << 30, 0U, (1ULL << 28) + 1ULL, 1ULL << 28), -EINVAL);
	EXPECT_EQ_I64(npu40_dma_bounds_valid(UINT64_MAX, 100U, UINT64_MAX - 50ULL, UINT64_MAX), -EINVAL);

	/* SG chunking and descriptor encoding */
	EXPECT_EQ_U64(npu40_dma_chunk_count(0), 0);
	EXPECT_EQ_U64(npu40_dma_chunk_count(1), 1);
	EXPECT_EQ_U64(npu40_dma_chunk_count(NPU40_DMA_MAX_CHUNK), 1);
	EXPECT_EQ_U64(npu40_dma_chunk_count(NPU40_DMA_MAX_CHUNK + 1), 2);
	EXPECT_EQ_U64(npu40_dma_chunk_count(NPU40_DMA_MAX_CHUNK * 3), 3);

	EXPECT_EQ_U64(npu40_dma_desc_control(4096), 4096U | NPU40_DMA_DESC_CTRL_VALID);
	EXPECT_EQ_U64(npu40_dma_desc_control(NPU40_DMA_MAX_CHUNK), NPU40_DMA_DESC_CTRL_VALID);
	EXPECT_EQ_U64(npu40_dma_desc_next_l(0x123456E0ULL, false), 0x123456E2U);
	EXPECT_EQ_U64(npu40_dma_desc_next_l(0x123456E0ULL, true), 0x03U);

	/* Timeout and quota arithmetic */
	EXPECT_EQ_U64(npu40_dma_irq_timeout_ms(4096), 5000U);
	EXPECT_EQ_U64(npu40_dma_irq_timeout_ms(100ULL << 20), 10000U);
	EXPECT_EQ_U64(npu40_dma_irq_timeout_ms(2000ULL << 20), 60000U);

	EXPECT_EQ_U64(npu40_dma_clamp_poll_us(0), 20000U);
	EXPECT_EQ_U64(npu40_dma_clamp_poll_us(5000), 5000U);
	EXPECT_EQ_U64(npu40_dma_clamp_poll_us(500000), 100000U);

	EXPECT_EQ_U64(npu40_clamp_max_dma_bytes(100, 4096), 4096ULL);
	EXPECT_EQ_U64(npu40_clamp_max_dma_bytes(1ULL << 31, 4096), 1ULL << 30);
	EXPECT_EQ_U64(npu40_dev_pin_quota_bytes(512ULL << 20), 256ULL << 20);
	EXPECT_EQ_U64(npu40_dev_pin_quota_bytes(64ULL << 30), 16ULL << 30);
}

static void test_subsys_and_hash(void)
{
	struct npu40_subsys_info info;
	uint8_t devfns2[2] = { 0x00, 0x08 };
	uint8_t devfns3[3] = { 0x00, 0x08, 0x10 };
	uint32_t h1, h2;

	/* dram_type=3 => 1<<(3+1)=16 GiB => 4 banks */
	npu40_decode_subsys(0x0401U, 0x1233U, &info);
	EXPECT_EQ_U64(info.minor, 1U);
	EXPECT_EQ_U64(info.major, 1U);
	EXPECT_EQ_U64(info.dram_type, 3U);
	EXPECT_EQ_U64(info.board_type, 6U);
	EXPECT_EQ_U64(info.product_type, 0U);
	EXPECT_EQ_U64(info.revision_number, 2U);
	EXPECT_EQ_U64(info.device_type, 1U);
	EXPECT_EQ_U64(info.dram_total_gib, 16U);
	EXPECT_EQ_U64(info.dram_banks, 4U);

	/* dram_type=0 => 2 GiB => clamped to 1 bank */
	npu40_decode_subsys(0x0000U, 0x0000U, &info);
	EXPECT_EQ_U64(info.dram_total_gib, 2U);
	EXPECT_EQ_U64(info.dram_banks, 1U);

	/* dram_type=7 => 256 GiB => clamped to 8 banks */
	npu40_decode_subsys(0x0000U, 0x0007U, &info);
	EXPECT_EQ_U64(info.dram_banks, 8U);

	EXPECT_EQ_U64(npu40_upstream_hash(devfns2, 2, 0x01, 0), 0U);
	h1 = npu40_upstream_hash(devfns3, 3, 0x01, 0);
	h2 = npu40_upstream_hash(devfns3, 3, 0x01, 1);
	EXPECT_TRUE(h1 != 0U);
	EXPECT_TRUE(h1 != h2);
}

static void test_cores_and_locks(void)
{
	uint32_t cl, hw;
	uint8_t sel[10] = { 0, 5, 0, 0, 0, 0, 2, 0, 0, 0 };
	uint32_t mask;

	npu40_core_topology(0, &cl, &hw);
	EXPECT_EQ_U64(cl, 0);
	EXPECT_EQ_U64(hw, 8);
	EXPECT_EQ_U64(npu40_core_base_phys(0), 0x10300800ULL);

	npu40_core_topology(1, &cl, &hw);
	EXPECT_EQ_U64(cl, 0);
	EXPECT_EQ_U64(hw, 0);
	EXPECT_EQ_U64(npu40_core_base_phys(1), 0x10300000ULL);

	npu40_core_topology(5, &cl, &hw);
	EXPECT_EQ_U64(cl, 1);
	EXPECT_EQ_U64(hw, 8);
	EXPECT_EQ_U64(npu40_core_base_phys(5), 0x10301800ULL);

	npu40_core_topology(9, &cl, &hw);
	EXPECT_EQ_U64(cl, 1);
	EXPECT_EQ_U64(hw, 3);
	EXPECT_EQ_U64(npu40_core_base_phys(9), 0x10301300ULL);

	mask = npu40_normalize_core_sel(sel);
	EXPECT_EQ_U64(mask, (1U << 1) | (1U << 6));
	EXPECT_EQ_U64(sel[1], 1);
	EXPECT_EQ_U64(sel[6], 1);

	/* Single mode */
	EXPECT_EQ_I64(npu40_validate_lock_req(0x3DE, NPU40_LOCK_MODE_SINGLE), 0);
	EXPECT_EQ_I64(npu40_validate_lock_req(0x001, NPU40_LOCK_MODE_SINGLE), -EINVAL);
	EXPECT_EQ_I64(npu40_validate_lock_req(0x020, NPU40_LOCK_MODE_SINGLE), -EINVAL);
	EXPECT_EQ_I64(npu40_validate_lock_req(0x000, NPU40_LOCK_MODE_SINGLE), -EINVAL);

	/* Cluster mode */
	EXPECT_EQ_I64(npu40_validate_lock_req(0x01F, NPU40_LOCK_MODE_CLUSTER), 0);
	EXPECT_EQ_I64(npu40_validate_lock_req(0x3E0, NPU40_LOCK_MODE_CLUSTER), 0);
	EXPECT_EQ_I64(npu40_validate_lock_req(0x3FF, NPU40_LOCK_MODE_CLUSTER), 0);
	EXPECT_EQ_I64(npu40_validate_lock_req(0x00F, NPU40_LOCK_MODE_CLUSTER), -EINVAL);
	EXPECT_EQ_I64(npu40_validate_lock_req(0x01E, NPU40_LOCK_MODE_CLUSTER), -EINVAL);

	/* All mode */
	EXPECT_EQ_I64(npu40_validate_lock_req(0x3FF, NPU40_LOCK_MODE_ALL), 0);
	EXPECT_EQ_I64(npu40_validate_lock_req(0x01F, NPU40_LOCK_MODE_ALL), -EINVAL);

	/* Grant selection */
	EXPECT_EQ_U64(npu40_select_grant_mask(0x3DE, NPU40_LOCK_MODE_SINGLE, 0x3FC), 1U << 2);
	EXPECT_EQ_U64(npu40_select_grant_mask(0x3FF, NPU40_LOCK_MODE_CLUSTER, 0x3E0), 0x3E0);
	EXPECT_EQ_U64(npu40_select_grant_mask(0x3FF, NPU40_LOCK_MODE_ALL, 0x3FE), 0U);
	EXPECT_EQ_U64(npu40_select_grant_mask(0x3FF, NPU40_LOCK_MODE_ALL, 0x3FF), 0x3FF);
}

static void test_fw_and_power_sensors(void)
{
	struct npu40_power_reading r;
	uint16_t mfg = 0;

	EXPECT_TRUE(npu40_fw_is_legacy(0x00010001U, 0));
	EXPECT_TRUE(npu40_fw_is_legacy(0x00010002U, 3));
	EXPECT_TRUE(!npu40_fw_is_legacy(0x00010002U, 4));
	EXPECT_TRUE(!npu40_fw_is_legacy(0x00010003U, 0));
	EXPECT_TRUE(!npu40_fw_supports_power(0x00010000U));
	EXPECT_TRUE(npu40_fw_supports_power(0x00010001U));
	EXPECT_TRUE(!npu40_fw_supports_irq(0x0000000BU));
	EXPECT_TRUE(npu40_fw_supports_irq(0x0000000CU));

	/* mfg_id == 0 -> zeros */
	EXPECT_EQ_I64(npu40_decode_power_sensor(0x12345678U, 0x00001234U, &r, &mfg), 0);
	EXPECT_EQ_I64(r.power_mw, 0);
	EXPECT_EQ_U64(mfg, 0);

	/* Unknown non-zero mfg_id -> -EOPNOTSUPP */
	EXPECT_EQ_I64(npu40_decode_power_sensor(0, 0xBEEF0000U, &r, &mfg), -EOPNOTSUPP);
	EXPECT_EQ_U64(mfg, 0xBEEFU);

	/* 0x5449 */
	EXPECT_EQ_I64(npu40_decode_power_sensor((800U << 16) | 400U, (0x5449U << 16) | 1500U, &r, NULL), 0);
	EXPECT_EQ_I64(r.power_mw, 10000);
	EXPECT_EQ_I64(r.voltage_mv, 1000);
	EXPECT_EQ_I64(r.current_ma, 1500);

	/* 0x2586 */
	EXPECT_EQ_I64(npu40_decode_power_sensor((12000U << 16) | 20U, (0x2586U << 16) | 4U, &r, NULL), 0);
	EXPECT_EQ_I64(r.power_mw, 10000);
	EXPECT_EQ_I64(r.voltage_mv, 12000);
	EXPECT_EQ_I64(r.current_ma, 1000);

	/* 0x2260 */
	EXPECT_EQ_I64(npu40_decode_power_sensor((9600U << 16) | 0U, (0x2260U << 16) | 10000U, &r, NULL), 0);
	EXPECT_EQ_I64(r.voltage_mv, 12000);
	EXPECT_EQ_I64(r.current_ma, 3676);
	EXPECT_EQ_I64(r.power_mw, 44112);

	/* 0xA480 */
	EXPECT_EQ_I64(npu40_decode_power_sensor(((100U << 4) << 16), (0xA480U << 16) | (200U << 4), &r, NULL), 0);
	EXPECT_EQ_I64(r.voltage_mv, 2560);
	EXPECT_EQ_I64(r.current_ma, 1176);
	EXPECT_EQ_I64(r.power_mw, 3011);

	/* 0xA700 with negative current clamped to 0 */
	EXPECT_EQ_I64(npu40_decode_power_sensor((1000U << 16), (0xA700U << 16) | 0xFF00U, &r, NULL), 0);
	EXPECT_EQ_I64(r.voltage_mv, 3125);
	EXPECT_EQ_I64(r.current_ma, 0);
	EXPECT_EQ_I64(r.power_mw, 0);

	/* 0xA700 positive current */
	EXPECT_EQ_I64(npu40_decode_power_sensor((1000U << 16), (0xA700U << 16) | 1000U, &r, NULL), 0);
	EXPECT_EQ_I64(r.current_ma, 480);
	EXPECT_EQ_I64(r.power_mw, 1500);

	/* 0x49D2 */
	EXPECT_EQ_I64(npu40_decode_power_sensor((1000U << 16), (0x49D2U << 16) | 50U, &r, NULL), 0);
	EXPECT_EQ_I64(r.voltage_mv, 1000);
	EXPECT_EQ_I64(r.current_ma, 5000);
	EXPECT_EQ_I64(r.power_mw, 5000);

	/* 0x546E Linear11: exp=-2 (0x1E), mant=8 => 8 * 1000 >> 2 = 2000 mA */
	EXPECT_EQ_I64(npu40_decode_power_sensor((1200U << 16),
						(0x546EU << 16) | ((0x1EU << 11) | 8U),
						&r, NULL), 0);
	EXPECT_EQ_I64(r.voltage_mv, 1200);
	EXPECT_EQ_I64(r.current_ma, 2000);
	EXPECT_EQ_I64(r.power_mw, 2400);

	/* 0x546E Linear11 negative mantissa -> 0 */
	EXPECT_EQ_I64(npu40_decode_power_sensor((1200U << 16),
						(0x546EU << 16) | 0x07FFU,
						&r, NULL), 0);
	EXPECT_EQ_I64(r.current_ma, 0);
	EXPECT_EQ_I64(r.power_mw, 0);

	EXPECT_EQ_I64(npu40_mw_to_uw_clamped(-5), 0);
	EXPECT_EQ_I64(npu40_mw_to_uw_clamped(1500), 1500000L);
	EXPECT_EQ_I64(npu40_fan_pct_to_pwm(0), 0);
	EXPECT_EQ_I64(npu40_fan_pct_to_pwm(50), 127);
	EXPECT_EQ_I64(npu40_fan_pct_to_pwm(100), 255);
	EXPECT_EQ_I64(npu40_fan_pct_to_pwm(150), 255);
}

static void test_ddr_allocator(void)
{
	struct npu40_ddr_pool pool;
	uint64_t a1, a2, a3, a4, h1, h2, h3, h4;

	EXPECT_EQ_I64(npu40_ddr_pool_init(&pool, 0), -EINVAL);
	EXPECT_EQ_I64(npu40_ddr_pool_init(&pool, 9), -EINVAL);
	EXPECT_EQ_I64(npu40_ddr_pool_init(&pool, 4), 0);
	EXPECT_EQ_U64(pool.total_bytes, 16ULL << 30);
	EXPECT_EQ_U64(pool.free_bytes, 16ULL << 30);

	/* Size 0 rejected */
	EXPECT_EQ_I64(npu40_ddr_pool_alloc(&pool, 0, 0, 0, &a1, &h1), -EINVAL);

	/* Size > 1 bank (4 GiB) cannot fit in a single bank */
	EXPECT_EQ_I64(npu40_ddr_pool_alloc(&pool, 0, (4ULL << 30) + 4096ULL, 0, &a1, &h1), -ENOMEM);

	/* Carve three blocks in bank 0 */
	EXPECT_EQ_I64(npu40_ddr_pool_alloc(&pool, 0, 1ULL << 20, 12, &a1, &h1), 0);
	EXPECT_EQ_U64(a1, NPU40_PHYS_DRAM_START);
	EXPECT_TRUE(h1 != 0);

	EXPECT_EQ_I64(npu40_ddr_pool_alloc(&pool, 0, 2ULL << 20, 20, &a2, &h2), 0);
	EXPECT_EQ_U64(a2, NPU40_PHYS_DRAM_START + (1ULL << 20));
	EXPECT_TRUE(h2 != h1);

	EXPECT_EQ_I64(npu40_ddr_pool_alloc(&pool, 0, 1ULL << 20, 12, &a3, &h3), 0);
	EXPECT_EQ_U64(a3, NPU40_PHYS_DRAM_START + (3ULL << 20));

	/* Free middle block a2 (2 MiB hole) -> best-fit must pick this 2 MiB hole */
	EXPECT_EQ_I64(npu40_ddr_pool_free(&pool, a2, 2ULL << 20), 0);
	EXPECT_EQ_I64(npu40_ddr_pool_alloc(&pool, 0, 1ULL << 20, 12, &a4, &h4), 0);
	EXPECT_EQ_U64(a4, a2);

	/* Fixed allocation inside bank 1 and overlap rejection */
	EXPECT_EQ_I64(npu40_ddr_pool_alloc(&pool, NPU40_PHYS_DRAM_START + NPU40_DRAM_BANK_BYTES + 0x10000ULL,
					   0x20000ULL, 16, &a2, &h2), 0);
	EXPECT_EQ_U64(a2, NPU40_PHYS_DRAM_START + NPU40_DRAM_BANK_BYTES + 0x10000ULL);
	/* Overlapping fixed alloc -> -ENOMEM */
	EXPECT_EQ_I64(npu40_ddr_pool_alloc(&pool, a2 + 0x10000ULL, 0x10000ULL, 12, &h4, &h4), -ENOMEM);
	/* Misaligned fixed alloc -> -EINVAL */
	EXPECT_EQ_I64(npu40_ddr_pool_alloc(&pool, NPU40_PHYS_DRAM_START + 0x100ULL, 0x1000ULL, 12, &h4, &h4), -EINVAL);
	/* Bank-crossing fixed alloc -> -EINVAL */
	EXPECT_EQ_I64(npu40_ddr_pool_alloc(&pool, NPU40_PHYS_DRAM_START + NPU40_DRAM_BANK_BYTES - 0x1000ULL,
					   0x2000ULL, 12, &h4, &h4), -EINVAL);

	/* Free everything and verify complete coalescing */
	EXPECT_EQ_I64(npu40_ddr_pool_free(&pool, a1, 1ULL << 20), 0);
	EXPECT_EQ_I64(npu40_ddr_pool_free(&pool, a4, 1ULL << 20), 0);
	EXPECT_EQ_I64(npu40_ddr_pool_free(&pool, a3, 1ULL << 20), 0);
	EXPECT_EQ_I64(npu40_ddr_pool_free(&pool, a2, 0x20000ULL), 0);
	EXPECT_EQ_U64(pool.free_bytes, pool.total_bytes);

	/* Double free rejected */
	EXPECT_EQ_I64(npu40_ddr_pool_free(&pool, a1, 1ULL << 20), -EINVAL);

	/* Allocate full 4 GiB from all 4 banks, then 5th fails */
	for (uint32_t b = 0; b < 4; b++) {
		EXPECT_EQ_I64(npu40_ddr_pool_alloc(&pool, 0, NPU40_DRAM_BANK_BYTES, 30, &a1, &h1), 0);
		EXPECT_EQ_U64(a1, NPU40_PHYS_DRAM_START + (uint64_t)b * NPU40_DRAM_BANK_BYTES);
	}
	EXPECT_EQ_U64(pool.free_bytes, 0ULL);
	EXPECT_EQ_I64(npu40_ddr_pool_alloc(&pool, 0, 4096ULL, 12, &a1, &h1), -ENOMEM);

	for (uint32_t b = 0; b < 4; b++) {
		EXPECT_EQ_I64(npu40_ddr_pool_free(&pool,
						  NPU40_PHYS_DRAM_START +
							  (uint64_t)b * NPU40_DRAM_BANK_BYTES,
						  NPU40_DRAM_BANK_BYTES), 0);
	}
	EXPECT_EQ_U64(pool.free_bytes, pool.total_bytes);

	/* Verify single coalesced segment per bank */
	for (uint32_t b = 0; b < 4; b++) {
		EXPECT_TRUE(pool.banks[b].free_head != NULL);
		EXPECT_TRUE(pool.banks[b].free_head->next == NULL);
		EXPECT_EQ_U64(pool.banks[b].free_head->size, NPU40_DRAM_BANK_BYTES);
	}

	npu40_ddr_pool_destroy(&pool);
}

int main(void)
{
	test_uapi_abi();
	test_mmap_and_rw_ranges();
	test_dma_ranges_and_math();
	test_subsys_and_hash();
	test_cores_and_locks();
	test_fw_and_power_sensors();
	test_ddr_allocator();

	if (g_failures != 0) {
		fprintf(stderr, "FAILED: %d assertions failed\n", g_failures);
		return 1;
	}

	printf("PASS: all npu40 pure-logic and allocator tests passed\n");
	return 0;
}

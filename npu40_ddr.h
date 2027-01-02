/* SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0 */
/* Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc. */

#ifndef _NPU40_DDR_H
#define _NPU40_DDR_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/errno.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <errno.h>
#endif

#include "npu40_hw.h"

struct npu40_ddr_seg {
	uint64_t start;
	uint64_t size;
	struct npu40_ddr_seg *prev;
	struct npu40_ddr_seg *next;
};

struct npu40_ddr_bank {
	uint64_t base;
	uint64_t size;
	uint64_t free_bytes;
	struct npu40_ddr_seg *free_head;
};

struct npu40_ddr_pool {
	uint32_t num_banks;
	uint64_t total_bytes;
	uint64_t free_bytes;
	uint64_t next_handle;
	struct npu40_ddr_bank banks[NPU40_DRAM_MAX_BANKS];
};

int npu40_ddr_pool_init(struct npu40_ddr_pool *pool, uint32_t num_banks);
void npu40_ddr_pool_destroy(struct npu40_ddr_pool *pool);

int npu40_ddr_pool_alloc(struct npu40_ddr_pool *pool,
			 uint64_t req_addr, uint64_t byte_size,
			 uint32_t align_bits,
			 uint64_t *out_addr, uint64_t *out_handle);
int npu40_ddr_pool_free(struct npu40_ddr_pool *pool,
			uint64_t addr, uint64_t byte_size);

#endif /* _NPU40_DDR_H */

// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#include "npu40_ddr.h"

#ifdef __KERNEL__
#include <linux/slab.h>
#include <linux/string.h>
static inline struct npu40_ddr_seg *npu40_seg_alloc(void)
{
	return kzalloc(sizeof(struct npu40_ddr_seg), GFP_KERNEL);
}

static inline void npu40_seg_free(struct npu40_ddr_seg *seg)
{
	kfree(seg);
}
#else
#include <stdlib.h>
#include <string.h>
static inline struct npu40_ddr_seg *npu40_seg_alloc(void)
{
	return calloc(1, sizeof(struct npu40_ddr_seg));
}

static inline void npu40_seg_free(struct npu40_ddr_seg *seg)
{
	free(seg);
}
#endif

int npu40_ddr_pool_init(struct npu40_ddr_pool *pool, uint32_t num_banks)
{
	uint32_t i;

	if (!pool || num_banks < NPU40_DRAM_MIN_BANKS ||
	    num_banks > NPU40_DRAM_MAX_BANKS)
		return -EINVAL;

	memset(pool, 0, sizeof(*pool));
	pool->num_banks = num_banks;

	for (i = 0U; i < num_banks; i++) {
		struct npu40_ddr_bank *bank = &pool->banks[i];
		struct npu40_ddr_seg *seg = npu40_seg_alloc();

		if (!seg) {
			npu40_ddr_pool_destroy(pool);
			return -ENOMEM;
		}

		bank->base = NPU40_PHYS_DRAM_START +
			     (uint64_t)i * NPU40_DRAM_BANK_BYTES;
		bank->size = NPU40_DRAM_BANK_BYTES;
		bank->free_bytes = NPU40_DRAM_BANK_BYTES;
		seg->start = bank->base;
		seg->size = bank->size;
		bank->free_head = seg;

		pool->total_bytes += bank->size;
		pool->free_bytes += bank->size;
	}

	return 0;
}

void npu40_ddr_pool_destroy(struct npu40_ddr_pool *pool)
{
	uint32_t i;

	if (!pool)
		return;

	for (i = 0U; i < NPU40_DRAM_MAX_BANKS; i++) {
		struct npu40_ddr_seg *seg = pool->banks[i].free_head;

		while (seg) {
			struct npu40_ddr_seg *next = seg->next;

			npu40_seg_free(seg);
			seg = next;
		}
		pool->banks[i].free_head = NULL;
		pool->banks[i].free_bytes = 0;
	}

	pool->free_bytes = 0;
	pool->total_bytes = 0;
	pool->num_banks = 0;
}

static int npu40_ddr_carve(struct npu40_ddr_bank *bank,
			   struct npu40_ddr_seg *seg,
			   uint64_t alloc_start, uint64_t alloc_size)
{
	uint64_t alloc_end = alloc_start + alloc_size;
	uint64_t seg_end = seg->start + seg->size;
	uint64_t left_size = alloc_start - seg->start;
	uint64_t right_size = seg_end - alloc_end;

	if (left_size == 0ULL && right_size == 0ULL) {
		if (seg->prev)
			seg->prev->next = seg->next;
		else
			bank->free_head = seg->next;
		if (seg->next)
			seg->next->prev = seg->prev;
		npu40_seg_free(seg);
		return 0;
	}

	if (left_size > 0ULL && right_size == 0ULL) {
		seg->size = left_size;
		return 0;
	}

	if (left_size == 0ULL && right_size > 0ULL) {
		seg->start = alloc_end;
		seg->size = right_size;
		return 0;
	}

	{
		struct npu40_ddr_seg *right = npu40_seg_alloc();

		if (!right)
			return -ENOMEM;

		seg->size = left_size;
		right->start = alloc_end;
		right->size = right_size;
		right->prev = seg;
		right->next = seg->next;
		if (seg->next)
			seg->next->prev = right;
		seg->next = right;
		return 0;
	}
}

int npu40_ddr_pool_alloc(struct npu40_ddr_pool *pool,
			 uint64_t req_addr, uint64_t byte_size,
			 uint32_t align_bits,
			 uint64_t *out_addr, uint64_t *out_handle)
{
	uint32_t bits = align_bits & 0x1FU;
	uint64_t align = bits ? (1ULL << bits) : 1ULL;
	struct npu40_ddr_bank *chosen_bank = NULL;
	struct npu40_ddr_seg *chosen_seg = NULL;
	uint64_t chosen_addr = 0ULL;
	int ret;

	if (!pool || !out_addr || !out_handle || byte_size == 0ULL)
		return -EINVAL;
	if (pool->num_banks < NPU40_DRAM_MIN_BANKS ||
	    pool->num_banks > NPU40_DRAM_MAX_BANKS)
		return -EINVAL;

	if (req_addr != 0ULL) {
		uint64_t rel;
		uint64_t bank_idx;
		uint64_t req_end;
		struct npu40_ddr_bank *bank;
		struct npu40_ddr_seg *seg;

		if (align > 1ULL && (req_addr & (align - 1ULL)) != 0ULL)
			return -EINVAL;
		if (req_addr < NPU40_PHYS_DRAM_START ||
		    req_addr > UINT64_MAX - byte_size)
			return -EINVAL;

		rel = req_addr - NPU40_PHYS_DRAM_START;
		bank_idx = rel / NPU40_DRAM_BANK_BYTES;
		if (bank_idx >= pool->num_banks)
			return -EINVAL;

		bank = &pool->banks[bank_idx];
		req_end = req_addr + byte_size;
		if (req_end > bank->base + bank->size)
			return -EINVAL;

		for (seg = bank->free_head; seg; seg = seg->next) {
			if (seg->start > req_addr)
				break;
			if (seg->start <= req_addr &&
			    seg->start + seg->size >= req_end) {
				chosen_bank = bank;
				chosen_seg = seg;
				chosen_addr = req_addr;
				break;
			}
		}

		if (!chosen_seg)
			return -ENOMEM;
	} else {
		uint32_t b;
		uint64_t mask = align - 1ULL;

		if (byte_size > NPU40_DRAM_BANK_BYTES)
			return -ENOMEM;

		for (b = 0U; b < pool->num_banks; b++) {
			struct npu40_ddr_bank *bank = &pool->banks[b];
			struct npu40_ddr_seg *seg;

			if (bank->free_bytes < byte_size)
				continue;

			for (seg = bank->free_head; seg; seg = seg->next) {
				uint64_t aligned;
				uint64_t seg_end;

				if (seg->size < byte_size)
					continue;
				if (seg->start > UINT64_MAX - mask)
					continue;

				aligned = (seg->start + mask) & ~mask;
				seg_end = seg->start + seg->size;
				if (aligned > seg_end ||
				    seg_end - aligned < byte_size)
					continue;

				if (!chosen_seg || seg->size < chosen_seg->size) {
					chosen_bank = bank;
					chosen_seg = seg;
					chosen_addr = aligned;
				}
			}
		}

		if (!chosen_seg)
			return -ENOMEM;
	}

	ret = npu40_ddr_carve(chosen_bank, chosen_seg, chosen_addr, byte_size);
	if (ret)
		return ret;

	chosen_bank->free_bytes -= byte_size;
	pool->free_bytes -= byte_size;
	pool->next_handle++;
	if (pool->next_handle == 0ULL)
		pool->next_handle = 1ULL;

	*out_addr = chosen_addr;
	*out_handle = pool->next_handle;
	return 0;
}

int npu40_ddr_pool_free(struct npu40_ddr_pool *pool,
			uint64_t addr, uint64_t byte_size)
{
	uint64_t rel;
	uint64_t bank_idx;
	uint64_t end;
	struct npu40_ddr_bank *bank;
	struct npu40_ddr_seg *prev = NULL;
	struct npu40_ddr_seg *cur;
	bool merge_prev;
	bool merge_next;

	if (!pool || byte_size == 0ULL)
		return -EINVAL;
	if (addr < NPU40_PHYS_DRAM_START || addr > UINT64_MAX - byte_size)
		return -EINVAL;

	rel = addr - NPU40_PHYS_DRAM_START;
	bank_idx = rel / NPU40_DRAM_BANK_BYTES;
	if (bank_idx >= pool->num_banks)
		return -EINVAL;

	bank = &pool->banks[bank_idx];
	end = addr + byte_size;
	if (end > bank->base + bank->size)
		return -EINVAL;

	cur = bank->free_head;
	while (cur && cur->start < addr) {
		prev = cur;
		cur = cur->next;
	}

	if (prev && prev->start + prev->size > addr)
		return -EINVAL;
	if (cur && end > cur->start)
		return -EINVAL;

	merge_prev = prev && (prev->start + prev->size == addr);
	merge_next = cur && (end == cur->start);

	if (merge_prev && merge_next) {
		prev->size += byte_size + cur->size;
		prev->next = cur->next;
		if (cur->next)
			cur->next->prev = prev;
		npu40_seg_free(cur);
	} else if (merge_prev) {
		prev->size += byte_size;
	} else if (merge_next) {
		cur->start = addr;
		cur->size += byte_size;
	} else {
		struct npu40_ddr_seg *node = npu40_seg_alloc();

		if (!node)
			return -ENOMEM;

		node->start = addr;
		node->size = byte_size;
		node->prev = prev;
		node->next = cur;
		if (prev)
			prev->next = node;
		else
			bank->free_head = node;
		if (cur)
			cur->prev = node;
	}

	bank->free_bytes += byte_size;
	pool->free_bytes += byte_size;
	return 0;
}

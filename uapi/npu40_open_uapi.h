/* SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0 */
/* Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc. */

#ifndef _UAPI_NPU40_OPEN_UAPI_H
#define _UAPI_NPU40_OPEN_UAPI_H

#if defined(__KERNEL__) || (defined(__linux__) && !defined(NPU40_NO_LINUX_HEADERS))
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint8_t  __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef uint64_t __u64;
typedef int32_t  __s32;
typedef int64_t  __s64;

#ifndef _IOC
#define _IOC_NRBITS	8
#define _IOC_TYPEBITS	8
#define _IOC_SIZEBITS	14
#define _IOC_DIRBITS	2

#define _IOC_NRSHIFT	0
#define _IOC_TYPESHIFT	(_IOC_NRSHIFT + _IOC_NRBITS)
#define _IOC_SIZESHIFT	(_IOC_TYPESHIFT + _IOC_TYPEBITS)
#define _IOC_DIRSHIFT	(_IOC_SIZESHIFT + _IOC_SIZEBITS)

#define _IOC_NONE	0U
#define _IOC_WRITE	1U
#define _IOC_READ	2U

#define _IOC(dir, type, nr, size) \
	(((uint32_t)(dir)  << _IOC_DIRSHIFT) | \
	 ((uint32_t)(type) << _IOC_TYPESHIFT) | \
	 ((uint32_t)(nr)   << _IOC_NRSHIFT) | \
	 ((uint32_t)(size) << _IOC_SIZESHIFT))

#define _IO(type, nr)		_IOC(_IOC_NONE, (type), (nr), 0)
#define _IOR(type, nr, size)	_IOC(_IOC_READ, (type), (nr), sizeof(size))
#define _IOW(type, nr, size)	_IOC(_IOC_WRITE, (type), (nr), sizeof(size))
#define _IOWR(type, nr, size)	_IOC(_IOC_READ | _IOC_WRITE, (type), (nr), sizeof(size))
#endif
#endif

#define NPU40_IOC_MAGIC			'A'

#define NPU40_NUM_CLUSTERS		2
#define NPU40_CORES_PER_CLUSTER		5
#define NPU40_NUM_CORES			(NPU40_NUM_CLUSTERS * NPU40_CORES_PER_CLUSTER)
#define NPU40_MAX_BATCH_OPS		32

#define NPU40_FAST_ABI_VERSION		1U

/* Feature flags reported in npu40_fast_info.feature_flags */
#define NPU40_FEAT_POLLED_DMA		(1ULL << 0)
#define NPU40_FEAT_BATCH_CQ		(1ULL << 1)
#define NPU40_FEAT_HWMON		(1ULL << 2)
#define NPU40_FEAT_MSIX_MULTI		(1ULL << 3)
#define NPU40_FEAT_HOTPLUG_SAFE		(1ULL << 4)

/* Lock modes for npu40_core_lock.mode */
#define NPU40_LOCK_MODE_SINGLE		0U
#define NPU40_LOCK_MODE_CLUSTER		1U
#define NPU40_LOCK_MODE_ALL		2U

/* DMA transfer directions matching Linux DMA_BIDIRECTIONAL/TO_DEVICE/FROM_DEVICE */
#define NPU40_DMA_DIR_BIDIR		0U
#define NPU40_DMA_DIR_H2D		1U
#define NPU40_DMA_DIR_D2H		2U

/* Flags for npu40_dma_poll.flags */
#define NPU40_DMA_FLAG_FORCE_IRQ	(1U << 0)
#define NPU40_DMA_FLAG_FORCE_POLL	(1U << 1)

/* Flags for npu40_cq_op.flags */
#define NPU40_OP_FLAG_USE_CQ		(1U << 0)
#define NPU40_OP_FLAG_WAIT_DONE		(1U << 1)

/* Device physical address windows for mmap / DMA */
#define NPU40_REG_WINDOW_START		0x0000000010300000ULL
#define NPU40_REG_WINDOW_SIZE		0x0000000000010000ULL
#define NPU40_SRAM_WINDOW_START		0x0000000100000000ULL
#define NPU40_SRAM_WINDOW_SIZE		0x0000000020000000ULL
#define NPU40_DRAM_BASE_ADDR		0x0000000800000000ULL
#define NPU40_DRAM_BANK_SIZE		0x0000000100000000ULL

struct npu40_driver_info {
	__u32 card[4];
	__u32 pcie[4];
	__u32 driver[8];
	__u32 slot[5];
	__u32 reserved[11];
};

struct npu40_core_sel {
	__u8 cores[NPU40_NUM_CORES];
};

struct npu40_core_lock {
	__u8 cores[NPU40_NUM_CORES];
	__u8 pad[2];
	__u32 mode;
	__u64 last_lock_count;
	__u64 current_lock_count;
};

struct npu40_core_wait {
	__u8 cores[NPU40_NUM_CORES];
	__u8 pad[6];
	__s64 timeout_ms;
};

struct npu40_core_cq {
	__u8 cores[NPU40_NUM_CORES];
	__u8 pad[2];
	__u32 cq_value;
};

struct npu40_snap_res {
	__u8 eos;
	__u8 pad[7];
	__s32 pid;
	__s32 infer_count;
	__u64 mem_used;
};

struct npu40_ddr_req {
	__u64 handle;
	__u64 phy_addr;
	__u64 byte_size;
	__u32 align_bits;
	__u32 hash_code;
};

struct npu40_dma_mem {
	__u64 handle;
	__u64 user_ptr;
	__u64 byte_size;
	__u32 direction;
	__u32 pad;
};

struct npu40_dma_job {
	__u64 handle;
	__u64 phy_addr;
	__u64 user_ptr;
	__u64 byte_size;
	__u32 byte_offset;
	__u32 direction;
};

struct npu40_fast_info {
	__u32 abi_version;
	__u32 poll_dma_threshold;
	__u64 feature_flags;
	__u32 msi_vectors;
	__u32 ddr_banks;
	__u64 ddr_total_bytes;
	__u64 ddr_free_bytes;
	__u32 active_fds;
	__u32 monitor_fds;
	__u32 hwmon_registered;
	__u32 max_dma_bytes;
	__u32 reserved[4];
};

struct npu40_dma_poll {
	__u64 phy_addr;
	__u64 user_ptr;
	__u64 byte_size;
	__u32 byte_offset;
	__u32 direction;
	__u32 poll_timeout_us;
	__u32 flags;
};

struct npu40_cq_op {
	__u32 core_mask;
	__u32 cq_value;
	__u32 flags;
	__u32 timeout_ms;
};

struct npu40_cq_batch {
	__u32 count;
	__u32 submitted;
	__u32 flags;
	__u32 reserved;
	struct npu40_cq_op ops[NPU40_MAX_BATCH_OPS];
};

/* Standard ioctls */
#define NPU40_IOC_DRIVER_INFO		_IOR(NPU40_IOC_MAGIC, 1, struct npu40_driver_info)
#define NPU40_IOC_POST_INFER		_IOW(NPU40_IOC_MAGIC, 4, struct npu40_core_sel)
#define NPU40_IOC_WAIT_DONE		_IOW(NPU40_IOC_MAGIC, 5, struct npu40_core_wait)
#define NPU40_IOC_GET_TEMP		_IO(NPU40_IOC_MAGIC, 7)
#define NPU40_IOC_GET_CLK_NPU		_IO(NPU40_IOC_MAGIC, 8)
#define NPU40_IOC_GET_CLK_NOC		_IO(NPU40_IOC_MAGIC, 9)
#define NPU40_IOC_GET_CRC		_IO(NPU40_IOC_MAGIC, 11)
#define NPU40_IOC_GET_PWR_TOTAL		_IO(NPU40_IOC_MAGIC, 14)
#define NPU40_IOC_GET_CURR_TOTAL	_IO(NPU40_IOC_MAGIC, 15)
#define NPU40_IOC_GET_PWR_EXTRA		_IO(NPU40_IOC_MAGIC, 16)
#define NPU40_IOC_GET_CURR_EXTRA	_IO(NPU40_IOC_MAGIC, 17)
#define NPU40_IOC_POST_INFER_CQ		_IOW(NPU40_IOC_MAGIC, 24, struct npu40_core_cq)
#define NPU40_IOC_GET_FD_COUNT		_IO(NPU40_IOC_MAGIC, 25)
#define NPU40_IOC_GET_VOLT_EXTRA	_IO(NPU40_IOC_MAGIC, 30)
#define NPU40_IOC_GET_VOLT_TOTAL	_IO(NPU40_IOC_MAGIC, 31)
#define NPU40_IOC_GET_FAN_DUTY		_IO(NPU40_IOC_MAGIC, 32)
#define NPU40_IOC_LOCK_CORES		_IOWR(NPU40_IOC_MAGIC, 33, struct npu40_core_lock)
#define NPU40_IOC_UNLOCK_CORES		_IOW(NPU40_IOC_MAGIC, 34, struct npu40_core_sel)
#define NPU40_IOC_ALLOC_DDR		_IOWR(NPU40_IOC_MAGIC, 35, struct npu40_ddr_req)
#define NPU40_IOC_FREE_DDR		_IOW(NPU40_IOC_MAGIC, 36, struct npu40_ddr_req)
#define NPU40_IOC_SNAP_CAPTURE		_IO(NPU40_IOC_MAGIC, 37)
#define NPU40_IOC_SNAP_RELEASE		_IO(NPU40_IOC_MAGIC, 38)
#define NPU40_IOC_SNAP_READ		_IOR(NPU40_IOC_MAGIC, 39, struct npu40_snap_res)
#define NPU40_IOC_GET_TEMP_MISC		_IO(NPU40_IOC_MAGIC, 40)
#define NPU40_IOC_GET_CHIP_ID		_IO(NPU40_IOC_MAGIC, 41)
#define NPU40_IOC_DMA_ALLOC		_IOW(NPU40_IOC_MAGIC, 42, struct npu40_dma_mem)
#define NPU40_IOC_DMA_FREE		_IOW(NPU40_IOC_MAGIC, 43, struct npu40_dma_mem)
#define NPU40_IOC_DMA_XFER		_IOW(NPU40_IOC_MAGIC, 44, struct npu40_dma_job)

/* Extended fast-path ioctls */
#define NPU40_IOC_FAST_INFO		_IOR(NPU40_IOC_MAGIC, 0x80, struct npu40_fast_info)
#define NPU40_IOC_DMA_POLL		_IOW(NPU40_IOC_MAGIC, 0x81, struct npu40_dma_poll)
#define NPU40_IOC_SUBMIT_BATCH		_IOWR(NPU40_IOC_MAGIC, 0x82, struct npu40_cq_batch)

#endif /* _UAPI_NPU40_OPEN_UAPI_H */

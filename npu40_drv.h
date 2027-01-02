/* SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0 */
/* Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc. */

#ifndef _NPU40_DRV_H
#define _NPU40_DRV_H

#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/rwsem.h>
#include <linux/scatterlist.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/version.h>
#include <linux/wait.h>

#include "npu40_compat.h"
#include "npu40_ddr.h"
#include "npu40_hw.h"
#include "npu40_logic.h"
#include "uapi/npu40_open_uapi.h"

#define NPU40_DRIVER_NAME	"npu40_open"
#define NPU40_CLASS_NAME	"npu40"

struct npu40_dev;
struct npu40_fd;

/* Coherent descriptor page holding up to 128 32-byte descriptors */
struct npu40_desc_page {
	struct npu40_sg_desc *cpu;
	dma_addr_t dma;
};

/* Pinned and DMA-mapped host buffer */
struct npu40_dma_buf {
	struct kref kref;
	struct list_head fd_node;
	struct list_head quarantine_node;
	struct npu40_dev *dev;
	struct mm_struct *mm;
	struct npu40_fd *owner_fd;

	u64 user_ptr;
	u64 byte_size;
	u64 pinned_bytes;
	enum dma_data_direction dir;
	bool charged_memlock;
	bool busy;
	bool unregistered;
	bool dirty;
	bool temporary;
	bool quarantined;

	struct page **pages;
	unsigned long nr_pages;

	/* Standard SG table mapping */
	bool use_iova;
	struct sg_table sgt;
	bool sgt_mapped;

	/* Optional Linux >= 6.16 untrusted IOVA coalescing mapping */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
	struct dma_iova_state iova_state;
	size_t iova_mapped_len;
	dma_addr_t head_dma;
	size_t head_len;
	dma_addr_t tail_dma;
	size_t tail_len;
#endif

	/* Chained 4 KiB pages of 32-byte SG descriptors */
	struct npu40_desc_page *desc_pages;
	u32 nr_desc_pages;
	u32 nr_descs;
	dma_addr_t first_desc_dma;
};

/* Owned DDR allocation record */
struct npu40_ddr_alloc {
	struct list_head node;
	u64 handle;
	u64 phy_addr;
	u64 byte_size;
	pid_t tgid;
};

/* Per-DMA-channel state */
enum npu40_dma_ch_state {
	NPU40_DMA_CH_READY = 0,
	NPU40_DMA_CH_DONE = 1,
	NPU40_DMA_CH_ERR = 2,
};

struct npu40_dma_ch {
	u32 idx;
	struct mutex mutex;
	wait_queue_head_t wq;
	atomic_t state;
};

/* Per-IRQ context for 32-vector mode */
struct npu40_irq_ctx {
	struct npu40_dev *dev;
	u32 vector;
	u32 ch_idx;
	bool is_err;
	char name[32];
};

/* Per-core state */
struct npu40_core {
	u32 seq;
	u32 cluster;
	u32 hw_core;
	u32 state; /* NPU40_CORE_STATE_* */
	bool quiescing;
	struct npu40_fd *owner;
	u64 last_grant_count;
	atomic64_t nr_infers;
};

/* FIFO waiter for LOCK_CORES */
struct npu40_lock_waiter {
	struct list_head node;
	struct npu40_fd *fd;
	u32 req_mask;
	u32 mode;
	u32 granted_mask;
	u64 last_lock_count;
	u64 current_lock_count;
	int status;
	bool completed;
	struct completion done;
};

/* Per-TGID process accounting */
struct npu40_proc_entry {
	struct list_head node;
	pid_t tgid;
	u32 refcnt;
	s32 infer_count;
	u64 ddr_bytes;
};

/* Snapshot entry stored per-FD */
struct npu40_snap_item {
	s32 pid;
	s32 infer_count;
	u64 mem_used;
};

/* Sysfs kobject for /sys/class/npu40/npu40_<N>/npus/cluster_<c>/core_<h> */
struct npu40_core_kobj {
	struct kobject kobj;
	struct npu40_dev *dev;
	u32 seq;
};

/* Tracked address_space for mmap revocation */
struct npu40_mapping_entry {
	struct list_head node;
	struct address_space *mapping;
	u32 refcnt;
};

/* Per-open file descriptor state */
struct npu40_fd {
	struct list_head dev_node;
	struct npu40_dev *dev;
	struct file *filp;
	bool is_monitor;
	u64 epoch;
	pid_t tgid;

	struct mutex dma_mutex;
	struct list_head dma_bufs;
	u64 pinned_bytes;

	struct list_head ddr_allocs;

	struct mutex snap_mutex;
	struct npu40_snap_item *snap_items;
	size_t snap_count;
	size_t snap_idx;
	bool snap_valid;
};

/* Per-PCI-device state */
struct npu40_dev {
	struct kref kref;
	struct pci_dev *pdev;
	struct device *cdev_dev;
	struct device *hwmon_dev;
	struct cdev cdev;
	dev_t devt;
	int minor;

	/* BAR mappings */
	void __iomem *bar0;
	void __iomem *bar2;
	void __iomem *bar4;
	resource_size_t bar2_phys;
	resource_size_t bar4_phys;

	/* PCI / hardware identity */
	u16 vendor_id;
	u16 device_id;
	u16 sub_vid;
	u16 sub_did;
	u8 rev_id;
	u32 class_rev;
	u8 pcie_gen;
	u8 pcie_lanes;
	bool pcie_cap_ok;
	struct npu40_subsys_info subsys;
	u32 parent_hash;

	/* Firmware info */
	u32 fw_ver;
	u32 fw_crc;
	u32 fw_patch;
	bool fw_patch_en;
	bool use_irq_signal;

	/* Lifecycle and concurrency locks */
	struct rw_semaphore io_rwsem;
	struct rw_semaphore mmap_rwsem;
	bool online;
	bool mmap_revoked;
	bool aer_frozen;
	atomic64_t epoch;

	/* Tracked file mappings for unmap_mapping_range() */
	struct list_head mappings;

	/* Open active FDs tracked for hotplug DMA teardown before PCI disable */
	struct mutex open_fds_mutex;
	struct list_head open_fds;

	/* Power & clock gating */
	struct mutex power_mutex;
	u32 active_fds;
	u32 monitor_fds;
	u32 active_mmaps;
	bool clocks_on;

	/* IRQ state */
	u32 irq_vectors;
	bool irqs_requested;
	struct npu40_irq_ctx irq_ctx[8];
	char core_irq_name[32];
	char shared_irq_name[32];
	spinlock_t irq_lock;

	/* DMA channels, quotas, and quarantine */
	struct npu40_dma_ch dma_ch[NPU40_DMA_NUM_CHANNELS];
	atomic_t h2d_rr;
	atomic_t d2h_rr;
	u32 max_dma_seg_size;
	u64 dev_pin_quota;
	atomic64_t dev_pinned_bytes;

	bool dma_quarantined;
	struct mutex quarantine_mutex;
	struct list_head quarantine_dma_list;
	struct list_head quarantine_ddr_list;

	/* Core scheduling and completion tracking */
	struct mutex core_mutex;
	struct npu40_core cores[NPU40_NUM_CORES];
	struct list_head lock_waiters;
	u64 global_lock_count;
	wait_queue_head_t core_wq;
	spinlock_t toggle_lock;
	u32 toggle_cached;

	/* On-card DDR allocator */
	struct mutex ddr_mutex;
	struct npu40_ddr_pool ddr_pool;

	/* Active process registry */
	struct mutex proc_mutex;
	struct list_head proc_list;

	/* Sysfs hierarchy & telemetry flags */
	struct kobject *npus_kobj;
	struct kobject *cluster_kobj[NPU40_NUM_CLUSTERS];
	struct npu40_core_kobj *core_kobj[NPU40_NUM_CORES];
	bool hwmon_registered;
	bool unknown_pmic_logged;
};

/* Global driver state */
extern struct class *npu40_class;
extern dev_t npu40_dev_base;
extern const struct file_operations npu40_fops;
extern const struct attribute_group *npu40_dev_groups[];

/* Module parameter accessors */
u64 npu40_get_max_dma_bytes(void);
u32 npu40_get_poll_dma_threshold(void);
u32 npu40_get_msi_vectors_param(void);

/* MMIO helpers */
static inline u32 npu40_bar0_read(struct npu40_dev *dev, u32 off)
{
	return readl(dev->bar0 + off);
}

static inline void npu40_bar0_write(struct npu40_dev *dev, u32 off, u32 val)
{
	writel(val, dev->bar0 + off);
}

static inline u32 npu40_reg_read(struct npu40_dev *dev, u64 phys)
{
	return readl(dev->bar2 + npu40_bar2_off(phys));
}

static inline void npu40_reg_write(struct npu40_dev *dev, u64 phys, u32 val)
{
	writel(val, dev->bar2 + npu40_bar2_off(phys));
}

/* Lifecycle & power (npu40_main.c) */
void npu40_dev_release(struct kref *kref);
int npu40_fw_wait_ready(struct npu40_dev *dev);
int npu40_clocks_enable_locked(struct npu40_dev *dev);
void npu40_clocks_disable_locked(struct npu40_dev *dev);
int npu40_power_get_fd(struct npu40_dev *dev, bool is_monitor);
void npu40_power_put_fd(struct npu40_dev *dev, bool is_monitor);
int npu40_power_get_mmap(struct npu40_dev *dev);
void npu40_power_put_mmap(struct npu40_dev *dev);
void npu40_go_offline(struct npu40_dev *dev, bool clear_master);
int npu40_bring_online(struct npu40_dev *dev);

/* IRQ management (npu40_irq.c) */
int npu40_irq_init(struct npu40_dev *dev);
void npu40_irq_fini(struct npu40_dev *dev);
void npu40_irq_enable_host(struct npu40_dev *dev);
void npu40_irq_disable_host(struct npu40_dev *dev);
void npu40_irq_sync_all(struct npu40_dev *dev);
void npu40_irq_sync_dma_ch(struct npu40_dev *dev, u32 ch_idx);
void npu40_toggle_sync_all_locked(struct npu40_dev *dev);
void npu40_toggle_process_completions(struct npu40_dev *dev);

/* DMA engine & memory pinning (npu40_dma.c) */
void npu40_dma_init_channels(struct npu40_dev *dev);
int npu40_dma_stop_channel(struct npu40_dev *dev, u32 ch_idx, bool aborting);
int npu40_dma_stop_all_channels(struct npu40_dev *dev);
int npu40_dma_alloc_ioctl(struct npu40_fd *fd, const struct npu40_dma_mem *req);
int npu40_dma_free_ioctl(struct npu40_fd *fd, const struct npu40_dma_mem *req);
int npu40_dma_xfer_common(struct npu40_fd *fd, u64 phy_addr, u64 user_ptr,
			  u64 byte_size, u32 byte_offset, u32 direction,
			  u32 poll_timeout_us, u32 flags, bool explicit_poll);
void npu40_dma_release_fd(struct npu40_fd *fd);
void npu40_dma_wake_all(struct npu40_dev *dev);
void npu40_quarantine_drain(struct npu40_dev *dev);
void npu40_quarantine_ddr_add(struct npu40_dev *dev, struct npu40_ddr_alloc *a);

/* Core scheduling, dispatch, and quiesce (npu40_core.c) */
void npu40_core_init(struct npu40_dev *dev);
void npu40_core_rollback_lock(struct npu40_fd *fd, u32 granted_mask);
int npu40_core_lock_ioctl(struct npu40_fd *fd, struct npu40_core_lock *req);
int npu40_core_unlock_ioctl(struct npu40_fd *fd, struct npu40_core_sel *req);
int npu40_core_post_infer(struct npu40_fd *fd, u32 mask, bool use_cq, u32 cq_val);
int npu40_core_wait_done(struct npu40_fd *fd, u32 mask, s64 timeout_ms);
int npu40_core_submit_batch(struct npu40_fd *fd, struct npu40_cq_batch *batch);
void npu40_core_release_fd(struct npu40_fd *fd);
void npu40_core_wake_all_offline(struct npu40_dev *dev);
void npu40_core_reset_all_on_resume(struct npu40_dev *dev);

/* Process registry (npu40_cdev.c) */
void npu40_proc_add_infer(struct npu40_dev *dev, pid_t tgid);
void npu40_proc_add_ddr(struct npu40_dev *dev, pid_t tgid, s64 delta);

/* Telemetry, hwmon, and sysfs (npu40_sysfs.c) */
int npu40_read_power_rail(struct npu40_dev *dev, bool extra,
			  struct npu40_power_reading *out);
int npu40_read_temps(struct npu40_dev *dev, int *bus, int *ne,
		     int *mem, int *pcie, int *misc);
int npu40_read_fan_duty(struct npu40_dev *dev, u32 *pct);
int npu40_read_chip_id(struct npu40_dev *dev, u32 *chip_id);
int npu40_read_clk_npu(struct npu40_dev *dev, u32 *hz);
int npu40_read_clk_noc(struct npu40_dev *dev, u32 *hz);
int npu40_read_crc(struct npu40_dev *dev, u32 *crc);
int npu40_sysfs_init(struct npu40_dev *dev);
void npu40_sysfs_fini(struct npu40_dev *dev);
int npu40_hwmon_init(struct npu40_dev *dev);
void npu40_hwmon_fini(struct npu40_dev *dev);

#endif /* _NPU40_DRV_H */

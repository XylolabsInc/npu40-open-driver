// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#include <linux/capability.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/highmem.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/math.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/pci.h>
#include <linux/processor.h>
#include <linux/scatterlist.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include "npu40_drv.h"

void npu40_dma_init_channels(struct npu40_dev *dev)
{
	u32 c;

	for (c = 0; c < NPU40_DMA_NUM_CHANNELS; c++) {
		dev->dma_ch[c].idx = c;
		mutex_init(&dev->dma_ch[c].mutex);
		init_waitqueue_head(&dev->dma_ch[c].wq);
		atomic_set(&dev->dma_ch[c].state, NPU40_DMA_CH_READY);
	}
	atomic_set(&dev->h2d_rr, 0);
	atomic_set(&dev->d2h_rr, 0);
}

static inline u32 npu40_dreg_read(struct npu40_dev *dev, u32 ch_idx, u32 reg)
{
	return npu40_bar0_read(dev, NPU40_DMA_CH_BASE(ch_idx) + reg);
}

static inline void npu40_dreg_write(struct npu40_dev *dev, u32 ch_idx,
				    u32 reg, u32 val)
{
	npu40_bar0_write(dev, NPU40_DMA_CH_BASE(ch_idx) + reg, val);
}

static enum dma_data_direction npu40_dir_from_uapi(u32 dir)
{
	switch (dir) {
	case NPU40_DMA_DIR_BIDIR:
		return DMA_BIDIRECTIONAL;
	case NPU40_DMA_DIR_H2D:
		return DMA_TO_DEVICE;
	case NPU40_DMA_DIR_D2H:
		return DMA_FROM_DEVICE;
	default:
		return DMA_NONE;
	}
}

int npu40_dma_stop_channel(struct npu40_dev *dev, u32 ch_idx, bool aborting)
{
	ktime_t deadline;
	u32 ctrl, stat;
	bool need_stop;
	int iter = 0;

	if (!pci_device_is_present(dev->pdev))
		return -ENODEV;

	ctrl = npu40_dreg_read(dev, ch_idx, NPU40_DREG_CONTROL);
	if (ctrl == NPU40_MMIO_DEAD)
		return -ENODEV;

	need_stop = aborting || !!(ctrl & NPU40_DCTRL_ENABLE);
	if (ctrl & NPU40_DCTRL_ENABLE) {
		npu40_dreg_write(dev, ch_idx, NPU40_DREG_CONTROL,
				 ctrl & ~NPU40_DCTRL_ENABLE);
	}

	deadline = ktime_add_ms(ktime_get(), NPU40_DMA_STOP_TIMEOUT_MS);
	for (;;) {
		ctrl = npu40_dreg_read(dev, ch_idx, NPU40_DREG_CONTROL);
		stat = npu40_dreg_read(dev, ch_idx, NPU40_DREG_STATUS);
		if (ctrl == NPU40_MMIO_DEAD || stat == NPU40_MMIO_DEAD)
			return -ENODEV;

		if (need_stop) {
			if ((stat & NPU40_DSTAT_STOPPED) ||
			    (!(ctrl & NPU40_DCTRL_ENABLE) &&
			     (stat & (NPU40_DSTAT_DONE_MASK |
				      NPU40_DSTAT_ERR_MASK))))
				return 0;
		} else {
			if (!(ctrl & NPU40_DCTRL_ENABLE) &&
			    ((stat & (NPU40_DSTAT_DONE_MASK |
				      NPU40_DSTAT_ERR_MASK |
				      NPU40_DSTAT_STOPPED)) || stat == 0U))
				return 0;
		}

		if (ktime_after(ktime_get(), deadline))
			return -ETIMEDOUT;

		if (iter < 20)
			udelay(5);
		else
			usleep_range(50, 100);
		iter++;
	}
}

int npu40_dma_stop_all_channels(struct npu40_dev *dev)
{
	u32 c;
	int ret = 0;

	for (c = 0; c < NPU40_DMA_NUM_CHANNELS; c++) {
		int rc;

		mutex_lock(&dev->dma_ch[c].mutex);
		rc = npu40_dma_stop_channel(dev, c, false);
		mutex_unlock(&dev->dma_ch[c].mutex);
		if (rc && !ret)
			ret = rc;
	}
	return ret;
}

static int npu40_memlock_charge(struct mm_struct *mm, unsigned long nr_pages,
				bool *charged_out)
{
	unsigned long limit_bytes;
	s64 limit_pages;
	s64 cur, next;

	*charged_out = false;
	if (capable(CAP_IPC_LOCK))
		return 0;

	limit_bytes = rlimit(RLIMIT_MEMLOCK);
	if (limit_bytes == RLIM_INFINITY)
		return 0;

	limit_pages = (s64)(limit_bytes >> PAGE_SHIFT);
	cur = atomic64_read(&mm->pinned_vm);
	for (;;) {
		if (cur < 0 || (s64)nr_pages > limit_pages - cur)
			return -ENOMEM;
		next = cur + (s64)nr_pages;
		if (atomic64_try_cmpxchg(&mm->pinned_vm, &cur, next))
			break;
	}

	*charged_out = true;
	return 0;
}

static void npu40_memlock_uncharge(struct mm_struct *mm, unsigned long nr_pages,
				   bool charged)
{
	if (charged && mm)
		atomic64_sub((s64)nr_pages, &mm->pinned_vm);
}

static void npu40_desc_pages_free(struct npu40_dev *dev,
				  struct npu40_dma_buf *buf)
{
	u32 i;

	if (!buf->desc_pages)
		return;

	for (i = 0; i < buf->nr_desc_pages; i++) {
		if (buf->desc_pages[i].cpu)
			dma_free_coherent(&dev->pdev->dev, PAGE_SIZE,
					  buf->desc_pages[i].cpu,
					  buf->desc_pages[i].dma);
	}
	kvfree(buf->desc_pages);
	buf->desc_pages = NULL;
	buf->nr_desc_pages = 0;
	buf->nr_descs = 0;
}

static int npu40_desc_pages_alloc(struct npu40_dev *dev,
				  struct npu40_dma_buf *buf, u32 nr_descs)
{
	u32 nr_pages;
	u32 i;

	if (nr_descs == 0)
		return -EINVAL;

	nr_pages = DIV_ROUND_UP(nr_descs, NPU40_DMA_DESCS_PER_PAGE);
	buf->desc_pages = kvcalloc(nr_pages, sizeof(*buf->desc_pages),
				   GFP_KERNEL);
	if (!buf->desc_pages)
		return -ENOMEM;

	buf->nr_desc_pages = nr_pages;
	for (i = 0; i < nr_pages; i++) {
		buf->desc_pages[i].cpu = dma_alloc_coherent(
			&dev->pdev->dev, PAGE_SIZE, &buf->desc_pages[i].dma,
			GFP_KERNEL);
		if (!buf->desc_pages[i].cpu) {
			npu40_desc_pages_free(dev, buf);
			return -ENOMEM;
		}
	}

	buf->nr_descs = nr_descs;
	buf->first_desc_dma = buf->desc_pages[0].dma;
	return 0;
}

static inline struct npu40_sg_desc *
npu40_desc_at(struct npu40_dma_buf *buf, u32 idx, dma_addr_t *dma_out)
{
	u32 pg = idx / NPU40_DMA_DESCS_PER_PAGE;
	u32 slot = idx % NPU40_DMA_DESCS_PER_PAGE;

	if (dma_out)
		*dma_out = buf->desc_pages[pg].dma +
			   (dma_addr_t)slot * NPU40_DMA_DESC_SIZE;
	return &buf->desc_pages[pg].cpu[slot];
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
struct npu40_dma_span {
	dma_addr_t addr;
	u64 len;
};

static int npu40_build_descs_from_spans(struct npu40_dev *dev,
					struct npu40_dma_buf *buf,
					const struct npu40_dma_span *spans,
					size_t nr_spans)
{
	u64 total_descs = 0;
	u32 idx = 0;
	size_t s;
	int ret;

	for (s = 0; s < nr_spans; s++)
		total_descs += npu40_dma_chunk_count(spans[s].len);

	if (total_descs == 0 || total_descs > (u64)U32_MAX)
		return -EINVAL;

	ret = npu40_desc_pages_alloc(dev, buf, (u32)total_descs);
	if (ret)
		return ret;

	for (s = 0; s < nr_spans; s++) {
		dma_addr_t addr = spans[s].addr;
		u64 rem = spans[s].len;

		while (rem > 0) {
			u64 chunk = min_t(u64, rem, NPU40_DMA_MAX_CHUNK);
			bool is_last = (idx + 1U == buf->nr_descs);
			dma_addr_t next_dma = 0;
			struct npu40_sg_desc *d;

			d = npu40_desc_at(buf, idx, NULL);
			if (!is_last)
				(void)npu40_desc_at(buf, idx + 1U, &next_dma);

			d->status = cpu_to_le32(0);
			d->control = cpu_to_le32(npu40_dma_desc_control(chunk));
			d->next_l = cpu_to_le32(
				npu40_dma_desc_next_l(next_dma, is_last));
			d->next_h = cpu_to_le32(
				is_last ? 0U : (u32)(next_dma >> 32));
			d->src_l = cpu_to_le32((u32)addr);
			d->src_h = cpu_to_le32((u32)((u64)addr >> 32));
			d->dst_l = cpu_to_le32((u32)addr);
			d->dst_h = cpu_to_le32((u32)((u64)addr >> 32));

			addr += chunk;
			rem -= chunk;
			idx++;
		}
	}

	dma_wmb();
	return 0;
}
#endif

static int npu40_build_descs_from_sgt(struct npu40_dev *dev,
				      struct npu40_dma_buf *buf)
{
	struct scatterlist *sg;
	u64 total_descs = 0;
	u32 idx = 0;
	int i, ret;

	for_each_sgtable_dma_sg(&buf->sgt, sg, i)
		total_descs += npu40_dma_chunk_count(sg_dma_len(sg));

	if (total_descs == 0 || total_descs > (u64)U32_MAX)
		return -EINVAL;

	ret = npu40_desc_pages_alloc(dev, buf, (u32)total_descs);
	if (ret)
		return ret;

	for_each_sgtable_dma_sg(&buf->sgt, sg, i) {
		dma_addr_t addr = sg_dma_address(sg);
		u64 rem = sg_dma_len(sg);

		while (rem > 0) {
			u64 chunk = min_t(u64, rem, NPU40_DMA_MAX_CHUNK);
			bool is_last = (idx + 1U == buf->nr_descs);
			dma_addr_t next_dma = 0;
			struct npu40_sg_desc *d;

			d = npu40_desc_at(buf, idx, NULL);
			if (!is_last)
				(void)npu40_desc_at(buf, idx + 1U, &next_dma);

			d->status = cpu_to_le32(0);
			d->control = cpu_to_le32(npu40_dma_desc_control(chunk));
			d->next_l = cpu_to_le32(
				npu40_dma_desc_next_l(next_dma, is_last));
			d->next_h = cpu_to_le32(
				is_last ? 0U : (u32)(next_dma >> 32));
			d->src_l = cpu_to_le32((u32)addr);
			d->src_h = cpu_to_le32((u32)((u64)addr >> 32));
			d->dst_l = cpu_to_le32((u32)addr);
			d->dst_h = cpu_to_le32((u32)((u64)addr >> 32));

			addr += chunk;
			rem -= chunk;
			idx++;
		}
	}

	dma_wmb();
	return 0;
}

static void npu40_reset_desc_statuses(struct npu40_dma_buf *buf)
{
	u32 i;

	for (i = 0; i < buf->nr_descs; i++) {
		struct npu40_sg_desc *d = npu40_desc_at(buf, i, NULL);

		d->status = cpu_to_le32(0);
	}
	dma_wmb();
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
static int npu40_try_map_iova(struct npu40_dev *dev, struct npu40_dma_buf *buf,
			      unsigned int offset_in_page)
{
	struct device *kdev = &dev->pdev->dev;
	size_t head_len = 0;
	size_t tail_len = 0;
	unsigned long mid_start = 0;
	unsigned long mid_pages = 0;
	size_t mid_bytes;
	size_t linked = 0;
	unsigned long p;
	struct npu40_dma_span spans[3];
	size_t nr_spans = 0;
	int ret;

	if (!dev->pdev->untrusted)
		return -EOPNOTSUPP;

	if (offset_in_page != 0) {
		head_len = min_t(size_t, PAGE_SIZE - offset_in_page,
				 (size_t)buf->byte_size);
		mid_start = 1;
	}

	mid_bytes = (size_t)buf->byte_size - head_len;
	mid_pages = mid_bytes / PAGE_SIZE;
	tail_len = mid_bytes % PAGE_SIZE;
	mid_bytes = mid_pages * PAGE_SIZE;

	if (mid_pages == 0)
		return -EOPNOTSUPP;

	if (!dma_iova_try_alloc(kdev, &buf->iova_state, 0, mid_bytes))
		return -EOPNOTSUPP;

	p = mid_start;
	while (p < mid_start + mid_pages) {
		phys_addr_t run_phys = page_to_phys(buf->pages[p]);
		size_t run_len = PAGE_SIZE;

		while (p + 1 < mid_start + mid_pages &&
		       page_to_phys(buf->pages[p + 1]) == run_phys + run_len) {
			run_len += PAGE_SIZE;
			p++;
		}
		p++;

		ret = dma_iova_link(kdev, &buf->iova_state, run_phys, linked,
				    run_len, buf->dir, DMA_ATTR_SKIP_CPU_SYNC);
		if (ret) {
			dma_iova_destroy(kdev, &buf->iova_state, linked,
					 buf->dir, DMA_ATTR_SKIP_CPU_SYNC);
			return ret;
		}
		linked += run_len;
	}

	ret = dma_iova_sync(kdev, &buf->iova_state, 0, linked);
	if (ret) {
		dma_iova_destroy(kdev, &buf->iova_state, linked, buf->dir,
				 DMA_ATTR_SKIP_CPU_SYNC);
		return ret;
	}

	if (head_len > 0) {
		buf->head_dma = dma_map_page_attrs(kdev, buf->pages[0],
						   offset_in_page, head_len,
						   buf->dir,
						   DMA_ATTR_SKIP_CPU_SYNC);
		if (dma_mapping_error(kdev, buf->head_dma)) {
			dma_iova_destroy(kdev, &buf->iova_state, linked,
					 buf->dir, DMA_ATTR_SKIP_CPU_SYNC);
			return -ENOMEM;
		}
		buf->head_len = head_len;
		spans[nr_spans].addr = buf->head_dma;
		spans[nr_spans].len = head_len;
		nr_spans++;
	}

	buf->iova_mapped_len = linked;
	spans[nr_spans].addr = buf->iova_state.addr;
	spans[nr_spans].len = linked;
	nr_spans++;

	if (tail_len > 0) {
		unsigned long tail_idx = mid_start + mid_pages;

		buf->tail_dma = dma_map_page_attrs(kdev, buf->pages[tail_idx],
						   0, tail_len, buf->dir,
						   DMA_ATTR_SKIP_CPU_SYNC);
		if (dma_mapping_error(kdev, buf->tail_dma)) {
			if (buf->head_len > 0)
				dma_unmap_page_attrs(kdev, buf->head_dma,
						     buf->head_len, buf->dir,
						     DMA_ATTR_SKIP_CPU_SYNC);
			dma_iova_destroy(kdev, &buf->iova_state, linked,
					 buf->dir, DMA_ATTR_SKIP_CPU_SYNC);
			buf->head_len = 0;
			buf->iova_mapped_len = 0;
			return -ENOMEM;
		}
		buf->tail_len = tail_len;
		spans[nr_spans].addr = buf->tail_dma;
		spans[nr_spans].len = tail_len;
		nr_spans++;
	}

	buf->use_iova = true;
	ret = npu40_build_descs_from_spans(dev, buf, spans, nr_spans);
	if (ret) {
		if (buf->tail_len > 0)
			dma_unmap_page_attrs(kdev, buf->tail_dma, buf->tail_len,
					     buf->dir, DMA_ATTR_SKIP_CPU_SYNC);
		if (buf->head_len > 0)
			dma_unmap_page_attrs(kdev, buf->head_dma, buf->head_len,
					     buf->dir, DMA_ATTR_SKIP_CPU_SYNC);
		dma_iova_destroy(kdev, &buf->iova_state, buf->iova_mapped_len,
				 buf->dir, DMA_ATTR_SKIP_CPU_SYNC);
		buf->use_iova = false;
		buf->head_len = 0;
		buf->tail_len = 0;
		buf->iova_mapped_len = 0;
		return ret;
	}

	return 0;
}
#endif

static void npu40_dma_buf_destroy_now(struct npu40_dma_buf *buf)
{
	struct npu40_dev *dev = buf->dev;
	struct device *kdev = &dev->pdev->dev;

	npu40_desc_pages_free(dev, buf);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
	if (buf->use_iova) {
		if (buf->tail_len > 0)
			dma_unmap_page_attrs(kdev, buf->tail_dma, buf->tail_len,
					     buf->dir, DMA_ATTR_SKIP_CPU_SYNC);
		if (buf->head_len > 0)
			dma_unmap_page_attrs(kdev, buf->head_dma, buf->head_len,
					     buf->dir, DMA_ATTR_SKIP_CPU_SYNC);
		if (buf->iova_mapped_len > 0)
			dma_iova_destroy(kdev, &buf->iova_state,
					 buf->iova_mapped_len, buf->dir,
					 DMA_ATTR_SKIP_CPU_SYNC);
		buf->use_iova = false;
	}
#endif

	if (buf->sgt_mapped) {
		dma_unmap_sgtable(kdev, &buf->sgt, buf->dir,
				  DMA_ATTR_SKIP_CPU_SYNC);
		buf->sgt_mapped = false;
	}
	if (buf->sgt.sgl)
		sg_free_table(&buf->sgt);

	if (buf->pages) {
		if (buf->nr_pages > 0)
			unpin_user_pages_dirty_lock(buf->pages, buf->nr_pages,
						    buf->dirty);
		kvfree(buf->pages);
		buf->pages = NULL;
	}

	npu40_memlock_uncharge(buf->mm, buf->nr_pages, buf->charged_memlock);
	if (buf->mm)
		mmdrop(buf->mm);

	if (buf->pinned_bytes > 0)
		atomic64_sub((s64)buf->pinned_bytes, &dev->dev_pinned_bytes);

	kfree(buf);
}

static void npu40_dma_buf_quarantine(struct npu40_dma_buf *buf)
{
	struct npu40_dev *dev = buf->dev;

	mutex_lock(&dev->quarantine_mutex);
	if (!buf->quarantined) {
		buf->quarantined = true;
		list_add_tail(&buf->quarantine_node, &dev->quarantine_dma_list);
	}
	mutex_unlock(&dev->quarantine_mutex);
}

static void npu40_dma_buf_release(struct kref *kref)
{
	struct npu40_dma_buf *buf =
		container_of(kref, struct npu40_dma_buf, kref);

	if (READ_ONCE(buf->dev->dma_quarantined))
		npu40_dma_buf_quarantine(buf);
	else
		npu40_dma_buf_destroy_now(buf);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
static void npu40_iova_sync_runs(struct device *kdev,
				 struct npu40_dma_buf *buf,
				 enum dma_data_direction dir, bool for_cpu)
{
	unsigned long mid_start = (buf->head_len > 0) ? 1UL : 0UL;
	unsigned long mid_pages = buf->iova_mapped_len / PAGE_SIZE;
	unsigned long p = mid_start;
	size_t off = 0;

	while (p < mid_start + mid_pages) {
		phys_addr_t run_phys = page_to_phys(buf->pages[p]);
		size_t run_len = PAGE_SIZE;

		while (p + 1 < mid_start + mid_pages &&
		       page_to_phys(buf->pages[p + 1]) == run_phys + run_len) {
			run_len += PAGE_SIZE;
			p++;
		}
		p++;

		if (for_cpu)
			dma_sync_single_for_cpu(kdev,
						buf->iova_state.addr + off,
						run_len, dir);
		else
			dma_sync_single_for_device(kdev,
						   buf->iova_state.addr + off,
						   run_len, dir);
		off += run_len;
	}
}
#endif

static void npu40_dma_buf_sync_for_device(struct npu40_dev *dev,
					  struct npu40_dma_buf *buf,
					  enum dma_data_direction dir)
{
	struct device *kdev = &dev->pdev->dev;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
	if (buf->use_iova) {
		if (buf->head_len > 0)
			dma_sync_single_for_device(kdev, buf->head_dma,
						   buf->head_len, dir);
		if (buf->iova_mapped_len > 0)
			npu40_iova_sync_runs(kdev, buf, dir, false);
		if (buf->tail_len > 0)
			dma_sync_single_for_device(kdev, buf->tail_dma,
						   buf->tail_len, dir);
		return;
	}
#endif
	dma_sync_sgtable_for_device(kdev, &buf->sgt, dir);
}

static void npu40_dma_buf_sync_for_cpu(struct npu40_dev *dev,
				       struct npu40_dma_buf *buf,
				       enum dma_data_direction dir)
{
	struct device *kdev = &dev->pdev->dev;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
	if (buf->use_iova) {
		if (buf->head_len > 0)
			dma_sync_single_for_cpu(kdev, buf->head_dma,
						buf->head_len, dir);
		if (buf->iova_mapped_len > 0)
			npu40_iova_sync_runs(kdev, buf, dir, true);
		if (buf->tail_len > 0)
			dma_sync_single_for_cpu(kdev, buf->tail_dma,
						buf->tail_len, dir);
		return;
	}
#endif
	dma_sync_sgtable_for_cpu(kdev, &buf->sgt, dir);
}

static int npu40_dev_quota_reserve(struct npu40_dev *dev, u64 bytes)
{
	s64 cur = atomic64_read(&dev->dev_pinned_bytes);
	s64 limit = (s64)dev->dev_pin_quota;

	for (;;) {
		if (cur < 0 || (s64)bytes > limit - cur)
			return -ENOMEM;
		if (atomic64_try_cmpxchg(&dev->dev_pinned_bytes, &cur,
					 cur + (s64)bytes))
			return 0;
	}
}

static struct npu40_dma_buf *
npu40_dma_buf_create(struct npu40_fd *fd, u64 user_ptr, u64 byte_size,
		     enum dma_data_direction dir, bool temporary, int *err_out)
{
	struct npu40_dev *dev = fd->dev;
	struct npu40_dma_buf *buf;
	unsigned long start_page, end_page, nr_pages, pinned = 0;
	unsigned int offset_in_page;
	unsigned int gup_flags;
	u64 end_addr, pin_bytes;
	int ret;

	if (user_ptr == 0ULL || byte_size == 0ULL ||
	    byte_size > npu40_get_max_dma_bytes()) {
		*err_out = -EINVAL;
		return NULL;
	}

	if (check_add_overflow(user_ptr, byte_size, &end_addr)) {
		*err_out = -EINVAL;
		return NULL;
	}

	start_page = (unsigned long)(user_ptr >> PAGE_SHIFT);
	end_page = (unsigned long)((end_addr - 1ULL) >> PAGE_SHIFT);
	nr_pages = (end_page - start_page) + 1UL;
	offset_in_page = (unsigned int)(user_ptr & (PAGE_SIZE - 1ULL));
	pin_bytes = (u64)nr_pages << PAGE_SHIFT;

	/* Reserve per-FD quota (only enforced on active registrations and temp pins). */
	if (temporary)
		mutex_lock(&fd->dma_mutex);
	if (fd->pinned_bytes + pin_bytes > NPU40_DMA_FD_QUOTA_BYTES) {
		if (temporary)
			mutex_unlock(&fd->dma_mutex);
		*err_out = -ENOMEM;
		return NULL;
	}
	fd->pinned_bytes += pin_bytes;
	if (temporary)
		mutex_unlock(&fd->dma_mutex);

	ret = npu40_dev_quota_reserve(dev, pin_bytes);
	if (ret) {
		if (temporary)
			mutex_lock(&fd->dma_mutex);
		fd->pinned_bytes -= pin_bytes;
		if (temporary)
			mutex_unlock(&fd->dma_mutex);
		*err_out = ret;
		return NULL;
	}

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf) {
		ret = -ENOMEM;
		goto err_unreserve;
	}

	kref_init(&buf->kref);
	INIT_LIST_HEAD(&buf->fd_node);
	INIT_LIST_HEAD(&buf->quarantine_node);
	buf->dev = dev;
	buf->owner_fd = fd;
	buf->user_ptr = user_ptr;
	buf->byte_size = byte_size;
	buf->pinned_bytes = pin_bytes;
	buf->dir = dir;
	buf->temporary = temporary;
	buf->nr_pages = nr_pages;

	if (!current->mm) {
		ret = -EINVAL;
		goto err_free_buf;
	}
	mmgrab(current->mm);
	buf->mm = current->mm;

	ret = npu40_memlock_charge(buf->mm, nr_pages, &buf->charged_memlock);
	if (ret)
		goto err_drop_mm;

	buf->pages = kvmalloc_array(nr_pages, sizeof(struct page *), GFP_KERNEL);
	if (!buf->pages) {
		ret = -ENOMEM;
		goto err_uncharge;
	}

	gup_flags = FOLL_LONGTERM;
	if (dir == DMA_FROM_DEVICE || dir == DMA_BIDIRECTIONAL)
		gup_flags |= FOLL_WRITE;

	while (pinned < nr_pages) {
		int chunk = (int)min_t(unsigned long, nr_pages - pinned,
				       (unsigned long)INT_MAX);
		long got = pin_user_pages_fast(
			(start_page + pinned) << PAGE_SHIFT,
			chunk, gup_flags, &buf->pages[pinned]);
		if (got <= 0) {
			ret = (got < 0) ? (int)got : -EFAULT;
			if (pinned > 0)
				unpin_user_pages(buf->pages, pinned);
			goto err_free_pages;
		}
		pinned += (unsigned long)got;
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
	ret = npu40_try_map_iova(dev, buf, offset_in_page);
	if (ret == 0)
		return buf;
#endif

	ret = sg_alloc_table_from_pages_segment(&buf->sgt, buf->pages,
						(unsigned int)nr_pages,
						offset_in_page,
						(unsigned long)byte_size,
						dev->max_dma_seg_size,
						GFP_KERNEL);
	if (ret)
		goto err_unpin;

	ret = dma_map_sgtable(&dev->pdev->dev, &buf->sgt, dir,
			      DMA_ATTR_SKIP_CPU_SYNC);
	if (ret)
		goto err_free_sgt;
	buf->sgt_mapped = true;

	ret = npu40_build_descs_from_sgt(dev, buf);
	if (ret)
		goto err_unmap_sgt;

	return buf;

err_unmap_sgt:
	dma_unmap_sgtable(&dev->pdev->dev, &buf->sgt, dir,
			  DMA_ATTR_SKIP_CPU_SYNC);
	buf->sgt_mapped = false;
err_free_sgt:
	sg_free_table(&buf->sgt);
err_unpin:
	unpin_user_pages(buf->pages, nr_pages);
err_free_pages:
	kvfree(buf->pages);
err_uncharge:
	npu40_memlock_uncharge(buf->mm, nr_pages, buf->charged_memlock);
err_drop_mm:
	mmdrop(buf->mm);
err_free_buf:
	kfree(buf);
err_unreserve:
	atomic64_sub((s64)pin_bytes, &dev->dev_pinned_bytes);
	if (temporary)
		mutex_lock(&fd->dma_mutex);
	fd->pinned_bytes -= pin_bytes;
	if (temporary)
		mutex_unlock(&fd->dma_mutex);
	*err_out = ret;
	return NULL;
}

static struct npu40_dma_buf *npu40_fd_find_dma_locked(struct npu40_fd *fd,
						      u64 user_ptr)
{
	struct npu40_dma_buf *buf;

	list_for_each_entry(buf, &fd->dma_bufs, fd_node) {
		if (buf->user_ptr == user_ptr)
			return buf;
	}
	return NULL;
}

int npu40_dma_alloc_ioctl(struct npu40_fd *fd, const struct npu40_dma_mem *req)
{
	struct npu40_dev *dev = fd->dev;
	enum dma_data_direction dir;
	struct npu40_dma_buf *buf;
	int ret = 0;

	if (READ_ONCE(dev->dma_quarantined))
		return -EIO;

	dir = npu40_dir_from_uapi(req->direction);
	if (dir == DMA_NONE || req->user_ptr == 0ULL || req->byte_size == 0ULL ||
	    req->byte_size > npu40_get_max_dma_bytes())
		return -EINVAL;

	mutex_lock(&fd->dma_mutex);
	if (npu40_fd_find_dma_locked(fd, req->user_ptr)) {
		mutex_unlock(&fd->dma_mutex);
		return -EEXIST;
	}

	buf = npu40_dma_buf_create(fd, req->user_ptr, req->byte_size, dir,
				   false, &ret);
	if (!buf) {
		mutex_unlock(&fd->dma_mutex);
		return ret;
	}

	list_add_tail(&buf->fd_node, &fd->dma_bufs);
	mutex_unlock(&fd->dma_mutex);
	return 0;
}

int npu40_dma_free_ioctl(struct npu40_fd *fd, const struct npu40_dma_mem *req)
{
	struct npu40_dev *dev = fd->dev;
	struct npu40_dma_buf *buf;
	bool was_busy;
	bool quarantined;

	mutex_lock(&fd->dma_mutex);
	buf = npu40_fd_find_dma_locked(fd, req->user_ptr);
	if (!buf) {
		mutex_unlock(&fd->dma_mutex);
		return -ENOENT;
	}

	/* Always remove registration key from lookup table. */
	list_del_init(&buf->fd_node);
	buf->unregistered = true;
	was_busy = buf->busy;
	quarantined = READ_ONCE(dev->dma_quarantined);
	if (!was_busy && !quarantined)
		fd->pinned_bytes -= buf->pinned_bytes;
	mutex_unlock(&fd->dma_mutex);

	kref_put(&buf->kref, npu40_dma_buf_release);

	if (quarantined)
		return -EIO;
	if (was_busy)
		return -EBUSY;
	return 0;
}

static int npu40_dma_run_channel(struct npu40_dev *dev, u32 ch_idx,
				 struct npu40_dma_buf *buf, u64 phy_addr,
				 u64 byte_size, enum dma_data_direction dir,
				 bool use_poll, u32 poll_us)
{
	struct npu40_dma_ch *ch = &dev->dma_ch[ch_idx];
	u32 irq_bits = BIT(ch_idx) | BIT(ch_idx + 8U);
	u32 ctrl, stat;
	int ret = 0;
	int stop_rc;

	mutex_lock(&ch->mutex);

	if (!READ_ONCE(dev->online)) {
		ret = -ENODEV;
		goto out_unlock;
	}
	if (READ_ONCE(dev->dma_quarantined)) {
		ret = -EIO;
		goto out_unlock;
	}

	/* 1. Clear pending channel IRQ bits and reset software state. */
	npu40_bar0_write(dev, NPU40_BREG_ISTATUS_HOST, irq_bits);
	atomic_set(&ch->state, NPU40_DMA_CH_READY);

	/* 2. Program addresses and interface params. */
	if (dir == DMA_TO_DEVICE) {
		npu40_dreg_write(dev, ch_idx, NPU40_DREG_SRC_PARAM,
				 NPU40_DPARAM_PCIE_HOST);
		npu40_dreg_write(dev, ch_idx, NPU40_DREG_DST_PARAM,
				 NPU40_DPARAM_AXI_CARD);
		npu40_dreg_write(dev, ch_idx, NPU40_DREG_SRC_ADDR_L,
				 (u32)buf->first_desc_dma);
		npu40_dreg_write(dev, ch_idx, NPU40_DREG_SRC_ADDR_H,
				 (u32)((u64)buf->first_desc_dma >> 32));
		npu40_dreg_write(dev, ch_idx, NPU40_DREG_DST_ADDR_L,
				 (u32)phy_addr);
		npu40_dreg_write(dev, ch_idx, NPU40_DREG_DST_ADDR_H,
				 (u32)(phy_addr >> 32));
	} else {
		npu40_dreg_write(dev, ch_idx, NPU40_DREG_SRC_PARAM,
				 NPU40_DPARAM_AXI_CARD);
		npu40_dreg_write(dev, ch_idx, NPU40_DREG_DST_PARAM,
				 NPU40_DPARAM_PCIE_HOST);
		npu40_dreg_write(dev, ch_idx, NPU40_DREG_SRC_ADDR_L,
				 (u32)phy_addr);
		npu40_dreg_write(dev, ch_idx, NPU40_DREG_SRC_ADDR_H,
				 (u32)(phy_addr >> 32));
		npu40_dreg_write(dev, ch_idx, NPU40_DREG_DST_ADDR_L,
				 (u32)buf->first_desc_dma);
		npu40_dreg_write(dev, ch_idx, NPU40_DREG_DST_ADDR_H,
				 (u32)((u64)buf->first_desc_dma >> 32));
	}

	/* 3. Ensure channel is halted before start. */
	ctrl = npu40_dreg_read(dev, ch_idx, NPU40_DREG_CONTROL);
	if (ctrl == NPU40_MMIO_DEAD) {
		ret = -ENODEV;
		goto out_unlock;
	}
	if (ctrl & NPU40_DCTRL_ENABLE) {
		stop_rc = npu40_dma_stop_channel(dev, ch_idx, true);
		if (stop_rc) {
			if (pci_device_is_present(dev->pdev)) {
				pci_clear_master(dev->pdev);
				WRITE_ONCE(dev->dma_quarantined, true);
				ret = -EIO;
			} else {
				ret = -ENODEV;
			}
			goto out_unlock;
		}
		ctrl = npu40_dreg_read(dev, ch_idx, NPU40_DREG_CONTROL);
		if (ctrl == NPU40_MMIO_DEAD) {
			ret = -ENODEV;
			goto out_unlock;
		}
	}

	/* 4. Write length and start engine. */
	npu40_dreg_write(dev, ch_idx, NPU40_DREG_LENGTH, (u32)byte_size);

	ctrl &= ~NPU40_DCTRL_CLEAR_MASK;
	ctrl |= NPU40_DCTRL_ENABLE | NPU40_DCTRL_SG_MODE |
		NPU40_DCTRL_STOP_ON_LEN | NPU40_DCTRL_STOP_ON_ERR;
	if (dir == DMA_TO_DEVICE)
		ctrl |= NPU40_DCTRL_SRC_SG;
	else
		ctrl |= NPU40_DCTRL_DST_SG;
	if (!use_poll)
		ctrl |= NPU40_DCTRL_IRQ_END | NPU40_DCTRL_IRQ_ERR |
			NPU40_DCTRL_IRQ_IF_PCI;

	npu40_dreg_write(dev, ch_idx, NPU40_DREG_CONTROL, ctrl);

	/* 5/6. Wait for completion via polled fast path or IRQ path. */
	if (use_poll) {
		ktime_t start = ktime_get();
		ktime_t deadline = ktime_add_us(start, poll_us);

		for (;;) {
			s64 elapsed_us;

			stat = npu40_dreg_read(dev, ch_idx, NPU40_DREG_STATUS);
			if (stat == NPU40_MMIO_DEAD) {
				ret = -ENODEV;
				break;
			}
			if (stat & NPU40_DSTAT_ERR_MASK) {
				ret = -EIO;
				break;
			}
			if (stat & NPU40_DSTAT_DONE_MASK) {
				npu40_bar0_write(dev, NPU40_BREG_ISTATUS_HOST,
						 irq_bits);
				ret = 0;
				break;
			}
			if (stat & NPU40_DSTAT_STOPPED) {
				ret = -EIO;
				break;
			}
			if (!READ_ONCE(dev->online)) {
				ret = -ENODEV;
				break;
			}
			if (signal_pending(current)) {
				ret = -ERESTARTSYS;
				break;
			}
			if (ktime_after(ktime_get(), deadline)) {
				ret = -ETIMEDOUT;
				break;
			}

			elapsed_us = ktime_us_delta(ktime_get(), start);
			if (elapsed_us < 50)
				cpu_relax();
			else if (elapsed_us < 500)
				cond_resched();
			else
				usleep_range(20, 50);
		}
	} else {
		unsigned long timeout =
			msecs_to_jiffies(npu40_dma_irq_timeout_ms(byte_size));
		long wret;

		wret = wait_event_interruptible_timeout(
			ch->wq,
			atomic_read(&ch->state) != NPU40_DMA_CH_READY ||
				!READ_ONCE(dev->online),
			timeout);

		if (!READ_ONCE(dev->online)) {
			ret = -ENODEV;
		} else if (wret == -ERESTARTSYS) {
			ret = -ERESTARTSYS;
		} else if (wret == 0) {
			ret = -ETIMEDOUT;
		} else {
			stat = npu40_dreg_read(dev, ch_idx, NPU40_DREG_STATUS);
			if (stat == NPU40_MMIO_DEAD)
				ret = -ENODEV;
			else if ((stat & NPU40_DSTAT_ERR_MASK) ||
				 !(stat & NPU40_DSTAT_DONE_MASK))
				ret = -EIO;
			else
				ret = 0;
		}
	}

	if (ret == -ETIMEDOUT) {
		u32 prc = npu40_dreg_read(dev, ch_idx, NPU40_DREG_PRC_LENGTH);
		u32 st = npu40_dreg_read(dev, ch_idx, NPU40_DREG_STATUS);

		dev_warn(&dev->pdev->dev,
			 "DMA ch%u timeout (len=%llu processed=%u status=0x%08x)\n",
			 ch_idx, (unsigned long long)byte_size, prc, st);
	}

	/* 7. Mandatory stop/quiesce verification. */
	stop_rc = npu40_dma_stop_channel(dev, ch_idx, ret != 0);
	if (stop_rc) {
		if (pci_device_is_present(dev->pdev)) {
			dev_err(&dev->pdev->dev,
				"DMA ch%u failed to quiesce; entering quarantine\n",
				ch_idx);
			pci_clear_master(dev->pdev);
			WRITE_ONCE(dev->dma_quarantined, true);
			ret = -EIO;
		} else if (ret == 0) {
			ret = -ENODEV;
		}
	} else if (ret != 0 && !use_poll && pci_device_is_present(dev->pdev)) {
		npu40_bar0_write(dev, NPU40_BREG_ISTATUS_HOST, irq_bits);
		(void)npu40_bar0_read(dev, NPU40_BREG_ISTATUS_HOST);
		npu40_irq_sync_dma_ch(dev, ch_idx);
	}

out_unlock:
	mutex_unlock(&ch->mutex);
	return ret;
}

int npu40_dma_xfer_common(struct npu40_fd *fd, u64 phy_addr, u64 user_ptr,
			  u64 byte_size, u32 byte_offset, u32 direction,
			  u32 poll_timeout_us, u32 flags, bool explicit_poll)
{
	struct npu40_dev *dev = fd->dev;
	enum dma_data_direction dir;
	struct npu40_dma_buf *reg_buf;
	struct npu40_dma_buf *xfer_buf;
	bool temp_pin = false;
	bool use_poll;
	u32 poll_thresh, poll_us, ch_idx;
	int ret;

	if (!READ_ONCE(dev->online))
		return -ENODEV;
	if (READ_ONCE(dev->dma_quarantined))
		return -EIO;

	if (direction != NPU40_DMA_DIR_H2D && direction != NPU40_DMA_DIR_D2H)
		return -EINVAL;
	dir = npu40_dir_from_uapi(direction);

	if (explicit_poll) {
		if (flags & ~(NPU40_DMA_FLAG_FORCE_IRQ |
			      NPU40_DMA_FLAG_FORCE_POLL))
			return -EINVAL;
		if ((flags & NPU40_DMA_FLAG_FORCE_IRQ) &&
		    (flags & NPU40_DMA_FLAG_FORCE_POLL))
			return -EINVAL;
	}

	if (!npu40_dma_phys_valid(phy_addr, byte_size, dev->subsys.dram_banks))
		return -EINVAL;

	mutex_lock(&fd->dma_mutex);
	reg_buf = npu40_fd_find_dma_locked(fd, user_ptr);
	if (!reg_buf) {
		mutex_unlock(&fd->dma_mutex);
		return -ENOENT;
	}

	if (reg_buf->dir != DMA_BIDIRECTIONAL && reg_buf->dir != dir) {
		mutex_unlock(&fd->dma_mutex);
		return -EINVAL;
	}

	ret = npu40_dma_bounds_valid(reg_buf->byte_size, byte_offset, byte_size,
				     npu40_get_max_dma_bytes());
	if (ret) {
		mutex_unlock(&fd->dma_mutex);
		return ret;
	}

	if (reg_buf->busy) {
		mutex_unlock(&fd->dma_mutex);
		return -EBUSY;
	}

	reg_buf->busy = true;
	kref_get(&reg_buf->kref);
	mutex_unlock(&fd->dma_mutex);

	if (byte_offset == 0U && byte_size == reg_buf->byte_size) {
		xfer_buf = reg_buf;
		npu40_reset_desc_statuses(xfer_buf);
	} else {
		u64 sub_ptr = user_ptr + (u64)byte_offset;

		xfer_buf = npu40_dma_buf_create(fd, sub_ptr, byte_size, dir,
						true, &ret);
		if (!xfer_buf)
			goto out_release_reg;
		temp_pin = true;
	}

	npu40_dma_buf_sync_for_device(dev, xfer_buf, dir);

	if (dir == DMA_TO_DEVICE)
		ch_idx = (atomic_fetch_inc(&dev->h2d_rr) & 1) ? 2U : 0U;
	else
		ch_idx = (atomic_fetch_inc(&dev->d2h_rr) & 1) ? 3U : 1U;

	poll_thresh = npu40_get_poll_dma_threshold();
	if (explicit_poll) {
		use_poll = !(flags & NPU40_DMA_FLAG_FORCE_IRQ) &&
			   poll_thresh > 0U && byte_size <= poll_thresh;
		poll_us = npu40_dma_clamp_poll_us(poll_timeout_us);
	} else {
		use_poll = (poll_thresh > 0U && byte_size <= poll_thresh);
		poll_us = NPU40_DMA_DEFAULT_POLL_US;
	}

	ret = npu40_dma_run_channel(dev, ch_idx, xfer_buf, phy_addr, byte_size,
				    dir, use_poll, poll_us);

	if (ret == 0 && dir == DMA_FROM_DEVICE) {
		npu40_dma_buf_sync_for_cpu(dev, xfer_buf, dir);
		xfer_buf->dirty = true;
	}

	if (temp_pin) {
		if (!READ_ONCE(dev->dma_quarantined)) {
			mutex_lock(&fd->dma_mutex);
			fd->pinned_bytes -= xfer_buf->pinned_bytes;
			mutex_unlock(&fd->dma_mutex);
		}
		kref_put(&xfer_buf->kref, npu40_dma_buf_release);
	}

out_release_reg:
	mutex_lock(&fd->dma_mutex);
	reg_buf->busy = false;
	if (reg_buf->unregistered && !READ_ONCE(dev->dma_quarantined))
		fd->pinned_bytes -= reg_buf->pinned_bytes;
	mutex_unlock(&fd->dma_mutex);

	kref_put(&reg_buf->kref, npu40_dma_buf_release);
	return ret;
}

void npu40_dma_release_fd(struct npu40_fd *fd)
{
	struct npu40_dma_buf *buf, *tmp;
	LIST_HEAD(local_list);

	mutex_lock(&fd->dma_mutex);
	list_splice_init(&fd->dma_bufs, &local_list);
	fd->pinned_bytes = 0;
	mutex_unlock(&fd->dma_mutex);

	list_for_each_entry_safe(buf, tmp, &local_list, fd_node) {
		list_del_init(&buf->fd_node);
		buf->unregistered = true;
		kref_put(&buf->kref, npu40_dma_buf_release);
	}
}

void npu40_dma_wake_all(struct npu40_dev *dev)
{
	u32 c;

	for (c = 0; c < NPU40_DMA_NUM_CHANNELS; c++)
		wake_up_all(&dev->dma_ch[c].wq);
}

void npu40_quarantine_ddr_add(struct npu40_dev *dev, struct npu40_ddr_alloc *a)
{
	mutex_lock(&dev->quarantine_mutex);
	list_add_tail(&a->node, &dev->quarantine_ddr_list);
	mutex_unlock(&dev->quarantine_mutex);
}

void npu40_quarantine_drain(struct npu40_dev *dev)
{
	struct npu40_dma_buf *buf, *tmp_buf;
	struct npu40_ddr_alloc *ddr, *tmp_ddr;
	LIST_HEAD(dma_list);
	LIST_HEAD(ddr_list);

	mutex_lock(&dev->quarantine_mutex);
	list_splice_init(&dev->quarantine_dma_list, &dma_list);
	list_splice_init(&dev->quarantine_ddr_list, &ddr_list);
	WRITE_ONCE(dev->dma_quarantined, false);
	mutex_unlock(&dev->quarantine_mutex);

	list_for_each_entry_safe(buf, tmp_buf, &dma_list, quarantine_node) {
		list_del_init(&buf->quarantine_node);
		npu40_dma_buf_destroy_now(buf);
	}

	mutex_lock(&dev->ddr_mutex);
	list_for_each_entry_safe(ddr, tmp_ddr, &ddr_list, node) {
		list_del(&ddr->node);
		(void)npu40_ddr_pool_free(&dev->ddr_pool, ddr->phy_addr,
					  ddr->byte_size);
		kfree(ddr);
	}
	mutex_unlock(&dev->ddr_mutex);
}

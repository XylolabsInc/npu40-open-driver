// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>

#include "npu40_drv.h"

void npu40_core_init(struct npu40_dev *dev)
{
	u32 seq;

	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		struct npu40_core *c = &dev->cores[seq];

		c->seq = seq;
		npu40_core_topology(seq, &c->cluster, &c->hw_core);
		c->state = NPU40_CORE_STATE_IDLE;
		c->quiescing = false;
		c->owner = NULL;
		c->last_grant_count = 0;
		atomic64_set(&c->nr_infers, 0);
	}
	dev->global_lock_count = 0;
}

static inline u64 npu40_hw_core_phys(u32 cluster, u32 hw_core)
{
	return NPU40_PHYS_REG_START + ((u64)cluster * 0x1000ULL) +
	       ((u64)hw_core * 0x100ULL);
}

static u32 npu40_core_free_mask_locked(struct npu40_dev *dev)
{
	u32 mask = 0;
	u32 seq;

	lockdep_assert_held(&dev->core_mutex);
	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		if (!dev->cores[seq].owner && !dev->cores[seq].quiescing)
			mask |= BIT(seq);
	}
	return mask;
}

static void npu40_core_try_grant_locked(struct npu40_dev *dev)
{
	struct npu40_lock_waiter *w, *tmp;
	u32 blocked_mask = 0;

	lockdep_assert_held(&dev->core_mutex);

	list_for_each_entry_safe(w, tmp, &dev->lock_waiters, node) {
		u32 free_mask = npu40_core_free_mask_locked(dev);
		u32 avail = free_mask & ~blocked_mask;
		u32 grant = npu40_select_grant_mask(w->req_mask, w->mode, avail);

		if (grant != 0U) {
			u64 max_prev = 0;
			u32 seq;
			unsigned long flags;

			dev->global_lock_count++;
			spin_lock_irqsave(&dev->toggle_lock, flags);
			for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
				if (!(grant & BIT(seq)))
					continue;
				if (dev->cores[seq].last_grant_count > max_prev)
					max_prev = dev->cores[seq].last_grant_count;
				dev->cores[seq].last_grant_count =
					dev->global_lock_count;
				dev->cores[seq].owner = w->fd;
				dev->cores[seq].state = NPU40_CORE_STATE_IDLE;
			}
			spin_unlock_irqrestore(&dev->toggle_lock, flags);

			w->granted_mask = grant;
			w->last_lock_count = max_prev;
			w->current_lock_count = dev->global_lock_count;
			w->status = 0;
			w->completed = true;
			list_del_init(&w->node);
			complete(&w->done);
		} else {
			/* Strict FIFO per requested core slot. */
			blocked_mask |= w->req_mask;
		}
	}
}

void npu40_core_rollback_lock(struct npu40_fd *fd, u32 granted_mask)
{
	struct npu40_dev *dev = fd->dev;
	unsigned long flags;
	u32 seq;

	if (!granted_mask)
		return;

	mutex_lock(&dev->core_mutex);
	spin_lock_irqsave(&dev->toggle_lock, flags);
	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		if ((granted_mask & BIT(seq)) && dev->cores[seq].owner == fd &&
		    !dev->cores[seq].quiescing &&
		    dev->cores[seq].state == NPU40_CORE_STATE_IDLE) {
			dev->cores[seq].owner = NULL;
			dev->cores[seq].state = NPU40_CORE_STATE_IDLE;
		}
	}
	spin_unlock_irqrestore(&dev->toggle_lock, flags);
	npu40_core_try_grant_locked(dev);
	mutex_unlock(&dev->core_mutex);
}

int npu40_core_lock_ioctl(struct npu40_fd *fd, struct npu40_core_lock *req)
{
	struct npu40_dev *dev = fd->dev;
	struct npu40_lock_waiter w;
	u32 req_mask;
	int ret;

	req_mask = npu40_normalize_core_sel(req->cores);
	ret = npu40_validate_lock_req(req_mask, req->mode);
	if (ret)
		return ret;

	memset(&w, 0, sizeof(w));
	INIT_LIST_HEAD(&w.node);
	init_completion(&w.done);
	w.fd = fd;
	w.req_mask = req_mask;
	w.mode = req->mode;

	mutex_lock(&dev->core_mutex);
	if (!READ_ONCE(dev->online)) {
		mutex_unlock(&dev->core_mutex);
		return -ENODEV;
	}

	list_add_tail(&w.node, &dev->lock_waiters);
	npu40_core_try_grant_locked(dev);

	if (!w.completed) {
		mutex_unlock(&dev->core_mutex);
		ret = wait_for_completion_interruptible(&w.done);
		mutex_lock(&dev->core_mutex);

		if (!w.completed) {
			list_del_init(&w.node);
			npu40_core_try_grant_locked(dev);
			mutex_unlock(&dev->core_mutex);
			return -ERESTARTSYS;
		}

		if (ret != 0) {
			if (w.status == 0 && w.granted_mask != 0U) {
				unsigned long flags;
				u32 seq;

				spin_lock_irqsave(&dev->toggle_lock, flags);
				for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
					if ((w.granted_mask & BIT(seq)) &&
					    dev->cores[seq].owner == fd) {
						dev->cores[seq].owner = NULL;
						dev->cores[seq].state =
							NPU40_CORE_STATE_IDLE;
					}
				}
				spin_unlock_irqrestore(&dev->toggle_lock, flags);
				npu40_core_try_grant_locked(dev);
			}
			mutex_unlock(&dev->core_mutex);
			return -ERESTARTSYS;
		}
	}
	mutex_unlock(&dev->core_mutex);

	if (w.status != 0)
		return w.status;

	npu40_mask_to_core_sel(w.granted_mask, req->cores);
	req->last_lock_count = w.last_lock_count;
	req->current_lock_count = w.current_lock_count;
	return 0;
}

static void npu40_sample_dbg_deps(struct npu40_dev *dev, u32 seq,
				  u16 out[NPU40_CREG_DBG_DEP_COUNT * 2])
{
	u64 base = npu40_core_base_phys(seq);
	u32 i;

	npu40_reg_write(dev, base + NPU40_CREG_DBG_CFG, NPU40_DBG_CFG_RUN);
	for (i = 0; i < NPU40_CREG_DBG_DEP_COUNT; i++) {
		u32 v = npu40_reg_read(dev,
				       base + NPU40_CREG_DBG_DEP_BASE + i * 4U);
		out[i] = (u16)(v & 0xFFFFU);
	}

	npu40_reg_write(dev, base + NPU40_CREG_DBG_CFG, NPU40_DBG_CFG_DONE);
	for (i = 0; i < NPU40_CREG_DBG_DEP_COUNT; i++) {
		u32 v = npu40_reg_read(dev,
				       base + NPU40_CREG_DBG_DEP_BASE + i * 4U);
		out[NPU40_CREG_DBG_DEP_COUNT + i] = (u16)(v & 0xFFFFU);
	}
}

static void npu40_pulse_core_soft_reset(struct npu40_dev *dev, u64 base)
{
	npu40_reg_write(dev, base + NPU40_CREG_CONTROL, NPU40_CCTRL_SOFT_RESET);
	(void)npu40_reg_read(dev, base + NPU40_CREG_CONTROL);
	udelay(1);
	npu40_reg_write(dev, base + NPU40_CREG_CONTROL, NPU40_CCTRL_NORMAL);
	(void)npu40_reg_read(dev, base + NPU40_CREG_CONTROL);
}

struct npu40_dep_snaps {
	u16 a[NPU40_NUM_CORES][NPU40_CREG_DBG_DEP_COUNT * 2];
	u16 b[NPU40_NUM_CORES][NPU40_CREG_DBG_DEP_COUNT * 2];
};

static void npu40_quiesce_running_cores(struct npu40_dev *dev, u32 running_mask)
{
	struct npu40_dep_snaps *snaps;
	int attempt;
	u32 seq;

	if (!running_mask || !pci_device_is_present(dev->pdev))
		return;

	snaps = kzalloc(sizeof(*snaps), GFP_KERNEL);

	for (attempt = 0; attempt < 2; attempt++) {
		bool all_quiet = true;

		for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
			u32 cl, hw;

			if (!(running_mask & BIT(seq)))
				continue;

			npu40_core_topology(seq, &cl, &hw);
			npu40_reg_write(dev, npu40_hw_core_phys(cl, hw) +
						     NPU40_CREG_CONTROL,
					NPU40_CCTRL_STOP);
			if (hw == 8U) {
				u32 l;

				for (l = 0; l < 4U; l++)
					npu40_reg_write(
						dev,
						npu40_hw_core_phys(cl, l) +
							NPU40_CREG_CONTROL,
						NPU40_CCTRL_STOP);
			}
		}

		msleep(20);
		if (!pci_device_is_present(dev->pdev)) {
			kfree(snaps);
			return;
		}

		if (snaps) {
			for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
				if (running_mask & BIT(seq))
					npu40_sample_dbg_deps(dev, seq,
							      snaps->a[seq]);
			}
		}

		msleep(20);
		if (!pci_device_is_present(dev->pdev)) {
			kfree(snaps);
			return;
		}

		if (snaps) {
			for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
				if (!(running_mask & BIT(seq)))
					continue;
				npu40_sample_dbg_deps(dev, seq, snaps->b[seq]);
				if (memcmp(snaps->a[seq], snaps->b[seq],
					   sizeof(snaps->a[seq])) != 0)
					all_quiet = false;
			}
		}

		if (all_quiet)
			break;
	}

	kfree(snaps);

	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		u32 cl, hw;
		unsigned long flags;
		u32 raw;

		if (!(running_mask & BIT(seq)))
			continue;

		npu40_core_topology(seq, &cl, &hw);
		if (hw == 8U) {
			u64 irq_reg = NPU40_CLREG_IRQ_PHYS(cl);

			if (npu40_reg_read(dev, irq_reg) != 0U)
				npu40_reg_write(dev, irq_reg, 0U);
		}

		npu40_pulse_core_soft_reset(dev, npu40_hw_core_phys(cl, hw));
		if (hw == 8U) {
			u32 l;

			for (l = 0; l < 4U; l++)
				npu40_pulse_core_soft_reset(
					dev, npu40_hw_core_phys(cl, l));
		}

		spin_lock_irqsave(&dev->toggle_lock, flags);
		raw = npu40_reg_read(dev, NPU40_REG_DONE_TOGGLE);
		if (raw != NPU40_MMIO_DEAD) {
			dev->toggle_cached =
				(dev->toggle_cached & ~BIT(seq)) |
				(raw & BIT(seq));
		}
		spin_unlock_irqrestore(&dev->toggle_lock, flags);
	}
}

int npu40_core_unlock_ioctl(struct npu40_fd *fd, struct npu40_core_sel *req)
{
	struct npu40_dev *dev = fd->dev;
	u32 mask;
	u32 running_mask = 0;
	unsigned long flags;
	u32 seq;

	mask = npu40_normalize_core_sel(req->cores);
	if (mask == 0U)
		return -EINVAL;

	mutex_lock(&dev->core_mutex);
	if (READ_ONCE(dev->online))
		npu40_toggle_process_completions(dev);

	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		if (!(mask & BIT(seq)))
			continue;
		if (dev->cores[seq].owner != fd) {
			mutex_unlock(&dev->core_mutex);
			return -EACCES;
		}
		if (dev->cores[seq].quiescing) {
			mutex_unlock(&dev->core_mutex);
			return -EBUSY;
		}
	}

	spin_lock_irqsave(&dev->toggle_lock, flags);
	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		if (!(mask & BIT(seq)))
			continue;
		dev->cores[seq].quiescing = true;
		if (dev->cores[seq].state == NPU40_CORE_STATE_RUNNING)
			running_mask |= BIT(seq);
	}
	spin_unlock_irqrestore(&dev->toggle_lock, flags);
	mutex_unlock(&dev->core_mutex);
	wake_up_all(&dev->core_wq);

	if (running_mask && READ_ONCE(dev->online))
		npu40_quiesce_running_cores(dev, running_mask);

	mutex_lock(&dev->core_mutex);
	spin_lock_irqsave(&dev->toggle_lock, flags);
	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		if (!(mask & BIT(seq)))
			continue;
		dev->cores[seq].quiescing = false;
		dev->cores[seq].state = NPU40_CORE_STATE_IDLE;
		if (dev->cores[seq].owner == fd)
			dev->cores[seq].owner = NULL;
	}
	spin_unlock_irqrestore(&dev->toggle_lock, flags);

	npu40_core_try_grant_locked(dev);
	mutex_unlock(&dev->core_mutex);
	wake_up_all(&dev->core_wq);
	return 0;
}

int npu40_core_post_infer(struct npu40_fd *fd, u32 mask, bool use_cq, u32 cq_val)
{
	struct npu40_dev *dev = fd->dev;
	unsigned long flags;
	u32 seq;
	int ret = 0;

	if (mask == 0U || (mask & ~NPU40_CORE_MASK_ALL) != 0U)
		return -EINVAL;

	mutex_lock(&dev->core_mutex);
	if (!READ_ONCE(dev->online)) {
		mutex_unlock(&dev->core_mutex);
		return -ENODEV;
	}

	/* Sync DONE_TOGGLE in case userspace detected completion via mmap first. */
	npu40_toggle_process_completions(dev);

	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		if (!(mask & BIT(seq)))
			continue;
		if (dev->cores[seq].owner != fd) {
			mutex_unlock(&dev->core_mutex);
			return -EACCES;
		}
		if (dev->cores[seq].quiescing) {
			mutex_unlock(&dev->core_mutex);
			return -EBUSY;
		}
	}

	spin_lock_irqsave(&dev->toggle_lock, flags);
	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		if (!(mask & BIT(seq)))
			continue;
		if (dev->cores[seq].state == NPU40_CORE_STATE_RUNNING) {
			spin_unlock_irqrestore(&dev->toggle_lock, flags);
			mutex_unlock(&dev->core_mutex);
			return -EBUSY;
		}
	}
	spin_unlock_irqrestore(&dev->toggle_lock, flags);

	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		u64 base = npu40_core_base_phys(seq);
		u32 raw_toggle, rb;

		if (!(mask & BIT(seq)))
			continue;

		spin_lock_irqsave(&dev->toggle_lock, flags);
		raw_toggle = npu40_reg_read(dev, NPU40_REG_DONE_TOGGLE);
		if (raw_toggle == NPU40_MMIO_DEAD) {
			spin_unlock_irqrestore(&dev->toggle_lock, flags);
			ret = -ENODEV;
			break;
		}
		dev->toggle_cached = (dev->toggle_cached & ~BIT(seq)) |
				     (raw_toggle & BIT(seq));
		dev->cores[seq].state = NPU40_CORE_STATE_RUNNING;
		spin_unlock_irqrestore(&dev->toggle_lock, flags);

		if (!use_cq) {
			npu40_reg_write(dev, base + NPU40_CREG_CONTROL,
					NPU40_CCTRL_SOFT_RESET);
			(void)npu40_reg_read(dev, base + NPU40_CREG_CONTROL);
			udelay(1);

			npu40_reg_write(dev, base + NPU40_CREG_CONTROL,
					NPU40_CCTRL_DIRECT_LAUNCH);
			(void)npu40_reg_read(dev, base + NPU40_CREG_CONTROL);
			udelay(1);

			npu40_reg_write(dev, base + NPU40_CREG_CONTROL,
					NPU40_CCTRL_NORMAL);
			rb = npu40_reg_read(dev, base + NPU40_CREG_CONTROL);
		} else {
			npu40_reg_write(dev, base + NPU40_CREG_CONTROL,
					NPU40_CCTRL_CQ_LAUNCH);
			(void)npu40_reg_read(dev, base + NPU40_CREG_CONTROL);
			udelay(1);

			npu40_reg_write(dev, base + NPU40_CREG_CMD_IN,
					NPU40_CQ_HEADER_W0);
			npu40_reg_write(dev, base + NPU40_CREG_CMD_IN,
					NPU40_CQ_HEADER_W1);
			npu40_reg_write(dev, base + NPU40_CREG_CMD_IN, cq_val);
			npu40_reg_write(dev, base + NPU40_CREG_CMD_IN,
					NPU40_CQ_TRAILER_W3);
			rb = npu40_reg_read(dev, base + NPU40_CREG_CONTROL);
		}

		if (rb == NPU40_MMIO_DEAD) {
			spin_lock_irqsave(&dev->toggle_lock, flags);
			dev->cores[seq].state = NPU40_CORE_STATE_IDLE;
			spin_unlock_irqrestore(&dev->toggle_lock, flags);
			ret = -ENODEV;
			break;
		}

		atomic64_inc(&dev->cores[seq].nr_infers);
	}

	if (ret == 0)
		npu40_proc_add_infer(dev, fd->tgid);

	mutex_unlock(&dev->core_mutex);
	return ret;
}

static int npu40_cores_wait_state(struct npu40_dev *dev, struct npu40_fd *fd,
				  u32 mask)
{
	unsigned long flags;
	int state = 1;
	u32 seq;

	spin_lock_irqsave(&dev->toggle_lock, flags);
	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		if (!(mask & BIT(seq)))
			continue;
		if (dev->cores[seq].owner != fd) {
			state = -EACCES;
			break;
		}
		if (dev->cores[seq].quiescing) {
			state = -EBUSY;
			break;
		}
		if (dev->cores[seq].state == NPU40_CORE_STATE_RUNNING)
			state = 0;
	}
	spin_unlock_irqrestore(&dev->toggle_lock, flags);
	return state;
}

static void npu40_log_core_timeout(struct npu40_dev *dev, u32 mask)
{
	u32 seq;

	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		if (!(mask & BIT(seq)))
			continue;
		if (dev->cores[seq].state == NPU40_CORE_STATE_RUNNING) {
			u32 st = npu40_reg_read(dev, npu40_core_base_phys(seq) +
							     NPU40_CREG_STATUS);

			dev_warn(&dev->pdev->dev,
				 "core %u wait timeout (status=0x%08x)\n",
				 seq, st);
		}
	}
}

int npu40_core_wait_done(struct npu40_fd *fd, u32 mask, s64 timeout_ms)
{
	struct npu40_dev *dev = fd->dev;
	u64 clamped_ms;
	unsigned long flags;
	u32 seq;
	int ret = 0;

	if (timeout_ms < 0 || mask == 0U || (mask & ~NPU40_CORE_MASK_ALL) != 0U)
		return -EINVAL;

	clamped_ms = min_t(u64, (u64)timeout_ms, (u64)UINT_MAX);

	mutex_lock(&dev->core_mutex);
	if (!READ_ONCE(dev->online)) {
		mutex_unlock(&dev->core_mutex);
		return -ENODEV;
	}
	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		if (!(mask & BIT(seq)))
			continue;
		if (dev->cores[seq].owner != fd) {
			mutex_unlock(&dev->core_mutex);
			return -EACCES;
		}
		if (dev->cores[seq].quiescing) {
			mutex_unlock(&dev->core_mutex);
			return -EBUSY;
		}
	}
	mutex_unlock(&dev->core_mutex);

	if (dev->use_irq_signal) {
		unsigned long jiff = msecs_to_jiffies(clamped_ms);
		long wret;

		wret = wait_event_interruptible_timeout(
			dev->core_wq,
			npu40_cores_wait_state(dev, fd, mask) != 0 ||
				!READ_ONCE(dev->online),
			jiff);

		if (!READ_ONCE(dev->online)) {
			ret = -ENODEV;
		} else if (wret == -ERESTARTSYS) {
			ret = -ERESTARTSYS;
		} else {
			int ws = npu40_cores_wait_state(dev, fd, mask);

			if (ws < 0) {
				ret = ws;
			} else if (ws == 0 && wret == 0) {
				/* Recover from a missed IRQ before reporting timeout. */
				npu40_toggle_process_completions(dev);
				ws = npu40_cores_wait_state(dev, fd, mask);
				if (ws < 0) {
					ret = ws;
				} else if (ws == 0) {
					npu40_log_core_timeout(dev, mask);
					ret = -ETIMEDOUT;
				}
			}
		}
	} else {
		u64 poll_ms = min_t(u64, clamped_ms, 60000ULL);
		ktime_t deadline = ktime_add_ms(ktime_get(), (s64)poll_ms);

		for (;;) {
			int ws;

			npu40_toggle_process_completions(dev);
			ws = npu40_cores_wait_state(dev, fd, mask);
			if (ws != 0) {
				ret = (ws < 0) ? ws : 0;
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
				npu40_log_core_timeout(dev, mask);
				ret = -ETIMEDOUT;
				break;
			}
			usleep_range(50, 150);
		}
	}

	if (ret == 0) {
		spin_lock_irqsave(&dev->toggle_lock, flags);
		for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
			if ((mask & BIT(seq)) && dev->cores[seq].owner == fd &&
			    dev->cores[seq].state == NPU40_CORE_STATE_DONE)
				dev->cores[seq].state = NPU40_CORE_STATE_IDLE;
		}
		spin_unlock_irqrestore(&dev->toggle_lock, flags);
	}

	return ret;
}

int npu40_core_submit_batch(struct npu40_fd *fd, struct npu40_cq_batch *batch)
{
	u32 i;
	int ret = 0;

	batch->submitted = 0;

	if (batch->count == 0U || batch->count > NPU40_MAX_BATCH_OPS)
		return -EINVAL;
	if (batch->flags != 0U || batch->reserved != 0U)
		return -EINVAL;

	for (i = 0; i < batch->count; i++) {
		const struct npu40_cq_op *op = &batch->ops[i];
		bool use_cq;
		bool wait_done;

		if (op->core_mask == 0U ||
		    (op->core_mask & ~NPU40_CORE_MASK_ALL) != 0U)
			return -EINVAL;
		if (op->flags & ~(NPU40_OP_FLAG_USE_CQ | NPU40_OP_FLAG_WAIT_DONE))
			return -EINVAL;

		use_cq = !!(op->flags & NPU40_OP_FLAG_USE_CQ);
		wait_done = !!(op->flags & NPU40_OP_FLAG_WAIT_DONE);

		ret = npu40_core_post_infer(fd, op->core_mask, use_cq,
					    op->cq_value);
		if (ret)
			return ret;

		batch->submitted++;

		if (wait_done) {
			s64 tmo = op->timeout_ms ? (s64)op->timeout_ms : 5000LL;

			ret = npu40_core_wait_done(fd, op->core_mask, tmo);
			if (ret)
				return ret;
		}
	}

	return 0;
}

void npu40_core_release_fd(struct npu40_fd *fd)
{
	struct npu40_dev *dev = fd->dev;
	u32 owned_mask = 0;
	u32 running_mask = 0;
	unsigned long flags;
	u32 seq;

	mutex_lock(&dev->core_mutex);
	if (READ_ONCE(dev->online))
		npu40_toggle_process_completions(dev);

	spin_lock_irqsave(&dev->toggle_lock, flags);
	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		if (dev->cores[seq].owner != fd)
			continue;
		owned_mask |= BIT(seq);
		dev->cores[seq].quiescing = true;
		if (dev->cores[seq].state == NPU40_CORE_STATE_RUNNING)
			running_mask |= BIT(seq);
	}
	spin_unlock_irqrestore(&dev->toggle_lock, flags);
	mutex_unlock(&dev->core_mutex);

	if (!owned_mask)
		return;

	wake_up_all(&dev->core_wq);

	if (running_mask && READ_ONCE(dev->online))
		npu40_quiesce_running_cores(dev, running_mask);

	mutex_lock(&dev->core_mutex);
	spin_lock_irqsave(&dev->toggle_lock, flags);
	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		if (!(owned_mask & BIT(seq)))
			continue;
		dev->cores[seq].quiescing = false;
		dev->cores[seq].state = NPU40_CORE_STATE_IDLE;
		if (dev->cores[seq].owner == fd)
			dev->cores[seq].owner = NULL;
	}
	spin_unlock_irqrestore(&dev->toggle_lock, flags);

	npu40_core_try_grant_locked(dev);
	mutex_unlock(&dev->core_mutex);
}

void npu40_core_wake_all_offline(struct npu40_dev *dev)
{
	struct npu40_lock_waiter *w, *tmp;

	mutex_lock(&dev->core_mutex);
	list_for_each_entry_safe(w, tmp, &dev->lock_waiters, node) {
		w->status = -ENODEV;
		w->completed = true;
		list_del_init(&w->node);
		complete(&w->done);
	}
	mutex_unlock(&dev->core_mutex);

	wake_up_all(&dev->core_wq);
}

void npu40_core_reset_all_on_resume(struct npu40_dev *dev)
{
	unsigned long flags;
	u32 seq, cl;

	mutex_lock(&dev->core_mutex);

	if (pci_device_is_present(dev->pdev)) {
		npu40_quiesce_running_cores(dev, NPU40_CORE_MASK_ALL);
		for (cl = 0; cl < NPU40_NUM_CLUSTERS; cl++)
			npu40_reg_write(dev, NPU40_CLREG_IRQ_PHYS(cl), 0U);
	}

	spin_lock_irqsave(&dev->toggle_lock, flags);
	for (seq = 0; seq < NPU40_NUM_CORES; seq++) {
		dev->cores[seq].owner = NULL;
		dev->cores[seq].quiescing = false;
		dev->cores[seq].state = NPU40_CORE_STATE_IDLE;
	}
	spin_unlock_irqrestore(&dev->toggle_lock, flags);

	mutex_unlock(&dev->core_mutex);
}

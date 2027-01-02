// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#include <linux/interrupt.h>
#include <linux/pci.h>

#include "npu40_drv.h"

static const u32 npu40_dma_irq_vecs[8] = { 0, 1, 2, 3, 8, 9, 10, 11 };

void npu40_irq_enable_host(struct npu40_dev *dev)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->irq_lock, flags);
	npu40_bar0_write(dev, NPU40_BREG_IMASK_HOST, NPU40_IRQ_ALL_MASK);
	spin_unlock_irqrestore(&dev->irq_lock, flags);
}

void npu40_irq_disable_host(struct npu40_dev *dev)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->irq_lock, flags);
	npu40_bar0_write(dev, NPU40_BREG_IMASK_HOST, 0);
	spin_unlock_irqrestore(&dev->irq_lock, flags);
}

void npu40_toggle_sync_all_locked(struct npu40_dev *dev)
{
	unsigned long flags;
	u32 raw;

	spin_lock_irqsave(&dev->toggle_lock, flags);
	raw = npu40_reg_read(dev, NPU40_REG_DONE_TOGGLE);
	if (raw != NPU40_MMIO_DEAD)
		dev->toggle_cached = raw & NPU40_CORE_MASK_ALL;
	spin_unlock_irqrestore(&dev->toggle_lock, flags);
}

void npu40_toggle_process_completions(struct npu40_dev *dev)
{
	unsigned long flags;
	u32 raw, cur, changed;
	bool woke = false;
	u32 i;

	spin_lock_irqsave(&dev->toggle_lock, flags);
	raw = npu40_reg_read(dev, NPU40_REG_DONE_TOGGLE);
	if (raw == NPU40_MMIO_DEAD) {
		spin_unlock_irqrestore(&dev->toggle_lock, flags);
		return;
	}

	cur = raw & NPU40_CORE_MASK_ALL;
	changed = cur ^ dev->toggle_cached;
	dev->toggle_cached = cur;

	for (i = 0; i < NPU40_NUM_CORES; i++) {
		if ((changed & BIT(i)) &&
		    dev->cores[i].state == NPU40_CORE_STATE_RUNNING) {
			dev->cores[i].state = NPU40_CORE_STATE_DONE;
			woke = true;
		}
	}
	spin_unlock_irqrestore(&dev->toggle_lock, flags);

	if (woke)
		wake_up_all(&dev->core_wq);
}

static irqreturn_t npu40_dma_irq_hard(int irq, void *data)
{
	struct npu40_irq_ctx *ctx = data;
	struct npu40_dev *dev = ctx->dev;
	struct npu40_dma_ch *ch = &dev->dma_ch[ctx->ch_idx];
	u32 bit = BIT(ctx->vector);
	u32 status;

	(void)irq;

	status = npu40_bar0_read(dev, NPU40_BREG_ISTATUS_HOST);
	if (status == NPU40_MMIO_DEAD || !(status & bit))
		return IRQ_NONE;

	npu40_bar0_write(dev, NPU40_BREG_ISTATUS_HOST, bit);

	if (ctx->is_err)
		atomic_set(&ch->state, NPU40_DMA_CH_ERR);
	else
		atomic_cmpxchg(&ch->state, NPU40_DMA_CH_READY,
			       NPU40_DMA_CH_DONE);

	wake_up_interruptible(&ch->wq);
	return IRQ_HANDLED;
}

static irqreturn_t npu40_core_irq_hard(int irq, void *data)
{
	struct npu40_dev *dev = data;
	u32 status;

	(void)irq;

	status = npu40_bar0_read(dev, NPU40_BREG_ISTATUS_HOST);
	if (status == NPU40_MMIO_DEAD || !(status & NPU40_IRQ_CORE_DONE_BIT))
		return IRQ_NONE;

	npu40_bar0_write(dev, NPU40_BREG_ISTATUS_HOST, NPU40_IRQ_CORE_DONE_BIT);
	return IRQ_WAKE_THREAD;
}

static irqreturn_t npu40_core_irq_thread(int irq, void *data)
{
	struct npu40_dev *dev = data;

	(void)irq;

	npu40_toggle_process_completions(dev);
	return IRQ_HANDLED;
}

static irqreturn_t npu40_shared_irq_hard(int irq, void *data)
{
	struct npu40_dev *dev = data;
	u32 status;

	(void)irq;

	status = npu40_bar0_read(dev, NPU40_BREG_ISTATUS_HOST);
	if (status == NPU40_MMIO_DEAD || !(status & NPU40_IRQ_ALL_MASK))
		return IRQ_NONE;

	npu40_bar0_write(dev, NPU40_BREG_IMASK_HOST, 0);
	return IRQ_WAKE_THREAD;
}

static void npu40_shared_drain(struct npu40_dev *dev)
{
	int iter;

	for (iter = 0; iter < 64; iter++) {
		u32 status = npu40_bar0_read(dev, NPU40_BREG_ISTATUS_HOST);
		u32 c;

		if (status == NPU40_MMIO_DEAD)
			break;
		status &= NPU40_IRQ_ALL_MASK;
		if (!status)
			break;

		npu40_bar0_write(dev, NPU40_BREG_ISTATUS_HOST, status);

		for (c = 0; c < NPU40_DMA_NUM_CHANNELS; c++) {
			bool has_err = !!(status & BIT(c + 8U));
			bool has_done = !!(status & BIT(c));

			if (has_err) {
				atomic_set(&dev->dma_ch[c].state,
					   NPU40_DMA_CH_ERR);
				wake_up_interruptible(&dev->dma_ch[c].wq);
			} else if (has_done) {
				atomic_cmpxchg(&dev->dma_ch[c].state,
					       NPU40_DMA_CH_READY,
					       NPU40_DMA_CH_DONE);
				wake_up_interruptible(&dev->dma_ch[c].wq);
			}
		}

		if (status & NPU40_IRQ_CORE_DONE_BIT)
			npu40_toggle_process_completions(dev);
	}
}

static irqreturn_t npu40_shared_irq_thread(int irq, void *data)
{
	struct npu40_dev *dev = data;
	unsigned long flags;
	bool reenabled = false;

	(void)irq;

	npu40_shared_drain(dev);

	spin_lock_irqsave(&dev->irq_lock, flags);
	if (READ_ONCE(dev->online)) {
		npu40_bar0_write(dev, NPU40_BREG_IMASK_HOST,
				 NPU40_IRQ_ALL_MASK);
		reenabled = true;
	}
	spin_unlock_irqrestore(&dev->irq_lock, flags);

	/* Second drain loop catches edge-triggered events arriving during re-enable. */
	if (reenabled && READ_ONCE(dev->online))
		npu40_shared_drain(dev);

	return IRQ_HANDLED;
}

int npu40_irq_init(struct npu40_dev *dev)
{
	struct pci_dev *pdev = dev->pdev;
	u32 want = npu40_get_msi_vectors_param();
	int nvec;
	int i, ret;

	nvec = pci_alloc_irq_vectors(pdev, 1, want, PCI_IRQ_MSIX | PCI_IRQ_MSI);
	if (nvec < 0) {
		dev_err(&pdev->dev, "failed to allocate MSI/MSI-X vectors: %d\n",
			nvec);
		return nvec;
	}

	if (nvec > 1 && nvec < 32) {
		pci_free_irq_vectors(pdev);
		nvec = pci_alloc_irq_vectors(pdev, 1, 1,
					     PCI_IRQ_MSIX | PCI_IRQ_MSI);
		if (nvec < 0) {
			dev_err(&pdev->dev,
				"failed to re-allocate single MSI vector: %d\n",
				nvec);
			return nvec;
		}
	}

	dev->irq_vectors = (u32)nvec;

	if (dev->irq_vectors >= 32U) {
		for (i = 0; i < 8; i++) {
			struct npu40_irq_ctx *ctx = &dev->irq_ctx[i];
			u32 vec = npu40_dma_irq_vecs[i];

			ctx->dev = dev;
			ctx->vector = vec;
			ctx->ch_idx = vec & 0x3U;
			ctx->is_err = (vec >= 8U);
			snprintf(ctx->name, sizeof(ctx->name),
				 "npu40_%d_dma%u_%s", dev->minor, ctx->ch_idx,
				 ctx->is_err ? "err" : "ok");

			ret = request_irq(pci_irq_vector(pdev, vec),
					  npu40_dma_irq_hard, 0,
					  ctx->name, ctx);
			if (ret)
				goto err_free_dma_irqs;
		}

		snprintf(dev->core_irq_name, sizeof(dev->core_irq_name),
			 "npu40_%d_core", dev->minor);
		ret = request_threaded_irq(
			pci_irq_vector(pdev, NPU40_IRQ_VEC_CORE),
			npu40_core_irq_hard, npu40_core_irq_thread,
			IRQF_ONESHOT, dev->core_irq_name, dev);
		if (ret)
			goto err_free_dma_irqs;
	} else {
		snprintf(dev->shared_irq_name, sizeof(dev->shared_irq_name),
			 "npu40_%d_irq", dev->minor);
		ret = request_threaded_irq(pci_irq_vector(pdev, 0),
					   npu40_shared_irq_hard,
					   npu40_shared_irq_thread,
					   IRQF_ONESHOT,
					   dev->shared_irq_name, dev);
		if (ret)
			goto err_free_vecs;
	}

	dev->irqs_requested = true;

	/* Snapshot DONE_TOGGLE before marking online and enabling host IRQs. */
	npu40_toggle_sync_all_locked(dev);
	WRITE_ONCE(dev->online, true);
	smp_wmb();
	npu40_irq_enable_host(dev);
	return 0;

err_free_dma_irqs:
	while (--i >= 0)
		free_irq(pci_irq_vector(pdev, npu40_dma_irq_vecs[i]),
			 &dev->irq_ctx[i]);
err_free_vecs:
	pci_free_irq_vectors(pdev);
	dev->irq_vectors = 0;
	return ret;
}

void npu40_irq_sync_all(struct npu40_dev *dev)
{
	struct pci_dev *pdev = dev->pdev;
	int i;

	if (!dev->irqs_requested)
		return;

	if (dev->irq_vectors >= 32U) {
		for (i = 0; i < 8; i++)
			synchronize_irq(pci_irq_vector(pdev,
						       npu40_dma_irq_vecs[i]));
		synchronize_irq(pci_irq_vector(pdev, NPU40_IRQ_VEC_CORE));
	} else if (dev->irq_vectors == 1U) {
		synchronize_irq(pci_irq_vector(pdev, 0));
	}
}

void npu40_irq_sync_dma_ch(struct npu40_dev *dev, u32 ch_idx)
{
	struct pci_dev *pdev = dev->pdev;

	if (!dev->irqs_requested || ch_idx >= NPU40_DMA_NUM_CHANNELS)
		return;

	if (dev->irq_vectors >= 32U) {
		synchronize_irq(pci_irq_vector(pdev, ch_idx));
		synchronize_irq(pci_irq_vector(pdev, ch_idx + 8U));
	} else if (dev->irq_vectors == 1U) {
		synchronize_irq(pci_irq_vector(pdev, 0));
	}
}

void npu40_irq_fini(struct npu40_dev *dev)
{
	struct pci_dev *pdev = dev->pdev;
	int i;

	if (dev->irqs_requested) {
		if (dev->irq_vectors >= 32U) {
			free_irq(pci_irq_vector(pdev, NPU40_IRQ_VEC_CORE), dev);
			for (i = 0; i < 8; i++)
				free_irq(pci_irq_vector(pdev,
							npu40_dma_irq_vecs[i]),
					 &dev->irq_ctx[i]);
		} else if (dev->irq_vectors == 1U) {
			free_irq(pci_irq_vector(pdev, 0), dev);
		}
		dev->irqs_requested = false;
	}

	if (dev->irq_vectors > 0U) {
		pci_free_irq_vectors(pdev);
		dev->irq_vectors = 0;
	}
}

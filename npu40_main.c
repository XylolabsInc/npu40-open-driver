// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#include <linux/build_bug.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/idr.h>
#include <linux/kstrtox.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/sysfs.h>

#include "npu40_drv.h"

struct class *npu40_class;
dev_t npu40_dev_base;
static DEFINE_IDA(npu40_minor_ida);

/* Module parameters */
static unsigned long max_dma_bytes = NPU40_DMA_DEFAULT_MAX_BYTES;
static unsigned int poll_dma_threshold = NPU40_DMA_DEFAULT_POLL_THRESH;
static unsigned int msi_vectors = 32;

static int npu40_max_dma_set(const char *val, const struct kernel_param *kp)
{
	unsigned long parsed;
	int ret;

	ret = kstrtoul(val, 0, &parsed);
	if (ret)
		return ret;

	parsed = (unsigned long)npu40_clamp_max_dma_bytes(parsed, PAGE_SIZE);
	WRITE_ONCE(*(unsigned long *)kp->arg, parsed);
	return 0;
}

static int npu40_max_dma_get(char *buf, const struct kernel_param *kp)
{
	unsigned long cur = READ_ONCE(*(unsigned long *)kp->arg);

	return sysfs_emit(buf, "%lu\n", cur);
}

static const struct kernel_param_ops npu40_max_dma_ops = {
	.set = npu40_max_dma_set,
	.get = npu40_max_dma_get,
};

module_param_cb(max_dma_bytes, &npu40_max_dma_ops, &max_dma_bytes, 0644);
MODULE_PARM_DESC(max_dma_bytes,
		 "Maximum DMA buffer or transfer size in bytes (clamped [PAGE_SIZE, 1 GiB])");

module_param(poll_dma_threshold, uint, 0644);
MODULE_PARM_DESC(poll_dma_threshold,
		 "Polled DMA byte threshold (0 disables polled DMA)");

module_param(msi_vectors, uint, 0444);
MODULE_PARM_DESC(msi_vectors,
		 "Requested MSI/MSI-X vector count (1 or 32; 2..31 selects 1)");

u64 npu40_get_max_dma_bytes(void)
{
	return npu40_clamp_max_dma_bytes(READ_ONCE(max_dma_bytes), PAGE_SIZE);
}

u32 npu40_get_poll_dma_threshold(void)
{
	return READ_ONCE(poll_dma_threshold);
}

u32 npu40_get_msi_vectors_param(void)
{
	u32 v = READ_ONCE(msi_vectors);

	if (v < 1U)
		v = 1U;
	else if (v > 32U)
		v = 32U;
	if (v > 1U && v < 32U)
		v = 1U;
	return v;
}

static char *npu40_devnode(NPU40_DEVNODE_CONST struct device *dev,
			   umode_t *mode)
{
	if (mode)
		*mode = 0660;
	return NULL;
}

void npu40_dev_release(struct kref *kref)
{
	struct npu40_dev *dev = container_of(kref, struct npu40_dev, kref);
	struct npu40_mapping_entry *me, *tmp_me;
	struct npu40_proc_entry *pe, *tmp_pe;

	list_for_each_entry_safe(me, tmp_me, &dev->mappings, node) {
		list_del(&me->node);
		kfree(me);
	}

	list_for_each_entry_safe(pe, tmp_pe, &dev->proc_list, node) {
		list_del(&pe->node);
		kfree(pe);
	}

	npu40_ddr_pool_destroy(&dev->ddr_pool);

	if (dev->minor >= 0)
		ida_free(&npu40_minor_ida, dev->minor);

	if (dev->pdev)
		pci_dev_put(dev->pdev);

	kfree(dev);
}

static u32 npu40_compute_parent_hash(struct pci_dev *pdev)
{
	u8 devfns[64];
	size_t count = 0;
	struct pci_dev *bridge;
	struct pci_dev *root = NULL;

	bridge = pci_upstream_bridge(pdev);
	while (bridge && count < ARRAY_SIZE(devfns)) {
		devfns[count++] = (u8)bridge->devfn;
		root = bridge;
		bridge = pci_upstream_bridge(bridge);
	}

	if (count < 3 || !root || !root->bus)
		return 0;

	return npu40_upstream_hash(devfns, count, root->bus->number,
				   (u32)pci_domain_nr(root->bus));
}

int npu40_fw_wait_ready(struct npu40_dev *dev)
{
	u32 fw_ver = 0;
	u32 fw_crc = 0;
	int i;

	for (i = 0; i < 500; i++) {
		if (!pci_device_is_present(dev->pdev))
			return -ENODEV;

		fw_ver = npu40_reg_read(dev, NPU40_REG_FW_VER);
		if (fw_ver != 0U && fw_ver != NPU40_MMIO_DEAD)
			break;

		msleep(20);
	}

	if (!pci_device_is_present(dev->pdev))
		return -ENODEV;

	if (fw_ver == NPU40_MMIO_DEAD) {
		dev_err(&dev->pdev->dev,
			"firmware version read returned 0xFFFFFFFF\n");
		return -EIO;
	}

	if (fw_ver == 0U) {
		dev_warn(&dev->pdev->dev,
			 "firmware version stayed 0 after 10000 ms; using legacy layout\n");
		dev->fw_ver = 0;
		dev->fw_crc = 0;
		dev->fw_patch = 0;
		dev->fw_patch_en = false;
		dev->use_irq_signal = false;
		return 0;
	}

	fw_crc = npu40_reg_read(dev, NPU40_REG_FW_CRC);
	if (fw_ver == NPU40_FW_VER_MODERN_BASE &&
	    (fw_crc >> 16) != NPU40_FW_CRC_PATCH_MAGIC) {
		for (i = 0; i < 25; i++) {
			msleep(20);
			if (!pci_device_is_present(dev->pdev))
				return -ENODEV;
			fw_crc = npu40_reg_read(dev, NPU40_REG_FW_CRC);
			if ((fw_crc >> 16) == NPU40_FW_CRC_PATCH_MAGIC)
				break;
		}
	}

	if (fw_crc == NPU40_MMIO_DEAD)
		return -EIO;

	dev->fw_ver = fw_ver;
	dev->fw_crc = fw_crc;
	if ((fw_crc >> 16) == NPU40_FW_CRC_PATCH_MAGIC) {
		dev->fw_patch = fw_crc & 0xFFFFU;
		dev->fw_patch_en = true;
	} else {
		dev->fw_patch = 0;
		dev->fw_patch_en = false;
	}
	dev->use_irq_signal = npu40_fw_supports_irq(dev->fw_ver);
	return 0;
}

static void npu40_set_zero_fan_locked(struct npu40_dev *dev, bool enable)
{
	u32 val;
	int i;

	if (!pci_device_is_present(dev->pdev))
		return;

	val = npu40_reg_read(dev, NPU40_REG_MON_CTRL);
	if (val == NPU40_MMIO_DEAD)
		return;

	if (!(val & NPU40_MON_ZERO_FAN_SUPPORT))
		return;

	if (!!(val & NPU40_MON_ZERO_FAN_MODE) == enable)
		return;

	val &= ~(NPU40_MON_ZERO_FAN_SUPPORT | NPU40_MON_ZERO_FAN_MODE);
	if (enable)
		val |= NPU40_MON_ZERO_FAN_MODE;

	npu40_reg_write(dev, NPU40_REG_MON_CTRL, val);

	for (i = 0; i < 3000; i++) {
		usleep_range(1000, 1500);
		if (!pci_device_is_present(dev->pdev))
			return;
		val = npu40_reg_read(dev, NPU40_REG_MON_CTRL);
		if (val == NPU40_MMIO_DEAD || (val & NPU40_MON_ZERO_FAN_SUPPORT))
			return;
	}

	dev_warn(&dev->pdev->dev, "zero-fan handshake timed out (enable=%d)\n",
		 enable ? 1 : 0);
}

int npu40_clocks_enable_locked(struct npu40_dev *dev)
{
	int i;

	lockdep_assert_held(&dev->power_mutex);

	if (dev->clocks_on)
		return 0;

	if (!pci_device_is_present(dev->pdev))
		return -ENODEV;

	npu40_reg_write(dev, NPU40_REG_CLK_GATE_SUB, NPU40_CLK_SUB_ACTIVE);
	npu40_reg_write(dev, NPU40_REG_CLK_GATE_TOP, NPU40_CLK_TOP_ACTIVE);
	(void)npu40_reg_read(dev, NPU40_REG_CLK_GATE_TOP);

	for (i = 0; i < 20; i++) {
		u32 clk = npu40_reg_read(dev, NPU40_REG_CLK_NPU);

		if (clk == NPU40_MMIO_DEAD)
			return -ENODEV;
		if ((s32)clk < 0 || clk > NPU40_CLK_NPU_ACTIVE_MIN_HZ)
			break;
		usleep_range(1000, 1500);
	}

	npu40_set_zero_fan_locked(dev, false);
	dev->clocks_on = true;
	return 0;
}

void npu40_clocks_disable_locked(struct npu40_dev *dev)
{
	lockdep_assert_held(&dev->power_mutex);

	if (!dev->clocks_on)
		return;

	if (!pci_device_is_present(dev->pdev)) {
		dev->clocks_on = false;
		return;
	}

	npu40_set_zero_fan_locked(dev, true);
	npu40_reg_write(dev, NPU40_REG_CLK_GATE_TOP, NPU40_CLK_TOP_IDLE);
	npu40_reg_write(dev, NPU40_REG_CLK_GATE_SUB, NPU40_CLK_SUB_IDLE);
	(void)npu40_reg_read(dev, NPU40_REG_CLK_GATE_SUB);
	dev->clocks_on = false;
}

int npu40_power_get_fd(struct npu40_dev *dev, bool is_monitor)
{
	int ret = 0;

	mutex_lock(&dev->power_mutex);
	if (is_monitor) {
		dev->monitor_fds++;
	} else {
		if (dev->active_fds == 0 && dev->active_mmaps == 0) {
			ret = npu40_clocks_enable_locked(dev);
			if (ret) {
				mutex_unlock(&dev->power_mutex);
				return ret;
			}
		}
		dev->active_fds++;
	}
	mutex_unlock(&dev->power_mutex);
	return 0;
}

void npu40_power_put_fd(struct npu40_dev *dev, bool is_monitor)
{
	mutex_lock(&dev->power_mutex);
	if (is_monitor) {
		if (dev->monitor_fds > 0)
			dev->monitor_fds--;
	} else {
		if (dev->active_fds > 0)
			dev->active_fds--;
		if (dev->active_fds == 0 && dev->active_mmaps == 0 &&
		    READ_ONCE(dev->online))
			npu40_clocks_disable_locked(dev);
	}
	mutex_unlock(&dev->power_mutex);
}

int npu40_power_get_mmap(struct npu40_dev *dev)
{
	int ret = 0;

	mutex_lock(&dev->power_mutex);
	if (dev->active_fds == 0 && dev->active_mmaps == 0) {
		ret = npu40_clocks_enable_locked(dev);
		if (ret) {
			mutex_unlock(&dev->power_mutex);
			return ret;
		}
	}
	dev->active_mmaps++;
	mutex_unlock(&dev->power_mutex);
	return 0;
}

void npu40_power_put_mmap(struct npu40_dev *dev)
{
	mutex_lock(&dev->power_mutex);
	if (dev->active_mmaps > 0)
		dev->active_mmaps--;
	if (dev->active_fds == 0 && dev->active_mmaps == 0 &&
	    READ_ONCE(dev->online))
		npu40_clocks_disable_locked(dev);
	mutex_unlock(&dev->power_mutex);
}

static void npu40_revoke_all_mmaps(struct npu40_dev *dev)
{
	struct npu40_mapping_entry *me;

	down_write(&dev->mmap_rwsem);
	dev->mmap_revoked = true;
	list_for_each_entry(me, &dev->mappings, node)
		unmap_mapping_range(me->mapping, 0, 0, 1);
	up_write(&dev->mmap_rwsem);
}

void npu40_go_offline(struct npu40_dev *dev, bool clear_master)
{
	if (clear_master)
		pci_clear_master(dev->pdev);

	if (dev->bar0 && pci_device_is_present(dev->pdev))
		npu40_irq_disable_host(dev);

	/* Mark offline before incrementing epoch so concurrent opens cannot see
	 * the new epoch while observing online == true.
	 */
	WRITE_ONCE(dev->online, false);
	smp_wmb();
	atomic64_inc(&dev->epoch);
	smp_mb();

	/* Re-mask under irq_lock after online=false so shared IRQ thread cannot re-enable. */
	if (dev->bar0 && pci_device_is_present(dev->pdev))
		npu40_irq_disable_host(dev);

	/* Wake any sleepers so in-flight syscalls exit promptly. */
	npu40_dma_wake_all(dev);
	npu40_core_wake_all_offline(dev);

	/* Revoke BAR mappings before draining io_rwsem. */
	npu40_revoke_all_mmaps(dev);

	/* Drain all in-flight syscalls and sysfs/hwmon reads. */
	down_write(&dev->io_rwsem);
	/* Re-revoke in case an mmap raced before io_rwsem drained. */
	npu40_revoke_all_mmaps(dev);
	up_write(&dev->io_rwsem);

	/* Drain in-flight IRQ handlers. */
	npu40_irq_sync_all(dev);
}

int npu40_bring_online(struct npu40_dev *dev)
{
	int ret;

	down_write(&dev->io_rwsem);

	ret = npu40_fw_wait_ready(dev);
	if (ret) {
		up_write(&dev->io_rwsem);
		return ret;
	}

	npu40_irq_disable_host(dev);

	ret = npu40_dma_stop_all_channels(dev);
	if (ret) {
		dev_err(&dev->pdev->dev,
			"failed to quiesce DMA channels on resume\n");
		up_write(&dev->io_rwsem);
		return ret;
	}

	mutex_lock(&dev->power_mutex);
	dev->clocks_on = false;
	ret = npu40_clocks_enable_locked(dev);
	mutex_unlock(&dev->power_mutex);
	if (ret) {
		up_write(&dev->io_rwsem);
		return ret;
	}

	npu40_core_reset_all_on_resume(dev);
	npu40_toggle_sync_all_locked(dev);
	npu40_bar0_write(dev, NPU40_BREG_ISTATUS_HOST, NPU40_IRQ_ALL_MASK);

	mutex_lock(&dev->power_mutex);
	if (dev->active_fds == 0 && dev->active_mmaps == 0)
		npu40_clocks_disable_locked(dev);
	mutex_unlock(&dev->power_mutex);

	down_write(&dev->mmap_rwsem);
	dev->mmap_revoked = false;
	up_write(&dev->mmap_rwsem);

	WRITE_ONCE(dev->online, true);
	smp_wmb();

	npu40_irq_enable_host(dev);

	up_write(&dev->io_rwsem);
	return 0;
}

static int npu40_validate_bar(struct pci_dev *pdev, int bar, u64 min_len)
{
	unsigned long flags = pci_resource_flags(pdev, bar);
	resource_size_t start = pci_resource_start(pdev, bar);
	resource_size_t len = pci_resource_len(pdev, bar);

	if (!(flags & IORESOURCE_MEM) || (flags & IORESOURCE_UNSET) ||
	    start == 0 || (u64)len < min_len) {
		dev_err(&pdev->dev,
			"BAR%d invalid (flags=0x%lx start=%pa len=%pa min=0x%llx)\n",
			bar, flags, &start, &len, (unsigned long long)min_len);
		return -ENODEV;
	}
	return 0;
}

static int npu40_read_pci_identity(struct npu40_dev *dev)
{
	struct pci_dev *pdev = dev->pdev;
	u16 lnksta = 0;

	pci_read_config_word(pdev, PCI_VENDOR_ID, &dev->vendor_id);
	pci_read_config_word(pdev, PCI_DEVICE_ID, &dev->device_id);
	pci_read_config_byte(pdev, PCI_REVISION_ID, &dev->rev_id);
	pci_read_config_dword(pdev, PCI_CLASS_REVISION, &dev->class_rev);
	pci_read_config_word(pdev, PCI_SUBSYSTEM_VENDOR_ID, &dev->sub_vid);
	pci_read_config_word(pdev, PCI_SUBSYSTEM_ID, &dev->sub_did);

	if (pci_is_pcie(pdev) &&
	    pcie_capability_read_word(pdev, PCI_EXP_LNKSTA, &lnksta) == 0) {
		dev->pcie_gen = (u8)(lnksta & PCI_EXP_LNKSTA_CLS);
		dev->pcie_lanes = (u8)((lnksta & PCI_EXP_LNKSTA_NLW) >>
				       PCI_EXP_LNKSTA_NLW_SHIFT);
		dev->pcie_cap_ok = true;
	}

	npu40_decode_subsys(dev->sub_vid, dev->sub_did, &dev->subsys);
	dev->parent_hash = npu40_compute_parent_hash(pdev);
	return 0;
}

static int npu40_configure_dma(struct npu40_dev *dev)
{
	struct pci_dev *pdev = dev->pdev;
	size_t max_map;
	size_t seg_limit;
	int ret;

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret) {
		ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
		if (ret) {
			dev_err(&pdev->dev, "failed to set DMA mask: %d\n", ret);
			return ret;
		}
	}

	seg_limit = (size_t)NPU40_DMA_MAX_CHUNK - PAGE_SIZE;
	max_map = dma_max_mapping_size(&pdev->dev);
	if (max_map < seg_limit)
		seg_limit = max_map;

	if (pdev->untrusted && max_map == SIZE_MAX) {
		size_t swiotlb_seg = npu40_swiotlb_seg_limit();

		if (swiotlb_seg > 0 && swiotlb_seg < seg_limit)
			seg_limit = swiotlb_seg;
	}

	if (seg_limit < PAGE_SIZE)
		seg_limit = PAGE_SIZE;

	dma_set_max_seg_size(&pdev->dev, (unsigned int)seg_limit);
	dev->max_dma_seg_size = (u32)seg_limit;
	dev->dev_pin_quota = npu40_dev_pin_quota_bytes(
		(u64)totalram_pages() << PAGE_SHIFT);
	return 0;
}

static int npu40_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct npu40_dev *dev;
	int bar_mask = (1 << 0) | (1 << 2) | (1 << 4);
	int ret;

	(void)id;

	ret = npu40_validate_bar(pdev, 0, NPU40_BAR0_MIN_LEN);
	if (ret)
		return ret;
	ret = npu40_validate_bar(pdev, 2, NPU40_BAR2_MIN_LEN);
	if (ret)
		return ret;
	ret = npu40_validate_bar(pdev, 4, NPU40_BAR4_MIN_LEN);
	if (ret)
		return ret;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	kref_init(&dev->kref);
	dev->pdev = pci_dev_get(pdev);
	dev->minor = -1;
	init_rwsem(&dev->io_rwsem);
	init_rwsem(&dev->mmap_rwsem);
	mutex_init(&dev->power_mutex);
	mutex_init(&dev->open_fds_mutex);
	mutex_init(&dev->quarantine_mutex);
	mutex_init(&dev->core_mutex);
	mutex_init(&dev->ddr_mutex);
	mutex_init(&dev->proc_mutex);
	spin_lock_init(&dev->irq_lock);
	spin_lock_init(&dev->toggle_lock);
	INIT_LIST_HEAD(&dev->mappings);
	INIT_LIST_HEAD(&dev->open_fds);
	INIT_LIST_HEAD(&dev->quarantine_dma_list);
	INIT_LIST_HEAD(&dev->quarantine_ddr_list);
	INIT_LIST_HEAD(&dev->lock_waiters);
	INIT_LIST_HEAD(&dev->proc_list);
	init_waitqueue_head(&dev->core_wq);
	atomic64_set(&dev->epoch, 1);

	npu40_dma_init_channels(dev);
	npu40_core_init(dev);

	dev->minor = ida_alloc_max(&npu40_minor_ida, NPU40_MAX_DEVICES - 1,
				   GFP_KERNEL);
	if (dev->minor < 0) {
		ret = dev->minor;
		goto err_put_dev;
	}

	ret = pci_enable_device(pdev);
	if (ret)
		goto err_put_dev;

	ret = pci_request_selected_regions(pdev, bar_mask, NPU40_DRIVER_NAME);
	if (ret)
		goto err_disable_pci;

	dev->bar0 = pci_iomap(pdev, 0, 0);
	dev->bar2 = pci_iomap(pdev, 2, 0);
	dev->bar4 = pci_iomap_wc(pdev, 4, 0);
	if (!dev->bar0 || !dev->bar2 || !dev->bar4) {
		ret = -ENOMEM;
		goto err_unmap_bars;
	}
	dev->bar2_phys = pci_resource_start(pdev, 2);
	dev->bar4_phys = pci_resource_start(pdev, 4);

	npu40_read_pci_identity(dev);

	ret = npu40_fw_wait_ready(dev);
	if (ret)
		goto err_unmap_bars;

	npu40_irq_disable_host(dev);

	ret = npu40_dma_stop_all_channels(dev);
	if (ret && pci_device_is_present(pdev)) {
		dev_warn(&pdev->dev,
			 "DMA channel active on probe; performing function reset\n");
		ret = pci_reset_function_locked(pdev);
		if (ret) {
			ret = -EIO;
			goto err_unmap_bars;
		}
		ret = npu40_fw_wait_ready(dev);
		if (ret)
			goto err_unmap_bars;
		npu40_irq_disable_host(dev);
		ret = npu40_dma_stop_all_channels(dev);
		if (ret) {
			ret = -EIO;
			goto err_unmap_bars;
		}
	} else if (ret) {
		ret = -ENODEV;
		goto err_unmap_bars;
	}

	npu40_bar0_write(dev, NPU40_BREG_ISTATUS_HOST, NPU40_IRQ_ALL_MASK);
	pci_set_master(pdev);
	pci_save_state(pdev);

	ret = npu40_configure_dma(dev);
	if (ret)
		goto err_clear_master;

	ret = npu40_ddr_pool_init(&dev->ddr_pool, dev->subsys.dram_banks);
	if (ret)
		goto err_clear_master;

	ret = npu40_irq_init(dev);
	if (ret)
		goto err_clear_master;

	/* Clocks start active at boot; gate off since active count is 0. */
	mutex_lock(&dev->power_mutex);
	dev->clocks_on = true;
	npu40_clocks_disable_locked(dev);
	mutex_unlock(&dev->power_mutex);

	pci_set_drvdata(pdev, dev);

	if (npu40_hwmon_init(dev))
		dev_warn(&pdev->dev, "hwmon registration failed; continuing\n");

	dev->devt = MKDEV(MAJOR(npu40_dev_base), dev->minor);
	cdev_init(&dev->cdev, &npu40_fops);
	dev->cdev.owner = THIS_MODULE;
	ret = cdev_add(&dev->cdev, dev->devt, 1);
	if (ret)
		goto err_offline;

	dev->cdev_dev = device_create_with_groups(npu40_class, &pdev->dev,
						  dev->devt, dev,
						  npu40_dev_groups,
						  "npu40_%d", dev->minor);
	if (IS_ERR(dev->cdev_dev)) {
		ret = PTR_ERR(dev->cdev_dev);
		dev->cdev_dev = NULL;
		goto err_del_cdev;
	}

	ret = npu40_sysfs_init(dev);
	if (ret)
		goto err_destroy_device;

	return 0;

err_destroy_device:
	device_destroy(npu40_class, dev->devt);
	dev->cdev_dev = NULL;
err_del_cdev:
	cdev_del(&dev->cdev);
err_offline:
	npu40_hwmon_fini(dev);
	npu40_go_offline(dev, false);
	if (!READ_ONCE(dev->dma_quarantined)) {
		struct npu40_fd *fd;

		down_write(&dev->io_rwsem);
		mutex_lock(&dev->open_fds_mutex);
		list_for_each_entry(fd, &dev->open_fds, dev_node)
			npu40_dma_release_fd(fd);
		mutex_unlock(&dev->open_fds_mutex);
		up_write(&dev->io_rwsem);
	}
	pci_set_drvdata(pdev, NULL);
	npu40_irq_fini(dev);
err_clear_master:
	pci_clear_master(pdev);
err_unmap_bars:
	if (dev->bar4)
		pci_iounmap(pdev, dev->bar4);
	if (dev->bar2)
		pci_iounmap(pdev, dev->bar2);
	if (dev->bar0)
		pci_iounmap(pdev, dev->bar0);
	pci_release_selected_regions(pdev, bar_mask);
err_disable_pci:
	pci_disable_device(pdev);
err_put_dev:
	kref_put(&dev->kref, npu40_dev_release);
	return ret;
}

static bool npu40_pci_physically_absent(struct pci_dev *pdev)
{
	u16 vid = 0;

	if (!pci_device_is_present(pdev))
		return true;
	if (pci_read_config_word(pdev, PCI_VENDOR_ID, &vid) != 0)
		return true;
	return vid == 0xFFFFU;
}

static void npu40_remove(struct pci_dev *pdev)
{
	struct npu40_dev *dev = pci_get_drvdata(pdev);
	int bar_mask = (1 << 0) | (1 << 2) | (1 << 4);
	bool was_online;

	if (!dev)
		return;

	was_online = READ_ONCE(dev->online);

	npu40_hwmon_fini(dev);
	npu40_sysfs_fini(dev);

	if (dev->cdev_dev) {
		device_destroy(npu40_class, dev->devt);
		dev->cdev_dev = NULL;
	}
	cdev_del(&dev->cdev);

	npu40_go_offline(dev, false);

	/* Leave clocks ON and fan active after going offline so no closing FD
	 * or VMA can gate clocks back off before PCI teardown.
	 */
	mutex_lock(&dev->power_mutex);
	if (was_online && dev->bar2 && pci_device_is_present(pdev))
		npu40_clocks_enable_locked(dev);
	mutex_unlock(&dev->power_mutex);

	if (pci_device_is_present(pdev)) {
		if (npu40_dma_stop_all_channels(dev) != 0 &&
		    pci_device_is_present(pdev)) {
			pci_clear_master(pdev);
			WRITE_ONCE(dev->dma_quarantined, true);
		}
	}

	npu40_irq_fini(dev);

	if (READ_ONCE(dev->dma_quarantined)) {
		if (npu40_pci_physically_absent(pdev)) {
			npu40_quarantine_drain(dev);
		} else if (pci_reset_function_locked(pdev) == 0) {
			npu40_quarantine_drain(dev);
		} else {
			dev_err(&pdev->dev,
				"reset failed under DMA quarantine; retaining pinned host mappings\n");
		}
	}

	/* Unmap any remaining FD DMA buffers before tearing down PCI/IOMMU state. */
	if (!READ_ONCE(dev->dma_quarantined)) {
		struct npu40_fd *fd;

		down_write(&dev->io_rwsem);
		mutex_lock(&dev->open_fds_mutex);
		list_for_each_entry(fd, &dev->open_fds, dev_node)
			npu40_dma_release_fd(fd);
		mutex_unlock(&dev->open_fds_mutex);
		up_write(&dev->io_rwsem);
	}

	pci_clear_master(pdev);

	if (dev->bar4) {
		pci_iounmap(pdev, dev->bar4);
		dev->bar4 = NULL;
	}
	if (dev->bar2) {
		pci_iounmap(pdev, dev->bar2);
		dev->bar2 = NULL;
	}
	if (dev->bar0) {
		pci_iounmap(pdev, dev->bar0);
		dev->bar0 = NULL;
	}

	pci_release_selected_regions(pdev, bar_mask);
	if (pci_is_enabled(pdev))
		pci_disable_device(pdev);
	pci_set_drvdata(pdev, NULL);

	kref_put(&dev->kref, npu40_dev_release);
}

static void npu40_shutdown(struct pci_dev *pdev)
{
	struct npu40_dev *dev = pci_get_drvdata(pdev);

	if (!dev)
		return;

	npu40_go_offline(dev, true);
}

static pci_ers_result_t npu40_aer_error_detected(struct pci_dev *pdev,
						 pci_channel_state_t state)
{
	struct npu40_dev *dev = pci_get_drvdata(pdev);

	if (!dev)
		return PCI_ERS_RESULT_DISCONNECT;

	dev->aer_frozen = (state == pci_channel_io_frozen);
	npu40_go_offline(dev, true);

	if (state == pci_channel_io_perm_failure)
		return PCI_ERS_RESULT_DISCONNECT;

	if (pci_is_enabled(pdev))
		pci_disable_device(pdev);
	return PCI_ERS_RESULT_NEED_RESET;
}

static pci_ers_result_t npu40_aer_slot_reset(struct pci_dev *pdev)
{
	struct npu40_dev *dev = pci_get_drvdata(pdev);
	u16 vid = 0;

	if (!dev)
		return PCI_ERS_RESULT_DISCONNECT;

	if (dev->dma_quarantined) {
		if (!dev->aer_frozen || !pci_device_is_present(pdev))
			return PCI_ERS_RESULT_DISCONNECT;
		npu40_quarantine_drain(dev);
	}
	dev->aer_frozen = false;

	if (pci_enable_device(pdev))
		return PCI_ERS_RESULT_DISCONNECT;

	pci_restore_state(pdev);
	pci_save_state(pdev);

	if (!pci_device_is_present(pdev) ||
	    pci_read_config_word(pdev, PCI_VENDOR_ID, &vid) != 0 ||
	    vid == 0xFFFFU)
		return PCI_ERS_RESULT_DISCONNECT;

	pci_set_master(pdev);
	return PCI_ERS_RESULT_RECOVERED;
}

static void npu40_aer_resume(struct pci_dev *pdev)
{
	struct npu40_dev *dev = pci_get_drvdata(pdev);

	if (!dev)
		return;

	if (npu40_bring_online(dev))
		dev_err(&pdev->dev, "failed to bring device online after AER\n");
}

static void npu40_reset_prepare(struct pci_dev *pdev)
{
	struct npu40_dev *dev = pci_get_drvdata(pdev);

	if (!dev)
		return;

	npu40_go_offline(dev, false);
	if (dev->bar0 && pci_device_is_present(pdev)) {
		npu40_irq_disable_host(dev);
		npu40_dma_stop_all_channels(dev);
	}
}

static void npu40_reset_done(struct pci_dev *pdev)
{
	struct npu40_dev *dev = pci_get_drvdata(pdev);

	if (!dev)
		return;

	pci_save_state(pdev);
	if (npu40_bring_online(dev))
		dev_err(&pdev->dev, "failed to bring device online after reset\n");
}

static const struct pci_error_handlers npu40_err_handlers = {
	.error_detected = npu40_aer_error_detected,
	.slot_reset = npu40_aer_slot_reset,
	.resume = npu40_aer_resume,
	.reset_prepare = npu40_reset_prepare,
	.reset_done = npu40_reset_done,
};

#ifdef CONFIG_PM_SLEEP
static int npu40_pm_prepare(struct device *kdev)
{
	struct pci_dev *pdev = to_pci_dev(kdev);
	struct npu40_dev *dev = pci_get_drvdata(pdev);
	int ret = 0;

	if (!dev)
		return 0;

	mutex_lock(&dev->power_mutex);
	if (dev->active_fds != 0 || dev->active_mmaps != 0)
		ret = -EBUSY;
	mutex_unlock(&dev->power_mutex);
	return ret;
}

static int npu40_pm_suspend(struct device *kdev)
{
	struct pci_dev *pdev = to_pci_dev(kdev);
	struct npu40_dev *dev = pci_get_drvdata(pdev);

	if (!dev)
		return 0;

	mutex_lock(&dev->power_mutex);
	if (pci_device_is_present(pdev))
		npu40_clocks_enable_locked(dev);
	mutex_unlock(&dev->power_mutex);

	if (dev->bar0 && pci_device_is_present(pdev)) {
		npu40_irq_disable_host(dev);
		npu40_bar0_write(dev, NPU40_BREG_ISTATUS_HOST,
				 NPU40_IRQ_ALL_MASK);
	}

	npu40_go_offline(dev, false);
	pci_save_state(pdev);
	return 0;
}

static int npu40_pm_resume(struct device *kdev)
{
	struct pci_dev *pdev = to_pci_dev(kdev);
	struct npu40_dev *dev = pci_get_drvdata(pdev);

	if (!dev)
		return 0;

	pci_save_state(pdev);
	return npu40_bring_online(dev);
}

static const struct dev_pm_ops npu40_pm_ops = {
	.prepare = npu40_pm_prepare,
	.suspend = npu40_pm_suspend,
	.resume = npu40_pm_resume,
	.freeze = npu40_pm_suspend,
	.thaw = npu40_pm_resume,
	.poweroff = npu40_pm_suspend,
	.restore = npu40_pm_resume,
};
#endif

static const struct pci_device_id npu40_pci_ids[] = {
	{ PCI_DEVICE(NPU40_PCI_VENDOR_ID, NPU40_PCI_DEVICE_ID) },
	{ 0, }
};
MODULE_DEVICE_TABLE(pci, npu40_pci_ids);

static struct pci_driver npu40_pci_driver = {
	.name = NPU40_DRIVER_NAME,
	.id_table = npu40_pci_ids,
	.probe = npu40_probe,
	.remove = npu40_remove,
	.shutdown = npu40_shutdown,
	.err_handler = &npu40_err_handlers,
#ifdef CONFIG_PM_SLEEP
	.driver = {
		.pm = &npu40_pm_ops,
	},
#endif
};

static int __init npu40_module_init(void)
{
	int ret;

	BUILD_BUG_ON(sizeof(struct npu40_driver_info) != 128);
	BUILD_BUG_ON(sizeof(struct npu40_core_sel) != 10);
	BUILD_BUG_ON(sizeof(struct npu40_core_lock) != 32);
	BUILD_BUG_ON(sizeof(struct npu40_core_wait) != 24);
	BUILD_BUG_ON(sizeof(struct npu40_core_cq) != 16);
	BUILD_BUG_ON(sizeof(struct npu40_snap_res) != 24);
	BUILD_BUG_ON(sizeof(struct npu40_ddr_req) != 32);
	BUILD_BUG_ON(sizeof(struct npu40_dma_mem) != 32);
	BUILD_BUG_ON(sizeof(struct npu40_dma_job) != 40);
	BUILD_BUG_ON(sizeof(struct npu40_fast_info) != 72);
	BUILD_BUG_ON(offsetof(struct npu40_fast_info, max_dma_bytes) != 52);
	BUILD_BUG_ON(sizeof(struct npu40_dma_poll) != 40);
	BUILD_BUG_ON(sizeof(struct npu40_cq_op) != 16);
	BUILD_BUG_ON(sizeof(struct npu40_cq_batch) != 528);
	BUILD_BUG_ON(sizeof(struct npu40_sg_desc) != 32);
	BUILD_BUG_ON(offsetof(struct npu40_sg_desc, src_l) != 0);
	BUILD_BUG_ON(offsetof(struct npu40_sg_desc, dst_l) != 8);
	BUILD_BUG_ON(offsetof(struct npu40_sg_desc, next_l) != 16);
	BUILD_BUG_ON(offsetof(struct npu40_sg_desc, control) != 24);
	BUILD_BUG_ON(offsetof(struct npu40_sg_desc, status) != 28);

	ret = alloc_chrdev_region(&npu40_dev_base, 0, NPU40_MAX_DEVICES,
				  NPU40_DRIVER_NAME);
	if (ret)
		return ret;

	npu40_class = npu40_class_create(NPU40_CLASS_NAME);
	if (IS_ERR(npu40_class)) {
		ret = PTR_ERR(npu40_class);
		unregister_chrdev_region(npu40_dev_base, NPU40_MAX_DEVICES);
		return ret;
	}
	npu40_class->devnode = npu40_devnode;

	ret = pci_register_driver(&npu40_pci_driver);
	if (ret) {
		class_destroy(npu40_class);
		unregister_chrdev_region(npu40_dev_base, NPU40_MAX_DEVICES);
		return ret;
	}

	return 0;
}

static void __exit npu40_module_exit(void)
{
	pci_unregister_driver(&npu40_pci_driver);
	class_destroy(npu40_class);
	unregister_chrdev_region(npu40_dev_base, NPU40_MAX_DEVICES);
	ida_destroy(&npu40_minor_ida);
}

module_init(npu40_module_init);
module_exit(npu40_module_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Jiyong Youn <01@0101010101.com>");
MODULE_DESCRIPTION("Open-source PCIe NPU accelerator driver");
MODULE_VERSION("2.0.0");

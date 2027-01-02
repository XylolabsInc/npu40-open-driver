// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/pgtable.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include "npu40_drv.h"

/* Refcounted VMA private data; may outlive close(fd) */
struct npu40_vma_priv {
	struct kref ref;
	struct npu40_dev *dev;
	u64 epoch;
};

static void npu40_vma_priv_release(struct kref *ref)
{
	struct npu40_vma_priv *priv =
		container_of(ref, struct npu40_vma_priv, ref);
	struct npu40_dev *dev = priv->dev;

	kfree(priv);
	kref_put(&dev->kref, npu40_dev_release);
}

static struct npu40_proc_entry *
npu40_proc_find_locked(struct npu40_dev *dev, pid_t tgid)
{
	struct npu40_proc_entry *pe;

	list_for_each_entry(pe, &dev->proc_list, node) {
		if (pe->tgid == tgid)
			return pe;
	}
	return NULL;
}

static int npu40_proc_get(struct npu40_dev *dev, pid_t tgid)
{
	struct npu40_proc_entry *pe;

	mutex_lock(&dev->proc_mutex);
	pe = npu40_proc_find_locked(dev, tgid);
	if (pe) {
		pe->refcnt++;
		mutex_unlock(&dev->proc_mutex);
		return 0;
	}

	pe = kzalloc(sizeof(*pe), GFP_KERNEL);
	if (!pe) {
		mutex_unlock(&dev->proc_mutex);
		return -ENOMEM;
	}
	pe->tgid = tgid;
	pe->refcnt = 1;
	list_add_tail(&pe->node, &dev->proc_list);
	mutex_unlock(&dev->proc_mutex);
	return 0;
}

static void npu40_proc_put(struct npu40_dev *dev, pid_t tgid)
{
	struct npu40_proc_entry *pe;

	mutex_lock(&dev->proc_mutex);
	pe = npu40_proc_find_locked(dev, tgid);
	if (pe && --pe->refcnt == 0) {
		list_del(&pe->node);
		kfree(pe);
	}
	mutex_unlock(&dev->proc_mutex);
}

void npu40_proc_add_infer(struct npu40_dev *dev, pid_t tgid)
{
	struct npu40_proc_entry *pe;

	mutex_lock(&dev->proc_mutex);
	pe = npu40_proc_find_locked(dev, tgid);
	if (pe && pe->infer_count < INT_MAX)
		pe->infer_count++;
	mutex_unlock(&dev->proc_mutex);
}

void npu40_proc_add_ddr(struct npu40_dev *dev, pid_t tgid, s64 delta)
{
	struct npu40_proc_entry *pe;

	mutex_lock(&dev->proc_mutex);
	pe = npu40_proc_find_locked(dev, tgid);
	if (pe) {
		if (delta >= 0) {
			pe->ddr_bytes += (u64)delta;
		} else {
			u64 sub = (u64)(-delta);

			if (sub >= pe->ddr_bytes)
				pe->ddr_bytes = 0;
			else
				pe->ddr_bytes -= sub;
		}
	}
	mutex_unlock(&dev->proc_mutex);
}

static int npu40_mapping_register(struct npu40_dev *dev,
				  struct address_space *mapping)
{
	struct npu40_mapping_entry *me;

	if (!mapping)
		return 0;

	down_write(&dev->mmap_rwsem);
	list_for_each_entry(me, &dev->mappings, node) {
		if (me->mapping == mapping) {
			me->refcnt++;
			up_write(&dev->mmap_rwsem);
			return 0;
		}
	}

	me = kzalloc(sizeof(*me), GFP_KERNEL);
	if (!me) {
		up_write(&dev->mmap_rwsem);
		return -ENOMEM;
	}
	me->mapping = mapping;
	me->refcnt = 1;
	list_add_tail(&me->node, &dev->mappings);
	up_write(&dev->mmap_rwsem);
	return 0;
}

static void npu40_mapping_unregister(struct npu40_dev *dev,
				     struct address_space *mapping)
{
	struct npu40_mapping_entry *me;

	if (!mapping)
		return;

	down_write(&dev->mmap_rwsem);
	list_for_each_entry(me, &dev->mappings, node) {
		if (me->mapping == mapping) {
			if (--me->refcnt == 0) {
				list_del(&me->node);
				kfree(me);
			}
			break;
		}
	}
	up_write(&dev->mmap_rwsem);
}

static bool npu40_fd_is_live(struct npu40_fd *fd)
{
	struct npu40_dev *dev = fd->dev;

	return READ_ONCE(dev->online) &&
	       fd->epoch == (u64)atomic64_read(&dev->epoch);
}

static int npu40_open(struct inode *inode, struct file *filp)
{
	struct npu40_dev *dev = container_of(inode->i_cdev, struct npu40_dev, cdev);
	struct npu40_fd *fd;
	bool is_monitor;
	int ret;

	is_monitor = ((filp->f_flags & O_ACCMODE) == O_RDONLY);

	fd = kzalloc(sizeof(*fd), GFP_KERNEL);
	if (!fd)
		return -ENOMEM;

	INIT_LIST_HEAD(&fd->dev_node);
	mutex_init(&fd->dma_mutex);
	INIT_LIST_HEAD(&fd->dma_bufs);
	INIT_LIST_HEAD(&fd->ddr_allocs);
	mutex_init(&fd->snap_mutex);

	down_read(&dev->io_rwsem);
	fd->epoch = (u64)atomic64_read(&dev->epoch);
	smp_rmb();
	if (!READ_ONCE(dev->online)) {
		up_read(&dev->io_rwsem);
		kfree(fd);
		return -ENODEV;
	}

	fd->dev = dev;
	fd->filp = filp;
	fd->is_monitor = is_monitor;
	fd->tgid = task_tgid_nr(current);
	kref_get(&dev->kref);

	ret = npu40_power_get_fd(dev, is_monitor);
	if (ret)
		goto err_put_dev;

	if (!is_monitor) {
		ret = npu40_mapping_register(dev, filp->f_mapping);
		if (ret)
			goto err_put_power;

		ret = npu40_proc_get(dev, fd->tgid);
		if (ret)
			goto err_unreg_map;

		mutex_lock(&dev->open_fds_mutex);
		list_add_tail(&fd->dev_node, &dev->open_fds);
		mutex_unlock(&dev->open_fds_mutex);
	}

	filp->private_data = fd;
	up_read(&dev->io_rwsem);
	return 0;

err_unreg_map:
	npu40_mapping_unregister(dev, filp->f_mapping);
err_put_power:
	npu40_power_put_fd(dev, is_monitor);
err_put_dev:
	up_read(&dev->io_rwsem);
	kref_put(&dev->kref, npu40_dev_release);
	kfree(fd);
	return ret;
}

static void npu40_ddr_release_fd(struct npu40_fd *fd)
{
	struct npu40_dev *dev = fd->dev;
	struct npu40_ddr_alloc *a, *tmp;
	bool quarantined = READ_ONCE(dev->dma_quarantined);

	mutex_lock(&dev->ddr_mutex);
	list_for_each_entry_safe(a, tmp, &fd->ddr_allocs, node) {
		list_del_init(&a->node);
		npu40_proc_add_ddr(dev, a->tgid, -(s64)a->byte_size);
		if (quarantined) {
			npu40_quarantine_ddr_add(dev, a);
		} else {
			(void)npu40_ddr_pool_free(&dev->ddr_pool,
						  a->phy_addr, a->byte_size);
			kfree(a);
		}
	}
	mutex_unlock(&dev->ddr_mutex);
}

static int npu40_release(struct inode *inode, struct file *filp)
{
	struct npu40_fd *fd = filp->private_data;
	struct npu40_dev *dev;

	(void)inode;

	if (!fd)
		return 0;

	dev = fd->dev;

	mutex_lock(&fd->snap_mutex);
	kvfree(fd->snap_items);
	fd->snap_items = NULL;
	fd->snap_count = 0;
	fd->snap_idx = 0;
	fd->snap_valid = false;
	mutex_unlock(&fd->snap_mutex);

	down_read(&dev->io_rwsem);
	if (!fd->is_monitor) {
		npu40_mapping_unregister(dev, filp->f_mapping);
		npu40_core_release_fd(fd);
		npu40_ddr_release_fd(fd);
		npu40_dma_release_fd(fd);

		mutex_lock(&dev->open_fds_mutex);
		list_del_init(&fd->dev_node);
		mutex_unlock(&dev->open_fds_mutex);

		npu40_proc_put(dev, fd->tgid);
	}
	npu40_power_put_fd(dev, fd->is_monitor);
	up_read(&dev->io_rwsem);

	kref_put(&dev->kref, npu40_dev_release);
	kfree(fd);
	return 0;
}

static void npu40_vma_open(struct vm_area_struct *vma)
{
	struct npu40_vma_priv *priv = vma->vm_private_data;
	struct npu40_dev *dev;

	if (!priv)
		return;

	dev = priv->dev;
	kref_get(&priv->ref);

	down_read(&dev->mmap_rwsem);
	mutex_lock(&dev->power_mutex);
	if (READ_ONCE(dev->online) && dev->active_fds == 0 &&
	    dev->active_mmaps == 0)
		(void)npu40_clocks_enable_locked(dev);
	dev->active_mmaps++;
	mutex_unlock(&dev->power_mutex);
	up_read(&dev->mmap_rwsem);
}

static void npu40_vma_close(struct vm_area_struct *vma)
{
	struct npu40_vma_priv *priv = vma->vm_private_data;
	struct npu40_dev *dev;

	if (!priv)
		return;

	dev = priv->dev;
	vma->vm_private_data = NULL;

	down_read(&dev->mmap_rwsem);
	npu40_power_put_mmap(dev);
	up_read(&dev->mmap_rwsem);

	kref_put(&priv->ref, npu40_vma_priv_release);
}

static vm_fault_t npu40_vma_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct npu40_vma_priv *priv = vma->vm_private_data;
	struct npu40_dev *dev;
	struct npu40_mmap_spec spec;
	u64 page_phys;
	resource_size_t bar_phys;
	vm_fault_t ret;

	if (!priv)
		return VM_FAULT_SIGBUS;

	dev = priv->dev;

	down_read(&dev->mmap_rwsem);
	if (!READ_ONCE(dev->online) || dev->mmap_revoked ||
	    priv->epoch != (u64)atomic64_read(&dev->epoch)) {
		up_read(&dev->mmap_rwsem);
		return VM_FAULT_SIGBUS;
	}

	page_phys = ((u64)vma->vm_pgoff << PAGE_SHIFT) +
		    ((vmf->address - vma->vm_start) & PAGE_MASK);
	if (npu40_validate_mmap_range(page_phys, PAGE_SIZE, &spec) != 0) {
		up_read(&dev->mmap_rwsem);
		return VM_FAULT_SIGBUS;
	}

	if (spec.region == NPU40_MMAP_BAR2_REG)
		bar_phys = dev->bar2_phys + (resource_size_t)spec.bar_offset;
	else
		bar_phys = dev->bar4_phys + (resource_size_t)spec.bar_offset;

	ret = vmf_insert_pfn(vma, vmf->address, (unsigned long)(bar_phys >> PAGE_SHIFT));
	up_read(&dev->mmap_rwsem);
	return ret;
}

static const struct vm_operations_struct npu40_vm_ops = {
	.open = npu40_vma_open,
	.close = npu40_vma_close,
	.fault = npu40_vma_fault,
};

static int npu40_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct npu40_fd *fd = filp->private_data;
	struct npu40_dev *dev = fd->dev;
	struct npu40_mmap_spec spec;
	struct npu40_vma_priv *priv;
	u64 phys_addr;
	u64 length;
	int ret;

	if (fd->is_monitor)
		return -EACCES;
	if (!(vma->vm_flags & VM_SHARED))
		return -EINVAL;
	if (vma->vm_pgoff > (ULONG_MAX >> PAGE_SHIFT))
		return -EINVAL;

	phys_addr = (u64)vma->vm_pgoff << PAGE_SHIFT;
	length = (u64)(vma->vm_end - vma->vm_start);
	ret = npu40_validate_mmap_range(phys_addr, length, &spec);
	if (ret)
		return ret;

	priv = kzalloc(sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	down_read(&dev->mmap_rwsem);
	if (!READ_ONCE(dev->online) || dev->mmap_revoked ||
	    fd->epoch != (u64)atomic64_read(&dev->epoch)) {
		up_read(&dev->mmap_rwsem);
		kfree(priv);
		return -ENODEV;
	}

	ret = npu40_power_get_mmap(dev);
	if (ret) {
		up_read(&dev->mmap_rwsem);
		kfree(priv);
		return ret;
	}

	kref_init(&priv->ref);
	priv->dev = dev;
	priv->epoch = fd->epoch;
	kref_get(&dev->kref);
	up_read(&dev->mmap_rwsem);

	if (spec.region == NPU40_MMAP_BAR2_REG)
		vma->vm_page_prot =
			pgprot_decrypted(pgprot_noncached(vma->vm_page_prot));
	else
		vma->vm_page_prot =
			pgprot_decrypted(pgprot_writecombine(vma->vm_page_prot));

	npu40_vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_ops = &npu40_vm_ops;
	vma->vm_private_data = priv;
	return 0;
}

static ssize_t npu40_read(struct file *filp, char __user *buf, size_t count,
			  loff_t *ppos)
{
	struct npu40_fd *fd = filp->private_data;
	struct npu40_dev *dev = fd->dev;
	struct npu40_mmap_spec spec;
	u32 val;
	int ret;

	if (*ppos < 0)
		return -EINVAL;

	ret = npu40_validate_rw_range((u64)*ppos, count, &spec);
	if (ret)
		return ret;

	down_read(&dev->io_rwsem);
	if (!npu40_fd_is_live(fd)) {
		up_read(&dev->io_rwsem);
		return -ENODEV;
	}

	if (spec.region == NPU40_MMAP_BAR2_REG)
		val = readl(dev->bar2 + spec.bar_offset);
	else
		val = readl(dev->bar4 + spec.bar_offset);
	up_read(&dev->io_rwsem);

	if (copy_to_user(buf, &val, sizeof(val)))
		return -EFAULT;

	*ppos += sizeof(val);
	return sizeof(val);
}

static ssize_t npu40_write(struct file *filp, const char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct npu40_fd *fd = filp->private_data;
	struct npu40_dev *dev = fd->dev;
	struct npu40_mmap_spec spec;
	u32 val;
	int ret;

	if (fd->is_monitor)
		return -EACCES;
	if (*ppos < 0)
		return -EINVAL;

	ret = npu40_validate_rw_range((u64)*ppos, count, &spec);
	if (ret)
		return ret;

	if (copy_from_user(&val, buf, sizeof(val)))
		return -EFAULT;

	down_read(&dev->io_rwsem);
	if (!npu40_fd_is_live(fd)) {
		up_read(&dev->io_rwsem);
		return -ENODEV;
	}

	if (spec.region == NPU40_MMAP_BAR2_REG)
		writel(val, dev->bar2 + spec.bar_offset);
	else
		writel(val, dev->bar4 + spec.bar_offset);
	up_read(&dev->io_rwsem);

	*ppos += sizeof(val);
	return sizeof(val);
}

static int npu40_ioctl_driver_info(struct npu40_dev *dev, void __user *arg)
{
	struct npu40_driver_info info;
	u32 active_fds, monitor_fds;

	memset(&info, 0, sizeof(info));

	mutex_lock(&dev->power_mutex);
	active_fds = dev->active_fds;
	monitor_fds = dev->monitor_fds;
	mutex_unlock(&dev->power_mutex);

	info.card[0] = (u32)dev->vendor_id | ((u32)dev->device_id << 16);
	info.card[1] = (u32)dev->sub_vid | ((u32)dev->sub_did << 16);
	info.card[2] = ((u32)dev->minor & 0xFFU) |
		       (((u32)dev->fw_patch & 0x7FFFU) << 16) |
		       (dev->fw_patch_en ? BIT(31) : 0U);
	info.card[3] = 0;

	info.pcie[0] = (u32)dev->pcie_gen |
		       ((u32)dev->pcie_lanes << 8) |
		       ((u32)dev->rev_id << 16) |
		       (dev->pcie_cap_ok ? BIT(24) : 0U);
	info.pcie[1] = dev->class_rev;

	info.driver[0] = NPU40_DRV_MAJOR | (NPU40_DRV_MINOR << 16);
	info.driver[1] = NPU40_DRV_PATCH | (NPU40_DRV_REV << 16);
	info.driver[2] = 0;
	info.driver[3] = 0;
	info.driver[4] = (active_fds & 0xFFFFU) |
			 ((monitor_fds & 0xFFFFU) << 16);

	info.slot[4] = dev->parent_hash;

	if (copy_to_user(arg, &info, sizeof(info)))
		return -EFAULT;
	return 0;
}

static int npu40_ioctl_fast_info(struct npu40_dev *dev, void __user *arg)
{
	struct npu40_fast_info info;
	u64 feats;

	memset(&info, 0, sizeof(info));

	feats = NPU40_FEAT_POLLED_DMA | NPU40_FEAT_BATCH_CQ |
		NPU40_FEAT_HOTPLUG_SAFE;
	if (dev->hwmon_registered)
		feats |= NPU40_FEAT_HWMON;
	if (dev->irq_vectors >= 32U)
		feats |= NPU40_FEAT_MSIX_MULTI;

	info.abi_version = NPU40_FAST_ABI_VERSION;
	info.poll_dma_threshold = npu40_get_poll_dma_threshold();
	info.feature_flags = feats;
	info.msi_vectors = dev->irq_vectors;

	mutex_lock(&dev->ddr_mutex);
	info.ddr_banks = dev->ddr_pool.num_banks;
	info.ddr_total_bytes = dev->ddr_pool.total_bytes;
	info.ddr_free_bytes = dev->ddr_pool.free_bytes;
	mutex_unlock(&dev->ddr_mutex);

	mutex_lock(&dev->power_mutex);
	info.active_fds = dev->active_fds;
	info.monitor_fds = dev->monitor_fds;
	mutex_unlock(&dev->power_mutex);

	info.hwmon_registered = dev->hwmon_registered ? 1U : 0U;
	info.max_dma_bytes = (u32)npu40_get_max_dma_bytes();

	if (copy_to_user(arg, &info, sizeof(info)))
		return -EFAULT;
	return 0;
}

static int npu40_ioctl_alloc_ddr(struct npu40_fd *fd, void __user *arg)
{
	struct npu40_dev *dev = fd->dev;
	struct npu40_ddr_req req;
	struct npu40_ddr_alloc *rec;
	u64 out_addr = 0, out_handle = 0;
	int ret;

	if (READ_ONCE(dev->dma_quarantined))
		return -EIO;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;

	if (req.byte_size == 0ULL)
		return -EINVAL;

	rec = kzalloc(sizeof(*rec), GFP_KERNEL);
	if (!rec)
		return -ENOMEM;

	mutex_lock(&dev->ddr_mutex);
	if (READ_ONCE(dev->dma_quarantined)) {
		mutex_unlock(&dev->ddr_mutex);
		kfree(rec);
		return -EIO;
	}

	ret = npu40_ddr_pool_alloc(&dev->ddr_pool, req.phy_addr, req.byte_size,
				   req.align_bits, &out_addr, &out_handle);
	if (ret) {
		mutex_unlock(&dev->ddr_mutex);
		kfree(rec);
		return ret;
	}

	rec->handle = out_handle;
	rec->phy_addr = out_addr;
	rec->byte_size = req.byte_size;
	rec->tgid = fd->tgid;
	list_add_tail(&rec->node, &fd->ddr_allocs);
	mutex_unlock(&dev->ddr_mutex);

	npu40_proc_add_ddr(dev, fd->tgid, (s64)req.byte_size);

	req.handle = out_handle;
	req.phy_addr = out_addr;

	if (copy_to_user(arg, &req, sizeof(req))) {
		struct npu40_ddr_alloc *pos, *found = NULL;
		bool quarantined = false;
		u64 freed_size = 0;

		mutex_lock(&dev->ddr_mutex);
		list_for_each_entry(pos, &fd->ddr_allocs, node) {
			if (pos == rec && pos->handle == out_handle) {
				found = pos;
				break;
			}
		}
		if (found) {
			list_del_init(&found->node);
			freed_size = found->byte_size;
			quarantined = READ_ONCE(dev->dma_quarantined);
			if (quarantined)
				npu40_quarantine_ddr_add(dev, found);
			else
				(void)npu40_ddr_pool_free(&dev->ddr_pool,
							  found->phy_addr,
							  found->byte_size);
		}
		mutex_unlock(&dev->ddr_mutex);
		if (found) {
			npu40_proc_add_ddr(dev, fd->tgid, -(s64)freed_size);
			if (!quarantined)
				kfree(found);
		}
		return -EFAULT;
	}

	return 0;
}

static int npu40_ioctl_free_ddr(struct npu40_fd *fd, void __user *arg)
{
	struct npu40_dev *dev = fd->dev;
	struct npu40_ddr_req req;
	struct npu40_ddr_alloc *rec, *found = NULL;
	int ret;

	if (READ_ONCE(dev->dma_quarantined))
		return -EIO;

	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;

	mutex_lock(&dev->ddr_mutex);
	if (READ_ONCE(dev->dma_quarantined)) {
		mutex_unlock(&dev->ddr_mutex);
		return -EIO;
	}

	list_for_each_entry(rec, &fd->ddr_allocs, node) {
		if (rec->phy_addr == req.phy_addr) {
			found = rec;
			break;
		}
	}

	if (!found) {
		mutex_unlock(&dev->ddr_mutex);
		return -ENOENT;
	}

	ret = npu40_ddr_pool_free(&dev->ddr_pool, found->phy_addr,
				  found->byte_size);
	if (ret) {
		mutex_unlock(&dev->ddr_mutex);
		return ret;
	}

	list_del(&found->node);
	mutex_unlock(&dev->ddr_mutex);

	npu40_proc_add_ddr(dev, found->tgid, -(s64)found->byte_size);
	kfree(found);
	return 0;
}

static int npu40_ioctl_snap_capture(struct npu40_fd *fd)
{
	struct npu40_dev *dev = fd->dev;
	struct npu40_proc_entry *pe;
	struct npu40_snap_item *items = NULL;
	size_t count = 0, i = 0;

	mutex_lock(&dev->proc_mutex);
	list_for_each_entry(pe, &dev->proc_list, node)
		count++;

	if (count > 0) {
		items = kvmalloc_array(count, sizeof(*items), GFP_KERNEL);
		if (!items) {
			mutex_unlock(&dev->proc_mutex);
			return -ENOMEM;
		}
		list_for_each_entry(pe, &dev->proc_list, node) {
			items[i].pid = pe->tgid;
			items[i].infer_count = pe->infer_count;
			items[i].mem_used = pe->ddr_bytes;
			i++;
		}
	}
	mutex_unlock(&dev->proc_mutex);

	mutex_lock(&fd->snap_mutex);
	kvfree(fd->snap_items);
	fd->snap_items = items;
	fd->snap_count = count;
	fd->snap_idx = 0;
	fd->snap_valid = true;
	mutex_unlock(&fd->snap_mutex);
	return 0;
}

static int npu40_ioctl_snap_release(struct npu40_fd *fd)
{
	mutex_lock(&fd->snap_mutex);
	kvfree(fd->snap_items);
	fd->snap_items = NULL;
	fd->snap_count = 0;
	fd->snap_idx = 0;
	fd->snap_valid = false;
	mutex_unlock(&fd->snap_mutex);
	return 0;
}

static int npu40_ioctl_snap_read(struct npu40_fd *fd, void __user *arg)
{
	struct npu40_snap_res res;

	memset(&res, 0, sizeof(res));

	mutex_lock(&fd->snap_mutex);
	if (!fd->snap_valid) {
		mutex_unlock(&fd->snap_mutex);
		return -EINVAL;
	}

	if (fd->snap_idx < fd->snap_count) {
		const struct npu40_snap_item *it = &fd->snap_items[fd->snap_idx];

		res.eos = 0;
		res.pid = it->pid;
		res.infer_count = it->infer_count;
		res.mem_used = it->mem_used;
		fd->snap_idx++;
	} else {
		res.eos = 1;
	}
	mutex_unlock(&fd->snap_mutex);

	if (copy_to_user(arg, &res, sizeof(res)))
		return -EFAULT;
	return 0;
}

static bool npu40_ioctl_allowed_on_monitor(unsigned int cmd)
{
	switch (cmd) {
	case NPU40_IOC_DRIVER_INFO:
	case NPU40_IOC_GET_TEMP:
	case NPU40_IOC_GET_CLK_NPU:
	case NPU40_IOC_GET_CLK_NOC:
	case NPU40_IOC_GET_CRC:
	case NPU40_IOC_GET_PWR_TOTAL:
	case NPU40_IOC_GET_CURR_TOTAL:
	case NPU40_IOC_GET_PWR_EXTRA:
	case NPU40_IOC_GET_CURR_EXTRA:
	case NPU40_IOC_GET_FD_COUNT:
	case NPU40_IOC_GET_VOLT_EXTRA:
	case NPU40_IOC_GET_VOLT_TOTAL:
	case NPU40_IOC_GET_FAN_DUTY:
	case NPU40_IOC_SNAP_CAPTURE:
	case NPU40_IOC_SNAP_RELEASE:
	case NPU40_IOC_SNAP_READ:
	case NPU40_IOC_GET_TEMP_MISC:
	case NPU40_IOC_GET_CHIP_ID:
	case NPU40_IOC_FAST_INFO:
		return true;
	default:
		return false;
	}
}

static long npu40_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct npu40_fd *fd = filp->private_data;
	struct npu40_dev *dev = fd->dev;
	void __user *uarg = (void __user *)arg;
	long ret = 0;

	if (_IOC_TYPE(cmd) != NPU40_IOC_MAGIC)
		return -ENOTTY;

	if (fd->is_monitor && !npu40_ioctl_allowed_on_monitor(cmd))
		return -ENOTTY;

	down_read(&dev->io_rwsem);
	if (!npu40_fd_is_live(fd)) {
		up_read(&dev->io_rwsem);
		return -ENODEV;
	}

	switch (cmd) {
	case NPU40_IOC_DRIVER_INFO:
		ret = npu40_ioctl_driver_info(dev, uarg);
		break;

	case NPU40_IOC_FAST_INFO:
		ret = npu40_ioctl_fast_info(dev, uarg);
		break;

	case NPU40_IOC_GET_TEMP: {
		int bus = 0;

		ret = npu40_read_temps(dev, &bus, NULL, NULL, NULL, NULL);
		if (!ret)
			ret = bus;
		break;
	}

	case NPU40_IOC_GET_TEMP_MISC: {
		int misc = 0;

		ret = npu40_read_temps(dev, NULL, NULL, NULL, NULL, &misc);
		if (!ret)
			ret = misc;
		break;
	}

	case NPU40_IOC_GET_CLK_NPU: {
		u32 hz = 0;

		ret = npu40_read_clk_npu(dev, &hz);
		if (!ret)
			ret = (long)(unsigned long)hz;
		break;
	}

	case NPU40_IOC_GET_CLK_NOC: {
		u32 hz = 0;

		ret = npu40_read_clk_noc(dev, &hz);
		if (!ret)
			ret = (long)(unsigned long)hz;
		break;
	}

	case NPU40_IOC_GET_CRC: {
		u32 crc = 0;

		ret = npu40_read_crc(dev, &crc);
		if (!ret)
			ret = (long)(unsigned long)crc;
		break;
	}

	case NPU40_IOC_GET_PWR_TOTAL:
	case NPU40_IOC_GET_CURR_TOTAL:
	case NPU40_IOC_GET_VOLT_TOTAL: {
		struct npu40_power_reading r;

		ret = npu40_read_power_rail(dev, false, &r);
		if (!ret) {
			if (cmd == NPU40_IOC_GET_PWR_TOTAL)
				ret = r.power_mw;
			else if (cmd == NPU40_IOC_GET_CURR_TOTAL)
				ret = r.current_ma;
			else
				ret = r.voltage_mv;
		}
		break;
	}

	case NPU40_IOC_GET_PWR_EXTRA:
	case NPU40_IOC_GET_CURR_EXTRA:
	case NPU40_IOC_GET_VOLT_EXTRA: {
		struct npu40_power_reading r;

		ret = npu40_read_power_rail(dev, true, &r);
		if (!ret) {
			if (cmd == NPU40_IOC_GET_PWR_EXTRA)
				ret = r.power_mw;
			else if (cmd == NPU40_IOC_GET_CURR_EXTRA)
				ret = r.current_ma;
			else
				ret = r.voltage_mv;
		}
		break;
	}

	case NPU40_IOC_GET_FD_COUNT:
		mutex_lock(&dev->power_mutex);
		ret = (long)dev->active_fds;
		mutex_unlock(&dev->power_mutex);
		break;

	case NPU40_IOC_GET_FAN_DUTY: {
		u32 pct = 0;

		ret = npu40_read_fan_duty(dev, &pct);
		if (!ret)
			ret = (long)pct;
		break;
	}

	case NPU40_IOC_GET_CHIP_ID: {
		u32 cid = 0;

		ret = npu40_read_chip_id(dev, &cid);
		if (!ret)
			ret = (long)cid;
		break;
	}

	case NPU40_IOC_LOCK_CORES: {
		struct npu40_core_lock req;

		if (copy_from_user(&req, uarg, sizeof(req))) {
			ret = -EFAULT;
			break;
		}
		ret = npu40_core_lock_ioctl(fd, &req);
		if (!ret && copy_to_user(uarg, &req, sizeof(req))) {
			u32 mask = npu40_normalize_core_sel(req.cores);

			npu40_core_rollback_lock(fd, mask);
			ret = -EFAULT;
		}
		break;
	}

	case NPU40_IOC_UNLOCK_CORES: {
		struct npu40_core_sel req;

		if (copy_from_user(&req, uarg, sizeof(req))) {
			ret = -EFAULT;
			break;
		}
		ret = npu40_core_unlock_ioctl(fd, &req);
		break;
	}

	case NPU40_IOC_POST_INFER: {
		struct npu40_core_sel req;
		u32 mask;

		if (copy_from_user(&req, uarg, sizeof(req))) {
			ret = -EFAULT;
			break;
		}
		mask = npu40_normalize_core_sel(req.cores);
		ret = npu40_core_post_infer(fd, mask, false, 0);
		break;
	}

	case NPU40_IOC_POST_INFER_CQ: {
		struct npu40_core_cq req;
		u32 mask;

		if (copy_from_user(&req, uarg, sizeof(req))) {
			ret = -EFAULT;
			break;
		}
		mask = npu40_normalize_core_sel(req.cores);
		ret = npu40_core_post_infer(fd, mask, true, req.cq_value);
		break;
	}

	case NPU40_IOC_WAIT_DONE: {
		struct npu40_core_wait req;
		u32 mask;

		if (copy_from_user(&req, uarg, sizeof(req))) {
			ret = -EFAULT;
			break;
		}
		mask = npu40_normalize_core_sel(req.cores);
		ret = npu40_core_wait_done(fd, mask, req.timeout_ms);
		break;
	}

	case NPU40_IOC_SUBMIT_BATCH: {
		struct npu40_cq_batch *batch;

		batch = kzalloc(sizeof(*batch), GFP_KERNEL);
		if (!batch) {
			ret = -ENOMEM;
			break;
		}
		if (copy_from_user(batch, uarg, sizeof(*batch))) {
			kfree(batch);
			ret = -EFAULT;
			break;
		}
		ret = npu40_core_submit_batch(fd, batch);
		if (copy_to_user(uarg, batch, sizeof(*batch)) && ret == 0)
			ret = -EFAULT;
		kfree(batch);
		break;
	}

	case NPU40_IOC_ALLOC_DDR:
		ret = npu40_ioctl_alloc_ddr(fd, uarg);
		break;

	case NPU40_IOC_FREE_DDR:
		ret = npu40_ioctl_free_ddr(fd, uarg);
		break;

	case NPU40_IOC_SNAP_CAPTURE:
		ret = npu40_ioctl_snap_capture(fd);
		break;

	case NPU40_IOC_SNAP_RELEASE:
		ret = npu40_ioctl_snap_release(fd);
		break;

	case NPU40_IOC_SNAP_READ:
		ret = npu40_ioctl_snap_read(fd, uarg);
		break;

	case NPU40_IOC_DMA_ALLOC: {
		struct npu40_dma_mem req;

		if (copy_from_user(&req, uarg, sizeof(req))) {
			ret = -EFAULT;
			break;
		}
		ret = npu40_dma_alloc_ioctl(fd, &req);
		break;
	}

	case NPU40_IOC_DMA_FREE: {
		struct npu40_dma_mem req;

		if (copy_from_user(&req, uarg, sizeof(req))) {
			ret = -EFAULT;
			break;
		}
		ret = npu40_dma_free_ioctl(fd, &req);
		break;
	}

	case NPU40_IOC_DMA_XFER: {
		struct npu40_dma_job job;

		if (copy_from_user(&job, uarg, sizeof(job))) {
			ret = -EFAULT;
			break;
		}
		ret = npu40_dma_xfer_common(fd, job.phy_addr, job.user_ptr,
					    job.byte_size, job.byte_offset,
					    job.direction, 0, 0, false);
		break;
	}

	case NPU40_IOC_DMA_POLL: {
		struct npu40_dma_poll job;

		if (copy_from_user(&job, uarg, sizeof(job))) {
			ret = -EFAULT;
			break;
		}
		ret = npu40_dma_xfer_common(fd, job.phy_addr, job.user_ptr,
					    job.byte_size, job.byte_offset,
					    job.direction, job.poll_timeout_us,
					    job.flags, true);
		break;
	}

	default:
		ret = -ENOTTY;
		break;
	}

	up_read(&dev->io_rwsem);
	return ret;
}

const struct file_operations npu40_fops = {
	.owner = THIS_MODULE,
	.open = npu40_open,
	.release = npu40_release,
	.read = npu40_read,
	.write = npu40_write,
	.mmap = npu40_mmap,
	.unlocked_ioctl = npu40_ioctl,
	.llseek = default_llseek,
};

// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2025, NVIDIA CORPORATION & AFFILIATES. All rights reserved
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/device.h>
#include <linux/eventfd.h>
#include <linux/file.h>
#include <linux/interrupt.h>
#include <linux/iommu.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/uaccess.h>

#include "vfio_pci_priv.h"

#define DRIVER_AUTHOR "Zhi Wang <zhiw@nvidia.com>"
#define DRIVER_DESC "core driver for VFIO based CXL devices"

/* Standard CXL-type 2 driver initialization sequence */
static int enable_cxl(struct vfio_cxl_core_device *cxl, u16 dvsec,
		      struct vfio_cxl_dev_info *info)
{
	struct vfio_pci_core_device *pci = &cxl->pci_core;
	struct vfio_cxl *cxl_core = cxl->cxl_core;
	struct pci_dev *pdev = pci->pdev;
	u64 offset, size, count;
	int ret;

	ret = cxl_pci_setup_regs(pdev, CXL_REGLOC_RBI_COMPONENT,
				 &cxl_core->cxlds.reg_map);
	if (ret) {
		pci_err(pdev, "VFIO-CXL: CXL component registers not found\n");
		return ret;
	}

	ret = cxl_get_hdm_reg_info(&cxl_core->cxlds, &count, &offset, &size);
	if (ret)
		return ret;

	if (WARN_ON(!count || !size))
		return -ENODEV;

	cxl->hdm_count = count;
	cxl->hdm_reg_offset = offset;
	cxl->hdm_reg_size = size;

	/* Some devices don't have media ready support. E.g. AMD SFC. */
	if (!info->no_media_ready) {
		ret = cxl_await_range_active(&cxl_core->cxlds);
		if (ret)
			return -ENODEV;
	}

	/* @TODO */
	cxl_core->cxlds.media_ready = true;

	if (cxl_set_capacity(&cxl_core->cxlds, SZ_256M)) {
		pci_err(pdev, "dpa capacity setup failed\n");
		return -ENODEV;
	}

	cxl_core->cxlmd = devm_cxl_add_memdev(&pdev->dev,
					      &cxl_core->cxlds, NULL);
	if (IS_ERR(cxl_core->cxlmd))
		return PTR_ERR(cxl_core->cxlmd);

	cxl_core->region.noncached = info->noncached_region;

	return 0;
}

static void disable_cxl(struct vfio_cxl_core_device *cxl)
{
	struct vfio_cxl *cxl_core = cxl->cxl_core;

	if (!cxl->hdm_count)
		return;

	if (cxl_core->region.precommitted) {
		kfree(cxl_core->region.region);
		cxl_core->region.region = NULL;
	}

	WARN_ON(cxl_core->region.region);

	if (cxl_core->cxled) {
		cxl_decoder_detach(NULL, cxl_core->cxled, 0, DETACH_INVALIDATE);
		cxl_dpa_free(cxl_core->cxled);
	}

	if (cxl_core->cxlrd)
		cxl_put_root_decoder(cxl_core->cxlrd);
}

static void discover_precommitted_region(struct vfio_cxl_core_device *cxl)
{
	struct cxl_region **cxlrs = NULL;
	struct vfio_cxl *cxl_core = cxl->cxl_core;
	int num, ret;

	ret = cxl_get_committed_regions(cxl_core->cxlmd, &cxlrs, &num);
	if (ret || !cxlrs) {
		kfree(cxlrs);
		return;
	}

	WARN_ON(num > 1);

	cxl_core->region.region = cxlrs[0];
	cxl_core->region.precommitted = true;
}

int vfio_cxl_core_enable(struct vfio_cxl_core_device *cxl,
			 struct vfio_cxl_dev_info *info)
{
	struct vfio_pci_core_device *pci = &cxl->pci_core;
	struct pci_dev *pdev = pci->pdev;
	struct vfio_cxl *cxl_core = cxl->cxl_core;
	u16 dvsec;
	int ret;

	dvsec = pci_find_dvsec_capability(pdev, PCI_VENDOR_ID_CXL,
					  PCI_DVSEC_CXL_DEVICE);
	if (!dvsec)
		return -ENODEV;

	cxl_core = devm_cxl_dev_state_create(&pdev->dev, CXL_DEVTYPE_DEVMEM,
					     pdev->dev.id, dvsec, struct vfio_cxl,
					     cxlds, false);
	if (!cxl_core) {
		pci_err(pdev, "VFIO-CXL: CXL state creation failed");
		return -ENOMEM;
	}

	ret = vfio_pci_core_enable(pci);
	if (ret)
		return ret;

	ret = enable_cxl(cxl, dvsec, info);
	if (ret)
		goto err;

	discover_precommitted_region(cxl);

	return 0;

err:
	vfio_pci_core_disable(pci);
	return ret;
}
EXPORT_SYMBOL_GPL(vfio_cxl_core_enable);

void vfio_cxl_core_finish_enable(struct vfio_cxl_core_device *cxl)
{
	struct vfio_pci_core_device *pci = &cxl->pci_core;

	vfio_pci_core_finish_enable(pci);
}
EXPORT_SYMBOL_GPL(vfio_cxl_core_finish_enable);

static void disable_device(struct vfio_cxl_core_device *cxl)
{
	disable_cxl(cxl);
}

void vfio_cxl_core_disable(struct vfio_cxl_core_device *cxl)
{
	disable_device(cxl);
	vfio_pci_core_disable(&cxl->pci_core);
}
EXPORT_SYMBOL_GPL(vfio_cxl_core_disable);

void vfio_cxl_core_close_device(struct vfio_device *vdev)
{
	struct vfio_pci_core_device *pci =
		container_of(vdev, struct vfio_pci_core_device, vdev);
	struct vfio_cxl_core_device *cxl = vfio_pci_core_to_cxl(pci);

	disable_device(cxl);
	vfio_pci_core_close_device(vdev);
}
EXPORT_SYMBOL_GPL(vfio_cxl_core_close_device);

static int get_hpa_and_request_dpa(struct vfio_cxl_core_device *cxl, u64 size)
{
	u64 max;
	struct vfio_cxl *cxl_core = cxl->cxl_core;

	cxl_core->cxlrd = cxl_get_hpa_freespace(cxl_core->cxlmd, 1,
						CXL_DECODER_F_RAM |
						CXL_DECODER_F_TYPE2,
						&max);
	if (IS_ERR(cxl_core->cxlrd))
		return PTR_ERR(cxl_core->cxlrd);

	if (max < size)
		return -ENOSPC;

	cxl_core->cxled = cxl_request_dpa(cxl_core->cxlmd, CXL_PARTMODE_RAM, size);
	if (IS_ERR(cxl_core->cxled))
		return PTR_ERR(cxl_core->cxled);

	return 0;
}

int vfio_cxl_core_create_cxl_region(struct vfio_cxl_core_device *cxl, u64 size)
{
	struct cxl_region *region;
	struct range range;
	int ret;
	struct vfio_cxl *cxl_core = cxl->cxl_core;

	if (WARN_ON(cxl_core->region.region))
		return -EEXIST;

	ret = get_hpa_and_request_dpa(cxl, size);
	if (ret)
		return ret;

	region = cxl_create_region(cxl_core->cxlrd, &cxl_core->cxled, true);
	if (IS_ERR(region)) {
		ret = PTR_ERR(region);
		cxl_dpa_free(cxl_core->cxled);
		return ret;
	}

	cxl_get_region_range(region, &range);

	cxl_core->region.addr = range.start;
	cxl_core->region.size = size;
	cxl_core->region.region = region;
	return 0;
}
EXPORT_SYMBOL_GPL(vfio_cxl_core_create_cxl_region);

void vfio_cxl_core_destroy_cxl_region(struct vfio_cxl_core_device *cxl)
{
	struct vfio_cxl *cxl_core = cxl->cxl_core;

	if (!cxl_core->region.region)
		return;

	cxl_decoder_detach(NULL, cxl_core->cxled, 0, DETACH_INVALIDATE);
	cxl_put_root_decoder(cxl_core->cxlrd);
	cxl_dpa_free(cxl_core->cxled);
	cxl_core->region.region = NULL;
}
EXPORT_SYMBOL_GPL(vfio_cxl_core_destroy_cxl_region);

static int vfio_cxl_region_mmap(struct vfio_pci_core_device *pci,
				struct vfio_pci_region *region,
				struct vm_area_struct *vma)
{
	struct vfio_cxl_region *cxl_region = region->data;
	u64 req_len, pgoff, req_start, end;
	int ret;

	if (!(region->flags & VFIO_REGION_INFO_FLAG_MMAP))
		return -EINVAL;

	if (!(region->flags & VFIO_REGION_INFO_FLAG_READ) &&
	    (vma->vm_flags & VM_READ))
		return -EPERM;

	if (!(region->flags & VFIO_REGION_INFO_FLAG_WRITE) &&
	    (vma->vm_flags & VM_WRITE))
		return -EPERM;

	pgoff = vma->vm_pgoff &
		((1U << (VFIO_PCI_OFFSET_SHIFT - PAGE_SHIFT)) - 1);

	if (check_sub_overflow(vma->vm_end, vma->vm_start, &req_len) ||
	    check_add_overflow(PHYS_PFN(cxl_region->addr), pgoff, &req_start) ||
	    check_add_overflow(PFN_PHYS(pgoff), req_len, &end))
		return -EOVERFLOW;

	if (end > cxl_region->size)
		return -EINVAL;

	vma->vm_private_data = pci;
	if (cxl_region->noncached)
		vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
	vma->vm_page_prot = pgprot_decrypted(vma->vm_page_prot);

	vm_flags_set(vma, VM_ALLOW_ANY_UNCACHED | VM_IO | VM_PFNMAP |
		     VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_ops = &vfio_pci_mmap_ops;

	ret = remap_pfn_range(vma, vma->vm_start, req_start,
			      req_len, vma->vm_page_prot);
	if (ret)
		return ret;

	vma->vm_pgoff = req_start;

	return 0;
}

static ssize_t vfio_cxl_region_rw(struct vfio_pci_core_device *core_dev,
				  char __user *buf, size_t count, loff_t *ppos,
				  bool iswrite)
{
	unsigned int i = VFIO_PCI_OFFSET_TO_INDEX(*ppos) - VFIO_PCI_NUM_REGIONS;
	struct vfio_cxl_region *cxl_region = core_dev->region[i].data;
	loff_t pos = *ppos & VFIO_PCI_OFFSET_MASK;

	if (!count)
		return 0;

	return vfio_pci_core_do_io_rw(core_dev, false,
				      cxl_region->vaddr,
				      (char __user *)buf, pos, count,
				      0, 0, iswrite);
}

static void vfio_cxl_region_release(struct vfio_pci_core_device *vdev,
				    struct vfio_pci_region *region)
{
}

static const struct vfio_pci_regops vfio_cxl_regops = {
	.rw             = vfio_cxl_region_rw,
	.mmap           = vfio_cxl_region_mmap,
	.release        = vfio_cxl_region_release,
};

int vfio_cxl_core_register_cxl_region(struct vfio_cxl_core_device *cxl)
{
	struct vfio_pci_core_device *pci = &cxl->pci_core;
	struct vfio_cxl *cxl_core = cxl->cxl_core;
	u32 flags;
	int ret;

	if (WARN_ON(!cxl_core->region.region || cxl_core->region.vaddr))
		return -EEXIST;

	cxl_core->region.vaddr = ioremap(cxl_core->region.addr, cxl_core->region.size);
	if (!cxl_core->region.addr)
		return -EFAULT;

	flags = VFIO_REGION_INFO_FLAG_READ |
		VFIO_REGION_INFO_FLAG_WRITE |
		VFIO_REGION_INFO_FLAG_MMAP;

	ret = vfio_pci_core_register_dev_region(pci,
			PCI_VENDOR_ID_CXL | VFIO_REGION_TYPE_PCI_VENDOR_TYPE,
			VFIO_REGION_SUBTYPE_CXL, &vfio_cxl_regops,
			cxl_core->region.size, flags, &cxl_core->region);
	if (ret) {
		iounmap(cxl_core->region.vaddr);
		cxl_core->region.vaddr = NULL;
		return ret;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(vfio_cxl_core_register_cxl_region);

void vfio_cxl_core_unregister_cxl_region(struct vfio_cxl_core_device *cxl)
{
	struct vfio_cxl *cxl_core = cxl->cxl_core;

	if (WARN_ON(!cxl_core->region.region || !cxl_core->region.vaddr))
		return;

	iounmap(cxl_core->region.vaddr);
	cxl_core->region.vaddr = NULL;
}
EXPORT_SYMBOL_GPL(vfio_cxl_core_unregister_cxl_region);

ssize_t vfio_cxl_core_read(struct vfio_device *core_vdev, char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct vfio_pci_core_device *vdev =
		container_of(core_vdev, struct vfio_pci_core_device, vdev);

	return vfio_pci_rw(vdev, buf, count, ppos, false);
}
EXPORT_SYMBOL_GPL(vfio_cxl_core_read);

ssize_t vfio_cxl_core_write(struct vfio_device *core_vdev, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct vfio_pci_core_device *vdev =
		container_of(core_vdev, struct vfio_pci_core_device, vdev);

	return vfio_pci_rw(vdev, (char __user *)buf, count, ppos, true);
}
EXPORT_SYMBOL_GPL(vfio_cxl_core_write);

MODULE_LICENSE("GPL");
MODULE_AUTHOR(DRIVER_AUTHOR);
MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_IMPORT_NS("CXL");
MODULE_SOFTDEP("pre: cxl_core cxl_port cxl_acpi cxl-mem");

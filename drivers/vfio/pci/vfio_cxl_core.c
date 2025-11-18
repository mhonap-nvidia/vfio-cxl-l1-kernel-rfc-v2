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

	WARN_ON(cxl_core->region.region);

	if (!cxl->hdm_count)
		return;

	if (cxl_core->cxled) {
		cxl_decoder_detach(NULL, cxl_core->cxled, 0, DETACH_INVALIDATE);
		cxl_dpa_free(cxl_core->cxled);
	}

	if (cxl_core->cxlrd)
		cxl_put_root_decoder(cxl_core->cxlrd);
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

MODULE_LICENSE("GPL");
MODULE_AUTHOR(DRIVER_AUTHOR);
MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_IMPORT_NS("CXL");
MODULE_SOFTDEP("pre: cxl_core cxl_port cxl_acpi cxl-mem");

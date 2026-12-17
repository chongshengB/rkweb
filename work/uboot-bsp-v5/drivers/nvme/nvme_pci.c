// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (C) 2017 NXP Semiconductors
 * Copyright (C) 2017 Bin Meng <bmeng.cn@gmail.com>
 */

#include <dm.h>
#include <init.h>
#include <pci.h>
#include "nvme.h"

static int nvme_bind(struct udevice *udev)
{
	static int ndev_num;
	char name[20];

	sprintf(name, "nvme#%d", ndev_num++);

	return device_set_name(udev, name);
}

static int nvme_probe(struct udevice *udev)
{
	struct nvme_dev *ndev = dev_get_priv(udev);
	struct pci_child_plat *pplat;
	u32 bar0, cls;
	u16 did;

	pplat = dev_get_parent_plat(udev);
	sprintf(ndev->vendor, "0x%.4x", pplat->vendor);

	ndev->instance = trailing_strtol(udev->name);

	/*
	 * Read BAR0 / device id / class up front so that, if the BAR
	 * cannot be mapped, we can log the raw configuration instead of
	 * dereferencing a NULL bar pointer in nvme_init().
	 */
	dm_pci_read_config32(udev, PCI_BASE_ADDRESS_0, &bar0);
	dm_pci_read_config16(udev, PCI_DEVICE_ID, &did);
	dm_pci_read_config32(udev, PCI_CLASS_REVISION, &cls);

	ndev->bar = dm_pci_map_bar(udev, PCI_BASE_ADDRESS_0, 0, 0,
				   PCI_REGION_TYPE, PCI_REGION_MEM);
	if (!ndev->bar) {
		printf("nvme: %s BAR0 map failed (vid:did 0x%.4x:0x%.4x, "
		       "class 0x%06x, raw BAR0 0x%08x), skip\n",
		       udev->name, pplat->vendor, did,
		       (u32)(cls >> 16), bar0);
		return -ENODEV;
	}

	/* Turn on bus-mastering */
	dm_pci_clrset_config16(udev, PCI_COMMAND, 0, PCI_COMMAND_MASTER);

	return nvme_init(udev);
}

U_BOOT_DRIVER(nvme) = {
	.name	= "nvme",
	.id	= UCLASS_NVME,
	.bind	= nvme_bind,
	.probe	= nvme_probe,
	.priv_auto	= sizeof(struct nvme_dev),
};

struct pci_device_id nvme_supported[] = {
	{ PCI_DEVICE_CLASS(PCI_CLASS_STORAGE_EXPRESS, ~0) },
	{}
};

U_BOOT_PCI_DEVICE(nvme, nvme_supported);

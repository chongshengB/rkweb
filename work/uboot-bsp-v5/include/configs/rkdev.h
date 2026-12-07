/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * DC-A588 (RK3588) - U-Boot web flasher board
 */

#ifndef __RKDEV_H
#define __RKDEV_H

#include <configs/rk3588_common.h>

/* rockchip-common.h overrides CONFIG_BOOTCOMMAND, take it back */
#undef CONFIG_BOOTCOMMAND
#define CONFIG_BOOTCOMMAND	"rkdevboot"

#define ROCKCHIP_DEVICE_SETTINGS \
		"stdout=serial\0" \
		"stderr=serial\0"

#endif /* __RKDEV_H */

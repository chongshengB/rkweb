/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * rkdev 板（rkweb 网页刷机固件）—— 按 SoC 选 common 头。
 *
 * 上游只有 rk3588 版，RK3399 / RK3576 复用同一套 board/rockchip/rkdev 代码，
 * 所以这里按 .config 里的 SoC 分发，三个 SoC 都能编。
 */

#ifndef __RKDEV_H
#define __RKDEV_H

/* 让 U-Boot 控制台只走串口（屏上是 rkweb 自己的点阵提示） */
#ifndef ROCKCHIP_DEVICE_SETTINGS
#define ROCKCHIP_DEVICE_SETTINGS \
		"stdout=serial\0" \
		"stderr=serial\0"
#endif

#if defined(CONFIG_ROCKCHIP_RK3399)
#include <configs/rk3399_common.h>
#elif defined(CONFIG_ROCKCHIP_RK3576)
#include <configs/rk3576_common.h>
#elif defined(CONFIG_ROCKCHIP_RK3588)
#include <configs/rk3588_common.h>
#else
#error "rkdev: this board package only supports RK3399 / RK3576 / RK3588"
#endif

/* rockchip-common.h 会覆盖 CONFIG_BOOTCOMMAND，拿回来 */
#undef CONFIG_BOOTCOMMAND
#define CONFIG_BOOTCOMMAND	"rkdevboot"

#endif /* __RKDEV_H */

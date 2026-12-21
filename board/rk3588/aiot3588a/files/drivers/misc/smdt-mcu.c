// SPDX-License-Identifier: GPL-2.0+
/*
 * smdt-mcu.c - STM8S00K3 companion MCU (U-Boot port)
 *
 * 从内核 drivers/misc/smdt-mcu.c 移植刷机所需的最小功能。内核版用
 * workqueue 每 5s 喂一次狗，否则 MCU 会切断 SoC 电源；U-Boot 没有 workqueue，
 * 所以这里：
 *  - probe 时把 watchdog 配好并喂一次；
 *  - 导出弱函数 smdtmcu_feed()，由 rkweb 主循环周期调用（见 rkweb.c），
 *    防止长时间刷写时掉电。
 *
 * 内核 PWM/sysfs/IRQ/关机事件处理在 U-Boot 里没有对应框架，全部裁剪；
 * 背光由 U-Boot 其它路径处理，这里不碰 PWM 寄存器。
 *
 * 寄存器协议（与原厂一致）：
 *   写 reg R: dm_i2c_write(client, R, value)
 *   读 reg R: dm_i2c_read(client, R | 0x80, &value, 1)
 */

#include <dm.h>
#include <i2c.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/string.h>

#define SMDTMCU_REG_STATUS		0x3a
#define SMDTMCU_REG_FW_VERSION		0x3b

#define SMDTMCU_REG_WATCHDOG_CTRL	0x32
#define SMDTMCU_REG_WATCHDOG_CFG	0x51
#define SMDTMCU_REG_WATCHDOG_FEED	0x33

#define SMDTMCU_WATCHDOG_FEED_VALUE	0xab
#define SMDTMCU_WATCHDOG_CFG_VALUE	0x33

#define SMDTMCU_STATUS_READY_1		0x89
#define SMDTMCU_STATUS_READY_2		0x56

/* 全局句柄：给 rkweb 主循环里的 smdtmcu_feed() 用 */
static struct udevice *smdtmcu_dev;

static int smdtmcu_read(struct udevice *dev, u8 reg, u8 *val)
{
	return dm_i2c_read(dev, reg | 0x80, val, 1);
}

static int smdtmcu_write(struct udevice *dev, u8 reg, u8 val)
{
	return dm_i2c_write(dev, reg, &val, 1);
}

/* 写后回读确认（0x33 是只写寄存器，跳过回读） */
static int smdtmcu_write_verify(struct udevice *dev, u8 reg, u8 val)
{
	int i, ret;
	u8 rd;

	if (reg == SMDTMCU_REG_WATCHDOG_FEED)
		return smdtmcu_write(dev, reg, val);

	for (i = 0; i < 4; i++) {
		ret = smdtmcu_write(dev, reg, val);
		if (ret)
			continue;
		mdelay(2);
		ret = smdtmcu_read(dev, reg, &rd);
		if (!ret && rd == val)
			return 0;
	}

	return -EIO;
}

static int smdtmcu_wait_ready(struct udevice *dev)
{
	int i, ret;
	u8 val = 0;

	for (i = 0; i < 20; i++) {
		ret = smdtmcu_read(dev, SMDTMCU_REG_STATUS, &val);
		if (!ret && (val == SMDTMCU_STATUS_READY_1 ||
			     val == SMDTMCU_STATUS_READY_2))
			return 0;
		mdelay(10);
	}

	return -ETIMEDOUT;
}

/*
 * 装狗 + 喂狗，取自 vendor userspace feeder 的简版：
 *   0x32=0 关狗 -> 0x32=1 开狗 -> 0x51=0x33 装载配置 -> 0x33=0xab 喂狗
 * 即使读回确认失败也继续喂，避免 MCU 真的把板子断掉。
 */
static void smdtmcu_watchdog_arm(struct udevice *dev)
{
	smdtmcu_write_verify(dev, SMDTMCU_REG_WATCHDOG_CTRL, 0);
	smdtmcu_write_verify(dev, SMDTMCU_REG_WATCHDOG_CTRL, 1);
	smdtmcu_write_verify(dev, SMDTMCU_REG_WATCHDOG_CFG,
			     SMDTMCU_WATCHDOG_CFG_VALUE);
	smdtmcu_write(dev, SMDTMCU_REG_WATCHDOG_FEED,
		      SMDTMCU_WATCHDOG_FEED_VALUE);
}

static int smdtmcu_probe(struct udevice *dev)
{
	u8 fw = 0;

	smdtmcu_dev = dev;

	if (smdtmcu_wait_ready(dev))
		printf("smdt-mcu: MCU not ready, continuing anyway\n");

	if (!smdtmcu_read(dev, SMDTMCU_REG_FW_VERSION, &fw))
		printf("smdt-mcu: firmware 0x%02x\n", fw);

	smdtmcu_watchdog_arm(dev);

	return 0;
}

/*
 * rkweb 主循环调用：每次写 0xab 喂狗。用 weak 定义，这样没编进来这个驱动时
 * rkweb.c 里的调用解析到空实现，不会链接失败。
 */
void smdtmcu_feed(void)
{
	struct udevice *dev = smdtmcu_dev;

	if (!dev)
		return;

	smdtmcu_write(dev, SMDTMCU_REG_WATCHDOG_FEED,
		      SMDTMCU_WATCHDOG_FEED_VALUE);
}

static const struct udevice_id smdtmcu_ids[] = {
	{ .compatible = "smdtmcu,STM8S00K3" },
	{ }
};

U_BOOT_DRIVER(smdtmcu) = {
	.name		= "smdtmcu",
	.id		= UCLASS_MISC,
	.of_match	= smdtmcu_ids,
	.probe		= smdtmcu_probe,
	.flags		= DM_FLAG_PROBE_AFTER_BIND,
};

// SPDX-License-Identifier: GPL-2.0+
/*
 * easyaccess_power.c - 亿微/瑞芯微 "easyaccess" GPIO 电源开关驱动
 *
 * 原厂 dts 用一个 easyaccess 节点描述整板各路电源/复位脚，形如：
 *
 *	easyaccess {
 *		compatible = "evideo,easyaccess";
 *		pinctrl-names = "default";
 *		pinctrl-0 = <&usb20_power_en &usb31_power_en>;
 *		gpios = <&gpio4 RK_PA7 GPIO_ACTIVE_LOW>,
 *			<&gpio0 RK_PC4 GPIO_ACTIVE_HIGH>;
 *		gpio-names = "usb20_power", "usb31_power";
 *	};
 *
 * 按 gpio-names 的顺序遍历 gpios，把每路按 DT 声明的极性输出成"使能"电平。
 * 只有带该节点的板子才会 bind，CONFIG_EASYACCESS_POWER 控制是否编译。
 *
 * 注意：U-Boot 的 dm_autoprobe() 只 probe 带 DM_FLAG_PROBE_AFTER_BIND 的
 * 设备，所以本驱动必须置该标志，否则 .probe 永远不会被调用。
 * 另外在 misc_init_r()（board_late_init 之前）再重跑一次，防止后续
 * pinctrl/PHY 初始化把电平改回去。
 */

#include <dm.h>
#include <dm/device.h>
#include <dm/pinctrl.h>
#include <asm/gpio.h>
#include <linux/delay.h>

static void easyaccess_apply(struct udevice *dev, const char *tag)
{
	struct gpio_desc gpio;
	const char *name;
	int i, n, ret, old;

	n = dev_read_string_count(dev, "gpio-names");
	if (n <= 0) {
		printf("easyaccess%s: no gpio-names\n", tag);
		return;
	}

	for (i = 0; i < n; i++) {
		if (dev_read_string_index(dev, "gpio-names", i, &name))
			name = "?";

		ret = gpio_request_by_name(dev, "gpios", i, &gpio,
					   GPIOD_IS_OUT);
		if (ret) {
			printf("easyaccess%s: %s: request failed (%d)\n",
			       tag, name, ret);
			continue;
		}

		old = dm_gpio_get_value(&gpio);
		dm_gpio_set_value(&gpio, 1);
		printf("easyaccess%s: %s gpio%u %d->%d\n", tag, name,
		       gpio.offset, old, dm_gpio_get_value(&gpio));
	}

	mdelay(20);
}

static int easyaccess_power_probe(struct udevice *dev)
{
	int ret;

	/* 引脚复用：device_probe() 会自动应用本节点 pinctrl-0，这里显式补一次 */
	ret = pinctrl_select_state(dev, "default");
	if (ret && ret != -ENODEV)
		printf("easyaccess: pinctrl select failed (%d)\n", ret);

	easyaccess_apply(dev, "");

	return 0;
}

static const struct udevice_id easyaccess_power_ids[] = {
	{ .compatible = "evideo,easyaccess" },
	{ }
};

U_BOOT_DRIVER(easyaccess_power) = {
	.name		= "easyaccess_power",
	.id		= UCLASS_MISC,
	.of_match	= easyaccess_power_ids,
	.probe		= easyaccess_power_probe,
	.flags		= DM_FLAG_PROBE_AFTER_BIND,
};

#if IS_ENABLED(CONFIG_MISC_INIT_R)
/* 晚一点再拉一次：此时 pinctrl/PHY 都已初始化完，最接近 usb 扫描时刻 */
int misc_init_r(void)
{
	struct udevice *dev;

	if (uclass_get_device_by_name(UCLASS_MISC, "easyaccess", &dev)) {
		printf("easyaccess: device not found for late apply\n");
		return 0;
	}

	easyaccess_apply(dev, "(late)");

	return 0;
}
#endif

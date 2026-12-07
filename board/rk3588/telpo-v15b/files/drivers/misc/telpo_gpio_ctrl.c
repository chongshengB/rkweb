// SPDX-License-Identifier: GPL-2.0+
/*
 * telpo_gpio_ctrl.c - Telpo V15B board GPIO power/reset control
 *
 * 按原厂 DTB 的 telpo,gpio-ctrl 节点描述逐个子节点拉脚：
 *
 *	gpio-ctrl {
 *		compatible = "telpo,gpio-ctrl";
 *		pinctrl-names = "default";
 *		pinctrl-0 = <&...>;
 *
 *		usb201_hub_pwr { gpio = <&gpio1 RK_PA0 GPIO_ACTIVE_HIGH>; };
 *		usbeth_pwr     { gpios = <&gpio1 RK_PD2 GPIO_ACTIVE_HIGH>; };
 *		...
 *	};
 *
 * 每个子节点用 "gpio" 或 "gpios" 描述一路，驱动按 DT 声明的极性
 * 输出使能电平（dm_gpio_set_value(logical 1)）。与 X10 的 easyaccess
 * 驱动一样置 DM_FLAG_PROBE_AFTER_BIND，并在 misc_init_r() 再补一次，
 * 避免后续 PHY/pinctrl 初始化把电平改回去。
 */

#include <dm.h>
#include <dm/device.h>
#include <dm/ofnode.h>
#include <dm/pinctrl.h>
#include <asm/gpio.h>
#include <linux/delay.h>
#include <linux/string.h>
#include <asm/io.h>

#define TELPO_MAX_GPIOS 24

static struct gpio_desc telpo_gpio_desc[TELPO_MAX_GPIOS];
static const char *telpo_gpio_name[TELPO_MAX_GPIOS];
static int telpo_gpio_num;

static void telpo_gpio_set(struct gpio_desc *gpio, const char *name,
			   const char *tag)
{
	/*
	 * 与原厂 6.18 dts 的 gpio-leds default-state="on" 对齐：
	 * 统一输出逻辑 1。ACTIVE_HIGH 的脚变物理高，ACTIVE_LOW 的脚变物理低。
	 */
	dm_gpio_set_value(gpio, 1);
	printf("telpo-gpio%s: %s %s:%u -> %d\n", tag, name,
	       gpio->dev ? gpio->dev->name : "?", gpio->offset,
	       dm_gpio_get_value(gpio));
}


/*
 * 诊断用：把 GPIO1 的 IOMUX 与 GPIO 控制器状态打出来。
 * RK3588 GRF 0xfd5f0000，GPIO1A_IOMUX_L 在 0x20，每寄存器管 4 个 pin，
 * 每 pin 4 bit，0 表示 MUX 到 GPIO 功能。非 0 说明脚被别的外设占走，
 * 这种情况下 GPIO 寄存器怎么写都不会反映到引脚上。
 * GPIO1 控制器 0xfec20000：DR_L/DR_H 是输出数据，DDR_L/DDR_H 是方向。
 */
static void telpo_gpio_dump(void)
{
	void *b;
	int i;

	b = map_physmem(0xfd5f0000, 0x100, MAP_NOCACHE);
	if (!b) {
		printf("telpo-gpio-dump: grf map failed\n");
		return;
	}
	for (i = 0; i < 8; i++)
		printf("telpo-gpio-dump: grf[0x%02x] = 0x%08x\n",
		       0x20 + i * 4, readl(b + 0x20 + i * 4));
	unmap_physmem(b, MAP_NOCACHE);

	b = map_physmem(0xfec20000, 0x40, MAP_NOCACHE);
	if (!b)
		return;
	printf("telpo-gpio-dump: GPIO1 DR_L=0x%08x DR_H=0x%08x DDR_L=0x%08x DDR_H=0x%08x\n",
	       readl(b + 0x00), readl(b + 0x04),
	       readl(b + 0x08), readl(b + 0x0c));
	unmap_physmem(b, MAP_NOCACHE);
}

static void telpo_gpio_apply(struct udevice *dev, const char *tag)
{
	ofnode parent = dev_ofnode(dev);
	ofnode node;
	int i;

	if (tag && tag[0]) {
		/*
		 * late apply：gpio 在 probe 时已经申请并保存在静态表里，
		 * 这里不能再 request（会 -EBUSY），直接对已持有句柄翻电平。
		 */
		if (!telpo_gpio_num) {
			printf("telpo-gpio%s: no saved gpio\n", tag);
			return;
		}
		for (i = 0; i < telpo_gpio_num; i++)
			telpo_gpio_set(&telpo_gpio_desc[i], telpo_gpio_name[i],
				       tag);
		mdelay(20);
		return;
	}

	telpo_gpio_num = 0;
	ofnode_for_each_subnode(node, parent) {
		struct gpio_desc gpio;
		const char *name = ofnode_get_name(node);
		int ret;

		if (telpo_gpio_num >= TELPO_MAX_GPIOS)
			break;

		ret = gpio_request_by_name_nodev(node, "gpio", 0, &gpio,
						 GPIOD_IS_OUT);
		if (ret)
			ret = gpio_request_by_name_nodev(node, "gpios", 0, &gpio,
							 GPIOD_IS_OUT);
		if (ret) {
			printf("telpo-gpio%s: %s: request failed (%d)\n",
			       tag, name, ret);
			continue;
		}

		telpo_gpio_desc[telpo_gpio_num] = gpio;
		telpo_gpio_name[telpo_gpio_num] = name;
		telpo_gpio_set(&telpo_gpio_desc[telpo_gpio_num], name, tag);
		telpo_gpio_num++;
	}

	mdelay(20);
}

static int telpo_gpio_ctrl_probe(struct udevice *dev)
{
	int ret;

	/* device_probe() 会自动应用 pinctrl-0，这里显式补一次 */
	ret = pinctrl_select_state(dev, "default");
	if (ret && ret != -ENODEV)
		printf("telpo-gpio: pinctrl select failed (%d)\n", ret);

	telpo_gpio_apply(dev, "");

	return 0;
}

static const struct udevice_id telpo_gpio_ctrl_ids[] = {
	{ .compatible = "telpo,gpio-ctrl" },
	{ }
};

U_BOOT_DRIVER(telpo_gpio_ctrl) = {
	.name		= "telpo_gpio_ctrl",
	.id		= UCLASS_MISC,
	.of_match	= telpo_gpio_ctrl_ids,
	.probe		= telpo_gpio_ctrl_probe,
	.flags		= DM_FLAG_PROBE_AFTER_BIND,
};

#if IS_ENABLED(CONFIG_MISC_INIT_R)
int misc_init_r(void)
{
	struct udevice *dev;

	if (uclass_get_device_by_name(UCLASS_MISC, "gpio-ctrl", &dev)) {
		struct udevice *d = NULL;

		for (uclass_first_device(UCLASS_MISC, &d); d;
		     uclass_next_device(&d)) {
			if (device_get_uclass_id(d) == UCLASS_MISC &&
			    !strcmp(d->name, "gpio-ctrl")) {
				dev = d;
				break;
			}
		}
		if (!dev) {
			printf("telpo-gpio: device not found for late apply\n");
			return 0;
		}
	}

	telpo_gpio_apply(dev, "(late)");
	telpo_gpio_dump();

	return 0;
}
#endif

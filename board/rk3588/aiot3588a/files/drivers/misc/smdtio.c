// SPDX-License-Identifier: GPL-2.0+
/*
 * smdtio.c - AIOT3588A / rk3588-smdt board GPIO control (U-Boot port)
 *
 * 从内核 drivers/misc/smdtio.c 移植刷机所需的最小功能。内核版的
 * /dev/smdtio + ioctl + sysfs + mutex 在 U-Boot 里没有对应框架，这里只保留
 * 真正影响刷机的部分：在 probe 与 misc_init_r() 按 dts 把板级电源/LED 脚拉到
 * 设计电平（USB 供电、4G 电源、LED 等）。
 *
 * dts 节点（与内核 rk3588-aiot3588a.dts 一致）：
 *
 *	smdtio {
 *		compatible = "cai,gpio";
 *		blue_led-gpio = <&gpio4 RK_PA5 GPIO_ACTIVE_HIGH>;
 *		red_led-gpio  = <&pca9555 4 GPIO_ACTIVE_HIGH>;
 *		...
 *		gpio_names = "blue_led", "red_led", ...;
 *		gpio_input_output = "output", "output", ...;
 *		gpio_default_value = "low", "high", ...;
 *	};
 *
 * 每个名字对应一个 "<name>-gpio" 属性；方向/初值分别取 gpio_input_output /
 * gpio_default_value 的同下标字符串。GPIO_ACTIVE_LOW 由 gpio_desc 的极性标志
 * 交给 dm_gpio_set_value() 处理，所以这里传的是逻辑值（与内核版一致）。
 */

#include <dm.h>
#include <dm/device.h>
#include <dm/ofnode.h>
#include <asm/gpio.h>
#include <linux/delay.h>
#include <linux/string.h>

#define SMDTIO_MAX_GPIOS	32

struct smdtio_line {
	struct gpio_desc gpio;
	const char *name;
	bool output;
	int value;
};

static struct smdtio_line smdtio_lines[SMDTIO_MAX_GPIOS];
static int smdtio_num;

static void smdtio_apply(const char *tag)
{
	int i;

	if (!smdtio_num)
		return;

	for (i = 0; i < smdtio_num; i++) {
		struct smdtio_line *l = &smdtio_lines[i];

		if (!l->output)
			continue;
		/* late apply 时句柄已在静态表里，直接翻电平，不再 request */
		dm_gpio_set_value(&l->gpio, l->value);
	}

	mdelay(10);
}

static int smdtio_parse(struct udevice *dev)
{
	ofnode node = dev_ofnode(dev);
	int count, i, ret;

	count = ofnode_read_string_count(node, "gpio_names");
	if (count <= 0) {
		printf("smdtio: no gpio_names\n");
		return -EINVAL;
	}
	if (count > SMDTIO_MAX_GPIOS)
		count = SMDTIO_MAX_GPIOS;

	smdtio_num = 0;
	for (i = 0; i < count; i++) {
		const char *name = NULL, *io = NULL, *def = NULL;
		struct gpio_desc gpio;
		char prop[64];
		int flags = GPIOD_IS_OUT;
		int value = 0;

		ofnode_read_string_index(node, "gpio_names", i, &name);
		if (!name)
			continue;

		snprintf(prop, sizeof(prop), "%s-gpio", name);

		/* 方向：缺省输出；"input" 时改成输入 */
		if (!ofnode_read_string_index(node, "gpio_input_output", i, &io) &&
		    io && !strcmp(io, "input"))
			flags = GPIOD_IS_IN;

		/* 初值：缺省 low；"high" 时逻辑 1 */
		if (!ofnode_read_string_index(node, "gpio_default_value", i, &def) &&
		    def && !strcmp(def, "high"))
			value = 1;

		ret = gpio_request_by_name_nodev(node, prop, 0, &gpio, flags);
		if (ret) {
			printf("smdtio: %s request failed (%d)\n", prop, ret);
			continue;
		}

		smdtio_lines[smdtio_num].gpio = gpio;
		smdtio_lines[smdtio_num].name = name;
		smdtio_lines[smdtio_num].output = (flags & GPIOD_IS_OUT) != 0;
		smdtio_lines[smdtio_num].value = value;
		smdtio_num++;

		if (flags & GPIOD_IS_OUT)
			dm_gpio_set_value(&gpio, value);
	}

	mdelay(10);
	return smdtio_num ? 0 : -ENODEV;
}

static int smdtio_probe(struct udevice *dev)
{
	int ret;

	ret = smdtio_parse(dev);
	if (ret)
		printf("smdtio: parse failed (%d)\n", ret);
	else
		printf("smdtio: %d gpio line(s) ready\n", smdtio_num);

	return 0;
}

static const struct udevice_id smdtio_ids[] = {
	{ .compatible = "cai,gpio" },
	{ }
};

U_BOOT_DRIVER(smdtio) = {
	.name		= "smdtio",
	.id		= UCLASS_MISC,
	.of_match	= smdtio_ids,
	.probe		= smdtio_probe,
	.flags		= DM_FLAG_PROBE_AFTER_BIND,
};

#if IS_ENABLED(CONFIG_MISC_INIT_R)
int misc_init_r(void)
{
	/* 某些 PHY/pinctrl 初始化会把电平改回去，刷机前再补一次 */
	smdtio_apply("(late)");
	return 0;
}
#endif

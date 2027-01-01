// SPDX-License-Identifier: GPL-2.0+
/*
 * DC-A588 (RK3588) board support for the U-Boot web flasher.
 *
 * The board keeps the stock Rockchip boot flow ("boot_android") and adds a
 * short interrupt window that drops into the built-in HTTP flasher.
 */

#include "rkweb.h"
#include <common.h>
#include <command.h>
#include <console.h>
#include <dm.h>
#include <dm/uclass.h>
#include <dm/ofnode.h>
#include <asm/gpio.h>
#include <power/regulator.h>
#include <env.h>
#include <part.h>
#include <stdio.h>
#include <stdio_dev.h>
#include <linux/delay.h>
#include <linux/string.h>
#include <usb.h>
#include <button.h>
#include <dwc3-uboot.h>
#include <rockusb.h>
#include <asm/io.h>
#include <linux/usb/phy.h>
#include <linux/usb/phy-rockchip-usbdp.h>
#include <linux/input.h>

DECLARE_GLOBAL_DATA_PTR;

#define RKDEV_WAIT_MS		3000
#define RKDEV_PWRKEY_HOLD_MS	2000
#define RKDEV_MENU_CONFIRM_MS	1000	/* 菜单里按住这么久算确认 */
#define RKDEV_BOOT_PART		"misc"
#define RKDEV_BCB_CMD_RECOVERY	"boot-recovery"
#define RKDEV_BCB_CMD_NORMAL	""
#define RKDEV_BCB_CMD_LOADER	"bootloader"
#define RKDEV_BCB_CMD_LOADER_ALT	"loader"

#ifdef CONFIG_USB_DWC3
/* RK3576：OTG 口 dwc3@23000000，U-Boot 里 rockusb 只走 USB2 高速 */
#if IS_ENABLED(CONFIG_ROCKCHIP_RK3576)
#define CRU_BASE		0x27800000
#define U3PHY_BASE		0

static struct dwc3_device dwc3_device_data = {
	.maximum_speed = USB_SPEED_HIGH,
	.base = 0x23000000,
	.dr_mode = USB_DR_MODE_PERIPHERAL,
	.hsphy_mode = USBPHY_INTERFACE_MODE_UTMIW,
	.index = 0,
	.dis_u2_susphy_quirk = 1,
	.dis_u1u2_quirk = 1,
};
#else
#define CRU_BASE		0xfd7c0000
#define CRU_SOFTRST_CON42	0x0aa8
#define U3PHY_BASE		0xfed80000

static struct dwc3_device dwc3_device_data = {
	.maximum_speed = USB_SPEED_SUPER,
	.base = 0xfc000000,
	.dr_mode = USB_DR_MODE_PERIPHERAL,
	.hsphy_mode = USBPHY_INTERFACE_MODE_UTMIW,
	.index = 0,
	.dis_u2_susphy_quirk = 1,
	.dis_u1u2_quirk = 1,
};
#endif

#if defined(CONFIG_CMD_ROCKUSB)
int rkusb_dev_bind_to_udc_data(struct udevice *dev)
{
	if (IS_ERR_OR_NULL(dev))
		return -EINVAL;

	dwc3_device_data.dev = dev;

	return 0;
}

bool rkusb_usb3_capable(void)
{
	/* RK3576 OTG 只跑 USB2 高速 */
	return !IS_ENABLED(CONFIG_ROCKCHIP_RK3576);
}
#endif

#if !IS_ENABLED(CONFIG_ROCKCHIP_RK3576)
static void usb_reset_otg_controller(void)
{
	writel(0x00100010, CRU_BASE + CRU_SOFTRST_CON42);
	mdelay(1);
	writel(0x00100000, CRU_BASE + CRU_SOFTRST_CON42);
	mdelay(1);
}
#endif

int board_usb_init(int index, enum usb_init_type init)
{
	u32 ret = 0;

	if (U3PHY_BASE) {
		usb_reset_otg_controller();

		ret = rockchip_u3phy_uboot_init(U3PHY_BASE);
		if (ret) {
			rkusb_force_to_usb2(true);
			dwc3_device_data.maximum_speed = USB_SPEED_HIGH;
		}
	}

	return dwc3_uboot_init(&dwc3_device_data);
}

int board_usb_cleanup(int index, enum usb_init_type init)
{
	dwc3_uboot_exit(index);
	return 0;
}
#endif /* CONFIG_USB_DWC3 */

/* ------------------------------------------------------------------ */
/* Android bootloader control block (BCB) in the misc partition        */
/* ------------------------------------------------------------------ */

struct rkdev_bcb {
	char command[32];
	char status[32];
	char recovery[768];
	char stage[32];
	char reserved[1184];
};

static int rkdev_bcb_write(const char *command)
{
	struct blk_desc *dev_desc;
	struct disk_partition info;
	struct rkdev_bcb *bcb;
	int ret;

	dev_desc = blk_get_dev("mmc", 0);
	if (!dev_desc)
		return -ENODEV;
	if (part_get_info_by_name_strict(dev_desc, RKDEV_BOOT_PART, &info) < 0)
		return -ENOENT;

	bcb = malloc(sizeof(*bcb));
	if (!bcb)
		return -ENOMEM;
	memset(bcb, 0, sizeof(*bcb));
	strlcpy(bcb->command, command, sizeof(bcb->command));

	ret = blk_dwrite(dev_desc, info.start, 4, bcb);
	free(bcb);

	return ret == 4 ? 0 : -EIO;
}

/* 读出 misc 分区里的 command，失败时把 out 置空 */
static int rkdev_bcb_read(char *cmd, size_t n)
{
	struct blk_desc *dev_desc;
	struct disk_partition info;
	struct rkdev_bcb *bcb;
	int ret;

	if (!cmd || n < 1)
		return -EINVAL;
	cmd[0] = 0;

	dev_desc = blk_get_dev("mmc", 0);
	if (!dev_desc)
		return -ENODEV;
	if (part_get_info_by_name_strict(dev_desc, RKDEV_BOOT_PART, &info) < 0)
		return -ENOENT;

	bcb = malloc(sizeof(*bcb));
	if (!bcb)
		return -ENOMEM;
	ret = blk_dread(dev_desc, info.start, 4, bcb);
	if (ret != 4) {
		free(bcb);
		return -EIO;
	}
	bcb->command[sizeof(bcb->command) - 1] = 0;
	strlcpy(cmd, bcb->command, n);
	free(bcb);

	return 0;
}

/* 设置项：从系统里 reboot loader 时是否由 rkweb 接管，默认打开 */
static bool rkdev_reboot_loader_on(void)
{
	const char *v = env_get("rkweb_reboot_loader");

	return !v || *v != '0';
}

/*
 * reboot loader 走的是 boot mode 寄存器（不是 misc 的 BCB）：系统重启时
 * 把寄存器写成 BOOT_LOADER，U-Boot 的 setup_boot_mode() 认出来就直接
 * run_command("download") 进 rockusb，根本轮不到 bootcmd 里的 rkdevboot。
 * 所以在 setup_boot_mode() 那个分支上挂这个钩子，开关打开就把这单接过来，
 * 让流程继续往下走，由 rkdevboot 进网页刷机。
 */
int rkdev_loader_grab(void)
{
	if (!rkdev_reboot_loader_on())
		return 0;

	printf("rkweb: reboot loader request taken over -> web flasher\n");
	env_set("rkweb_force_web", "1");

	return 1;
}

/* ------------------------------------------------------------------ */
/* boot menu                                                           */
/* ------------------------------------------------------------------ */

#define RKDEV_KEY_NONE		0
#define RKDEV_KEY_WEB		1
#define RKDEV_KEY_RECOVERY	2

/* 设置项：电源键长按进网页刷机，默认打开，rkweb_pwrkey=0 关掉 */
static bool rkdev_pwrkey_on(void)
{
	const char *v = env_get("rkweb_pwrkey");

	return !v || *v != '0';
}

#ifdef CONFIG_BUTTON
/*
 * 电源键的引脚状态：1 按下 / 0 松开 / -1 这块板没有 gpio-keys 的 power 节点。
 *
 * 不能用 button_is_on(KEY_POWER) 顶替：板上 loader 键（adc-keys）的按键码
 * 也是 116，分不出按的是哪一颗，而两颗键的行为不一样 —— loader 键按一下
 * 就走（web / rockusb / maskrom 由 rkweb_key_mode 定），电源键要按满
 * RKDEV_PWRKEY_HOLD_MS 才算数。dt 里电源键是 ACTIVE_LOW，极性由
 * gpio_request_by_name() 按节点里 gpio flag 解出来。
 */
static int rkdev_pwrkey_state(void)
{
	static struct gpio_desc desc;
	static bool probed;
	ofnode node;

	if (!probed) {
		probed = true;
		node = ofnode_path("/gpio-keys/power");
		if (!ofnode_valid(node) ||
		    gpio_request_by_name_nodev(node, "gpios", 0, &desc,
						GPIOD_IS_IN))
			desc.dev = NULL;
	}

	if (!desc.dev)
		return -1;

	return dm_gpio_get_value(&desc) > 0 ? 1 : 0;
}

/* 启动项菜单，定义在 rkdev_boot_class() 之后 */
static int rkdev_boot_menu(void);

/* loader 键按下：按 rkweb_key_mode 决定去 web / rockusb / maskrom / 菜单 */
static int rkdev_loader_key(void)
{
	const char *km = env_get("rkweb_key_mode");

	printf("rkweb: loader key pressed (mode=%s)\n", km ? km : "web");

	/* rkweb_key_mode=menu：短按也直接进启动项菜单 */
	if (km && !strcmp(km, "menu")) {
		printf("rkweb: -> boot menu\n");
		return rkdev_boot_menu();
	}
	if (km && !strcmp(km, "rom")) {
		printf("rkweb: -> bootrom (maskrom) download\n");
		run_command("rbrom", 0);
	}
#ifdef CONFIG_CMD_ROCKUSB
	if (km && !strcmp(km, "loader")) {
		printf("rkweb: -> rockusb loader mode\n");
		run_command("rockusb 0 mmc 0", 0);
	}
#endif
	return RKDEV_KEY_WEB;
}
#endif /* CONFIG_BUTTON */

#ifdef CONFIG_USB_KEYBOARD
/* 从 USB 键盘队列里取一个字节，最多等 ms 毫秒，超时返回 -1 */
static int rkdev_kbd_getc(struct stdio_dev *dev, int ms)
{
	ulong start = get_timer(0);

	while (get_timer(start) < ms) {
		if (dev->tstc(dev))
			return dev->getc(dev);
		udelay(2000);
	}

	return -1;
}
#endif

static int rkdev_poll_key(void)
{
	const char *want = env_get("rkweb_boot");
	struct stdio_dev *ksdev = NULL;
	ulong start;
	int c;
	bool __maybe_unused holding = false;
	ulong __maybe_unused hold_since = 0;

	/* 设置页里选了「重启后进网页刷机」：不等 3 秒，直接进去 */
	if (want && !strcmp(want, "web")) {
		printf("rkweb: rkweb_boot=web（电源页「重启到网页刷机」），直接进网页刷机\n");
		/* 一次性：进来就清掉，下次重启照常启动 Android */
		env_set("rkweb_boot", "android");
		env_save();
		return RKDEV_KEY_WEB;
	}

#ifdef CONFIG_BUTTON
	/* adc-keys 节点在 telpo dts 里，把 button 设备先 probe 出来 */
	uclass_probe_all(UCLASS_BUTTON);
#endif

#ifdef CONFIG_USB_KEYBOARD
	/*
	 * 先把键盘枚举出来，再开始等键。usb_kbd 只有注册成 stdio 之后
	 * tstc() 才读得到，如果放在等键窗口里枚举，前面的按键全白按。
	 * 默认做一次，可用 rkweb_usbkb=0 关掉，省 1～2 秒开机时间。
	 */
	{
		const char *uk = env_get("rkweb_usbkb");

		if (!uk || *uk != '0') {
			bool kbd;

			printf("rkweb: 正在扫描输入设备...\n");
			run_command("usb start", 0);
			ksdev = stdio_get_by_name("usbkbd");
			kbd = (ksdev != NULL);
			printf("rkweb: USB 键盘 %s\n",
			       kbd ? "已就绪" : "未检测到");

			/*
			 * 大屏走 U-Boot 的 8x16 ASCII 点阵，没有中文字库，
			 * 所以屏上是英文；串口那份保留中文。
			 */
			rkweb_fb_init();
			if (kbd)
				rkweb_fb_show("USB KEYBOARD READY",
					      "Tap any key, or hold POWER 2s,",
					      "to enter the web flasher",
					      "");
			else
				rkweb_fb_show("NO USB KEYBOARD FOUND",
					      "Plug a USB keyboard and power cycle,",
					      "or hold POWER 2s / tap serial key",
					      "");
		}
	}
#endif

	/* 枚举已经做完，等键窗口从现在开始 */
	printf("rkweb: any key, or hold POWER %d ms -> web flasher (%d ms)\n",
	       RKDEV_PWRKEY_HOLD_MS, RKDEV_WAIT_MS);
	start = get_timer(0);

	/*
	 * 电源键按着的时候不结束窗口：3 秒到点时要是还差几百毫秒没按满，
	 * 就这么被踢出去体验太差。
	 */
	while (holding || get_timer(start) < RKDEV_WAIT_MS) {
#ifdef CONFIG_BUTTON
		int pwr = rkdev_pwrkey_state();

		if (pwr == 1 && rkdev_pwrkey_on()) {
			ulong now = get_timer(0);

			if (!holding) {
				holding = true;
				hold_since = now;
				printf("rkweb: power key down, hold %d ms to enter web flasher\n",
				       RKDEV_PWRKEY_HOLD_MS);
			}
			if (now - hold_since >= RKDEV_PWRKEY_HOLD_MS) {
				printf("rkweb: power key held %d ms -> web flasher\n",
				       RKDEV_PWRKEY_HOLD_MS);
				return RKDEV_KEY_WEB;
			}
		} else {
			if (holding) {
				printf("rkweb: power key released before %d ms, ignored\n",
				       RKDEV_PWRKEY_HOLD_MS);
				holding = false;
			}
			/*
			 * 板上的 volume-up 在 dts 里被改成 KEY_POWER(116)，
			 * 避开 rockusb_download() 对 KEY_VOLUMEUP 的抢占。
			 * 行为完全由 rkweb_key_mode 决定，长按没有额外含义。
			 */
			if (button_is_on(KEY_POWER))
				return rkdev_loader_key();
		}
#endif
		/*
		 * usb_kbd 虽然注册进 stdio，但只有 assign 到 stdin 的设备才
		 * 会被 tstc() 遍历；stdin 是 serial 时它永远轮不到。这里直接
		 * 调它自己的 tstc/getc。
		 */
		if (ksdev && ksdev->tstc(ksdev)) {
			int k = rkdev_kbd_getc(ksdev, 5);

			/*
			 * 功能键在 usb_kbd 里是 ESC 序列：F12 = ESC [ 2 4 ~
			 * F12 进启动项菜单，其余按键照旧直接进网页刷机。
			 */
			if (k == 0x1b) {
				int b1 = rkdev_kbd_getc(ksdev, 40);
				int b2 = rkdev_kbd_getc(ksdev, 40);
				int b3 = rkdev_kbd_getc(ksdev, 40);

				if (b1 == '[' && b2 == '2' && b3 == '4') {
#ifdef CONFIG_BUTTON
					/* 吃掉序列结尾的 '~' */
					rkdev_kbd_getc(ksdev, 40);
					printf("rkweb: usb keyboard F12 -> boot menu\n");
					return rkdev_boot_menu();
#endif
				}
			}
			printf("rkweb: usb keyboard key -> web flasher\n");
			return RKDEV_KEY_WEB;
		}
		if (!tstc()) {
			udelay(20000);
			continue;
		}
		c = getchar();
		return RKDEV_KEY_WEB;
	}

	/* 没按键：把"正在扫描"的提示换掉，别让人以为还卡在这里 */
	rkweb_fb_show("BOOTING",
		      "No key pressed, continue boot ...", "", "");

	return RKDEV_KEY_NONE;
}


/* 设置项：所有引导都失败时是否回到 web 刷机界面，默认打开 */
static bool rkweb_boot_fallback(void)
{
	const char *v = env_get("rkweb_boot_fallback");

	return !v || *v != '0';
}

/*
 * 设置项：交棒给内核时要不要把显示关掉。
 * 默认不关 —— 走原厂 logo 无缝衔接，显示保持点亮交给内核认领。
 * rkweb_display_handoff=0 时退回老做法（交棒前关 VOP2 + HDMI PHY）。
 */
static bool rkweb_display_handoff_off(void)
{
	const char *v = env_get("rkweb_display_handoff");

	return v && *v == '0';
}

bool rkand_has_android(struct blk_desc *desc);

/* ------------------------------------------------------------------ */
/* boot order                                                          */
/*                                                                     */
/* 顺序表存在 env rkweb_order 里，逗号分隔，元素是接口类名（mmc / usb / */
/* nvme / scsi）或具体设备（mmc1、usb0）。按表逐个尝试，命中就启动，      */
/* 试不通再看下一个，全都不行才走兜底（web 刷机 或 命令行）。            */
/* ------------------------------------------------------------------ */

struct rkdev_cls {
	const char *name;
	enum uclass_id cls;
	const char *probe;
};

static const struct rkdev_cls rkdev_cls_tab[] = {
	{ "mmc",  UCLASS_MMC,  NULL },
	{ "usb",  UCLASS_USB,  "usb start" },
	{ "nvme", UCLASS_NVME, "pci enum; nvme scan" },
	{ "scsi", UCLASS_SCSI, "scsi scan" },
};

const char *const rkdev_boot_classes[] = { "mmc", "usb", "nvme", "scsi" };
const int rkdev_boot_nclasses = ARRAY_SIZE(rkdev_boot_classes);

/* "mmc" 命中整类，"mmc1" / "usb0" 只命中那一个设备 */
static const struct rkdev_cls *rkdev_cls_find(const char *tok)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(rkdev_cls_tab); i++) {
		const struct rkdev_cls *c = &rkdev_cls_tab[i];
		size_t n = strlen(c->name);

		if (strncmp(tok, c->name, n))
			continue;
		if (!tok[n] || (tok[n + 1] == 0 && tok[n] >= '0' && tok[n] <= '9'))
			return c;
	}
	return NULL;
}

/*
 * 从一个块设备启动：安卓盘走 rkandroid（含 BCB 与 TEE/AVB 处理），
 * 其它盘先让镜像自带的 boot.scr / extlinux 跑，eMMC 上再兜底内置加载器。
 */
static void rkdev_boot_dev(struct blk_desc *desc, const char *id)
{
	bool mmc0 = (desc->uclass_id == UCLASS_MMC && desc->devnum == 0);
	char cmd[48];

	/*
	 * 默认交棒策略：显示保持点亮，交给内核自己认领。
	 *
	 * board_fdt_fixup() -> rockchip_display_fixup() 会把 logo,offset /
	 * logo,width / logo,height / video,* 写进内核 DTB，并把 U-Boot 的
	 * framebuffer 登记成 drm-logo 预留区；内核 rockchip_drm_logo 认领后
	 * 用 vop2 loader_protect 保住当前时序，不做二次 modeset。
	 *
	 * 想退回"交棒前把 VOP2 / HDMI PHY 全关掉"的老做法：rkweb_display_handoff=0
	 */
	if (rkweb_display_handoff_off())
		rkweb_fb_off();

	if (mmc0 && rkand_disk_is_android()) {
		rkdev_bcb_write(RKDEV_BCB_CMD_NORMAL);
		printf("rkweb: booting Android from %s\n", id);
		run_command("rkandroid autoboot", 0);
		printf("rkweb: Android boot on %s returned\n", id);
		rkweb_fb_init();
		rkweb_fb_show("BOOT FAILED", "Android did not start", id, "");
		return;
	}

	printf("rkweb: scanning %s for Linux boot files\n", id);
	snprintf(cmd, sizeof(cmd), "bootflow scan -bG %s", id);
	run_command(cmd, 0);
	printf("rkweb: %s bootflow returned\n", id);

	if (mmc0) {
		puts("rkweb: bootflow 没起来，改用内置加载器\n");
		if (!rkand_boot_linux()) {
			puts("rkweb: 内核已接管（不应返回）\n");
			for (;;)
				mdelay(1000);
		}
		puts("rkweb: 内置加载器也没起来\n");
	}

	/* 走到这里说明没起来，把大屏重新点起来好让人看见 */
	rkweb_fb_init();
	rkweb_fb_show("BOOT FAILED", "nothing bootable", id, "");
}

/* 按类枚举 blk 设备；want 非空时只试那一个 devnum 对应的 id */
static void rkdev_boot_class(const struct rkdev_cls *c, const char *want)
{
	struct udevice *dev;

	if (c->probe)
		run_command(c->probe, 0);

	uclass_first_device(UCLASS_BLK, &dev);
	while (dev) {
		struct blk_desc *desc = dev_get_uclass_plat(dev);

		if (desc && desc->uclass_id == c->cls && desc->lba &&
		    !desc->hwpart) {
			char id[RKWEB_ID_LEN];

			snprintf(id, sizeof(id), "%s%d", c->name, desc->devnum);
			if (!want || !strcmp(id, want))
				rkdev_boot_dev(desc, id);
		}
		uclass_next_device(&dev);
	}
}

static void rkdev_boot_flow(void)
{
	const char *env = env_get("rkweb_order");
	char list[64], *tok, *p;

	snprintf(list, sizeof(list), "%s",
		 (env && *env) ? env : "mmc,usb,nvme,scsi");
	printf("rkweb: boot order %s\n", list);

	for (tok = list; tok && *tok; tok = p) {
		const struct rkdev_cls *c;

		p = strchr(tok, ',');
		if (p)
			*p++ = 0;
		else
			p = tok + strlen(tok);

		c = rkdev_cls_find(tok);
		if (!c) {
			printf("rkweb: 启动顺序里的 \"%s\" 不认识，跳过\n", tok);
			continue;
		}
		rkdev_boot_class(c, strlen(tok) > strlen(c->name) ? tok : NULL);
	}
}

#ifdef CONFIG_BUTTON
/*
 * 等一次按键事件：0 = 短按（按下后松开），1 = 长按到确认阈值。
 * 用的是板上 loader 键，adc-keys 里按键码被改成 KEY_POWER 的那颗。
 */
static int rkdev_menu_wait_key(void)
{
	ulong start = 0;
	int down = 0;
#ifdef CONFIG_USB_KEYBOARD
	static struct stdio_dev *kbd;
#endif

	for (;;) {
#ifdef CONFIG_USB_KEYBOARD
		if (!kbd)
			kbd = stdio_get_by_name("usbkbd");
		if (kbd && kbd->tstc(kbd)) {
			int k = kbd->getc(kbd);

			/* 回车当确认，其它任何键当"下一个" */
			return (k == '\r' || k == '\n') ? 1 : 0;
		}
#endif
		if (button_is_on(KEY_POWER)) {
			if (!down) {
				down = 1;
				start = get_timer(0);
			} else if (get_timer(0) - start >= RKDEV_MENU_CONFIRM_MS) {
				/* 松手再返回，免得一键连发 */
				while (button_is_on(KEY_POWER))
					udelay(20000);
				return 1;
			}
		} else if (down) {
			return 0;
		}
		udelay(20000);
	}
}

/*
 * 启动项菜单：短按换下一项，长按确认。
 *
 * 选 Web flasher 直接返回 RKDEV_KEY_WEB；其余项和正常启动流程走同一条
 * rkdev_boot_class()，安卓盘照样过 BCB 和 TEE/AVB 处理。起不来才回到
 * 菜单，屏幕上会先闪一下 BOOT FAILED。
 */
static int rkdev_boot_menu(void)
{
	static const char *const items[] = {
		"TF card",
		"eMMC",
		"USB",
		"NVMe",
		"SATA",
		"Web flasher",
	};
	static const char *const ids[] = {
		"mmc1", "mmc0", "usb", "nvme", "scsi", NULL,
	};
	const int n = ARRAY_SIZE(items);
	int sel = 0;

	printf("rkweb: boot menu up, tap = next, hold %d ms = boot\n",
	       RKDEV_MENU_CONFIRM_MS);

	rkweb_fb_init();

	/* 进来时 loader 键还按着，先等它松开，否则第一轮就被当成确认 */
	while (button_is_on(KEY_POWER))
		udelay(20000);

	for (;;) {
		rkweb_fb_menu("BOOT MENU", items, n, sel,
			      "tap: next   hold 1s: boot");

		if (!rkdev_menu_wait_key()) {
			sel = (sel + 1) % n;
			printf("rkweb: boot menu -> %s\n", items[sel]);
			continue;
		}

		printf("rkweb: boot menu select %s\n", items[sel]);
		if (!ids[sel])
			return RKDEV_KEY_WEB;

		rkweb_fb_show("BOOTING", items[sel], "", "");
		{
			const struct rkdev_cls *c = rkdev_cls_find(ids[sel]);
			const char *want = ids[sel];

			if (c) {
				if (strlen(want) <= strlen(c->name))
					want = NULL;
				rkdev_boot_class(c, want);
			}
		}

		/* 走回来就是没起来 */
		rkweb_fb_show("BOOT FAILED", items[sel], "", "");
		mdelay(1500);
	}
}
#endif /* CONFIG_BUTTON */

/* 网页「直接启动」：只试指定的这一个目标，失败就退回刷机界面 */
void rkdev_boot_target(const char *id)
{
	const struct rkdev_cls *c = rkdev_cls_find(id);
	struct blk_desc *desc;
	int idx;

	if (!c) {
		printf("rkweb: boot target %s: 不认识的接口\n", id);
		return;
	}
	idx = rkweb_target_index(id);
	desc = rkweb_target_desc(idx);
	if (!desc) {
		printf("rkweb: boot target %s: 设备不在列表里\n", id);
		return;
	}
	printf("rkweb: boot %s on request\n", id);
	rkdev_boot_dev(desc, id);
}

/*
 * 网络魔术包指定启动项：和启动菜单选中后走同一条 rkdev_boot_class()，
 * 安卓盘照样过 BCB/TEE/AVB。成功不返回，失败才落回默认启动顺序。
 * id: mmc1=TF 卡, mmc0=eMMC, usb/nvme/scsi=对应接口。
 */
static void rkdev_boot_id(const char *id)
{
	const struct rkdev_cls *c = rkdev_cls_find(id);
	const char *want = id;

	if (!c) {
		printf("rkweb: magic boot: unknown target '%s'\n", id);
		return;
	}
	if (strlen(want) <= strlen(c->name))
		want = NULL;
	rkdev_boot_class(c, want);
}

static const char *rkdev_boot_label(const char *id)
{
	if (!strcmp(id, "mmc1"))
		return "TF card";
	if (!strcmp(id, "mmc0"))
		return "eMMC";
	if (!strcmp(id, "usb"))
		return "USB";
	if (!strcmp(id, "nvme"))
		return "NVMe";
	if (!strcmp(id, "scsi"))
		return "SATA";
	return id;
}

/* 设置页：开机直接进网页刷机 */
static bool rkdev_auto_web(void)
{
	const char *v = env_get("rkweb_auto");

	/*
	 * 只有显式 rkweb_auto=1 才直接进网页刷机；
	 * env 掉失 / 全新板默认走启动流程，系统起不来会 fallback 回刷机页。
	 */
	return v && *v == '1';
}

/*
 * 开机网络魔术包：默认开启，rkweb_netboot=0 关闭。
 * 监听时长由 rkweb_netwait 控制（毫秒，默认 8000，夹在 1~30s）。
 */
static bool rkdev_netboot_on(void)
{
	const char *v = env_get("rkweb_netboot");

	return !v || *v != '0';
}

static ulong rkdev_netwait_ms(void)
{
	const char *v = env_get("rkweb_netwait");
	ulong ms = 8000;

	if (v && *v)
		ms = simple_strtoul(v, NULL, 10);
	if (ms < 1000)
		ms = 1000;
	if (ms > 30000)
		ms = 30000;
	return ms;
}

static int do_rkdevboot(struct cmd_tbl *cmdtp, int flag, int argc,
			char *const argv[])
{
	int key;
	char bcb[40];

	/*
	 * 系统里执行 reboot loader 会往 misc 的 BCB 写 "bootloader"。
	 * 开关打开就把这单接过来，清掉 BCB 再进网页刷机，免得系统那边
	 * 下一轮又看到这条命令；开关关着就原样交给系统自己的逻辑。
	 */
	if (env_get("rkweb_force_web")) {
		printf("rkweb: boot mode register said loader, going to web flasher\n");
		env_set("rkweb_force_web", NULL);
		key = RKDEV_KEY_WEB;
	} else if (rkdev_reboot_loader_on() &&
	    rkdev_bcb_read(bcb, sizeof(bcb)) == 0 &&
	    (!strcmp(bcb, RKDEV_BCB_CMD_LOADER) ||
	     !strcmp(bcb, RKDEV_BCB_CMD_LOADER_ALT))) {
		printf("rkweb: BCB '%s' -> web flasher\n", bcb);
		rkdev_bcb_write(RKDEV_BCB_CMD_NORMAL);
		key = RKDEV_KEY_WEB;
	} else if (rkdev_auto_web()) {
		printf("rkweb: rkweb_auto=1，开机直接进网页刷机\n");
		key = RKDEV_KEY_WEB;
	} else {
		key = rkdev_poll_key();
	}

	/*
	 * 按键窗口没触发时，再加载网口听一会儿网络魔术广播：
	 * Windows 端发 UDP 广播 RKWEB1 到 7777，收到就进网页刷机。
	 * 没收到就照常走启动顺序，不影响正常开机。
	 */
	if (key != RKDEV_KEY_WEB && rkdev_netboot_on()) {
		ulong wait = rkdev_netwait_ms();
		const char *mcmd;

		printf("rkweb: network magic listen %lu ms (UDP 7777)\n", wait);
		rkweb_fb_init();
		rkweb_fb_show("NETWORK BOOT",
			      "Waiting for magic broadcast ...",
			      "Send RKWEB2:<cmd> to UDP 7777",
			      "Boot normally after timeout");
		if (rkweb_magic_listen(wait)) {
			mcmd = rkweb_magic_command();
			if (mcmd && !strcmp(mcmd, "web")) {
				key = RKDEV_KEY_WEB;
				rkweb_fb_show("MAGIC PACKET",
					      "Entering web flasher ...",
					      "", "");
			} else if (mcmd) {
				printf("rkweb: magic boot -> %s\n", mcmd);
				rkweb_fb_show("MAGIC BOOT",
					      rkdev_boot_label(mcmd),
					      "Booting from selected device ...",
					      "");
				rkdev_boot_id(mcmd);
				/* 没起来才会走到这：提示后落回默认启动顺序 */
				rkweb_fb_show("BOOT FAILED",
					      rkdev_boot_label(mcmd),
					      "Fallback to boot order ...",
					      "");
				mdelay(1500);
			} else {
				key = RKDEV_KEY_WEB;
			}
		} else {
			rkweb_fb_show("BOOTING",
				      "No magic packet, continue boot ...",
				      "", "");
		}
	}

	if (key == RKDEV_KEY_WEB) {
		printf("rkweb: entering web flasher\n");
		run_command("rkweb", 0);
		printf("rkweb: leaving web flasher\n");
	}

	/* 按 env rkweb_order 的顺序逐个试，成功就交棒，不返回 */
	rkdev_boot_flow();
	puts("rkweb: no bootable system on any device in the boot order\n");

	if (!rkweb_boot_fallback())
		return CMD_RET_FAILURE;

	/*
	 * Android 和 Linux 都没起来：回到 web 刷机服务，直到用户断电或刷完重启。
	 * rkweb 命令退出后再进一次，避免直接掉到命令行提示符。
	 */
	for (;;) {
		printf("rkweb: all boot paths failed, entering web flasher\n");
		run_command("rkweb", 0);
		printf("rkweb: web flasher exited, restarting it\n");
		mdelay(500);
	}
}

U_BOOT_CMD(rkdevboot, 1, 0, do_rkdevboot,
	   "boot eMMC Android (rkandroid) or Linux, any key for web flasher",
	   "\n"
	   "    waits 3s: any key, or holding the power key 2s, enters 'rkweb'\n"
	   "    otherwise boots eMMC using Android partitions or Linux boot files\n");

/* ------------------------------------------------------------------ */
/* USB VBUS (5V rails switched by GPIO1_A4 / GPIO1_A1)                */
/* ------------------------------------------------------------------ */
/*
 * The three USB rails are bound as regulator-fixed in the DTS, but U-Boot
 * may fail to bind them ("regulator-name has nonunique value"), and the
 * inno-usb2 phy then gets no vbus supply, so the ports stay unpowered and
 * no USB stick is ever enumerated. Drive them here explicitly; this runs
 * after all DM scanning, so both the regulator and the raw GPIO path work.
 */
static void rkweb_usb_vbus_on(const char *path)
{
	struct udevice *dev;
	struct gpio_desc gpio;
	ofnode node;
	int ret;

	node = ofnode_path(path);
	if (!ofnode_valid(node))
		return;		/* 别的板子没有这一路，静默跳过 */

	if (!uclass_get_device_by_ofnode(UCLASS_REGULATOR, node, &dev))
		printf("rkweb: usb vbus %s: regulator enable ret %d\n", path,
		       regulator_set_enable(dev, true));

	/*
	 * 不管 regulator 那一步结果如何，都把 GPIO 直接再拉一遍：
	 * regulator-fixed 认为 always-on 已经使能时不会重写引脚，
	 * 而引脚如果没被 mux 成 GPIO，量出来就是没有 5V。
	 */

	ret = gpio_request_by_name_nodev(node, "gpio", 0, &gpio,
					 GPIOD_IS_OUT | GPIOD_IS_OUT_ACTIVE);
	if (ret) {
		printf("rkweb: usb vbus %s: gpio request ret %d\n", path, ret);
		return;
	}

	dm_gpio_set_value(&gpio, 1);
	printf("rkweb: usb vbus %s: gpio%d -> %d\n", path,
	       gpio.offset, dm_gpio_get_value(&gpio));
}

static const char *const rkweb_vbus_paths[] = {
	"/vcc5v0-usb30",	/* DC-A588: USB3 OTG 口 */
	"/vcc5v0-usb30-host",	/* DC-A588: USB3 host 口 */
	"/vcc5v0-host",		/* Toybrick X10: 所有 USB host 口 */
	"/vbus5v0-typec",	/* Toybrick X10: Type-C 口 */
};

void rkweb_usb_vbus_refresh(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(rkweb_vbus_paths); i++)
		rkweb_usb_vbus_on(rkweb_vbus_paths[i]);
}

/*
 * CONFIG_USB_KEYBOARD 会把默认 preboot 定成 "usb start"（boot/Kconfig 里
 * default "usb start" if USB_KEYBOARD），于是 autoboot 之前就会先枚举一遍
 * USB —— 这一遍和 rkweb 的「开机需要外接键盘」无关，开关设在
 * rkweb_usbkb 上管不到它，表现就是关掉选项后进 rkweb 前还在扫 usb。
 * 这里按设置把 preboot 对齐：关键盘就不预扫，开键盘才保留。
 */
static void rkweb_preboot_tune(void)
{
	const char *uk = env_get("rkweb_usbkb");
	const char *pb = env_get("preboot");
	bool off = (uk && *uk == '0');

	if (!pb)
		pb = "";

	if (off && !strcmp(pb, "usb start")) {
		env_set("preboot", "");
		printf("rkweb: usbkb=0，preboot 去掉 usb start，进 rkweb 前不枚举 USB\n");
	} else if (!off && !*pb) {
		env_set("preboot", "usb start");
		printf("rkweb: usbkb=1，preboot 补回 usb start\n");
	}
}

int rk_board_late_init(void)
{
	rkweb_usb_vbus_refresh();
	rkweb_preboot_tune();
	return 0;
}

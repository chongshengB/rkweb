// SPDX-License-Identifier: GPL-2.0+
/*
 * rkweb - 刷机界面的大屏提示（HDMI / eDP / DSI 上的 UCLASS_VIDEO 设备）。
 *
 * 只做三件事：点亮显示、清屏、用内置 8x16 点阵字放大画几行状态文字。
 * 不做字符集转换，所以文字是 ASCII：中文点阵这里没有，扫盘/IP 这类状态用
 * 英文反而更稳。
 */

#include <common.h>
#include <dm.h>
#include <dm/uclass.h>
#include <video.h>
#include <video_font_data.h>
#include <video_font_8x16.h>
#include <linux/string.h>

#include <video_rockchip.h>
#include "rkweb.h"

#define FB_FONT_W	8
#define FB_FONT_H	16

#define FB_BG		0x0010141a
#define FB_TITLE	0x004c9aff
#define FB_TEXT		0x00f2f5f8
#define FB_SUB		0x0090a4b8
#define FB_SEL		0x002a4a72

static struct udevice *fb_dev;
static struct video_priv *fb;
static int fb_bpp;

static bool fb_ok(void)
{
	if (!fb_dev || !fb || !fb->fb || !fb_bpp)
		return false;
	/* display_init 失败时 vidconsole 会把 xsize/ysize 留成 U16_MAX，
	 * 直接按它写像素会踩到 0xf0000000 附近的数据中止。
	 */
	if (fb->xsize < 320 || fb->xsize > 8192 ||
	    fb->ysize < 200 || fb->ysize > 8192)
		return false;

	return true;
}

static void fb_px(int x, int y, u32 c)
{
	u8 *p;

	if (x < 0 || y < 0 || x >= fb->xsize || y >= fb->ysize)
		return;
	p = (u8 *)fb->fb + (u32)y * fb->line_length + (u32)x * fb_bpp;
	switch (fb_bpp) {
	case 4:
		*(u32 *)p = c;
		break;
	case 3:
		p[0] = c;
		p[1] = c >> 8;
		p[2] = c >> 16;
		break;
	case 2:
		*(u16 *)p = ((c >> 8) & 0xf800) | ((c >> 5) & 0x07e0) |
			    ((c >> 3) & 0x001f);
		break;
	}
}

static void fb_rect(int x, int y, int w, int h, u32 c)
{
	int i, j;

	for (j = 0; j < h; j++)
		for (i = 0; i < w; i++)
			fb_px(x + i, y + j, c);
}

static int fb_text_w(const char *s, int scale)
{
	return (int)strlen(s) * FB_FONT_W * scale;
}

/* 8x16 点阵一个字放大 scale 倍画出来 */
static void fb_text(const char *s, int x, int y, int scale, u32 c)
{
	for (; s && *s; s++, x += FB_FONT_W * scale) {
		const u8 *glyph = &video_fontdata_8x16[(u8)*s * FB_FONT_H];
		int row, bit;

		for (row = 0; row < FB_FONT_H; row++) {
			u8 bits = glyph[row];

			for (bit = 0; bit < FB_FONT_W; bit++) {
				if (!(bits & (0x80 >> bit)))
					continue;
				fb_rect(x + bit * scale, y + row * scale,
					scale, scale, c);
			}
		}
	}
}

/* 一行文字：按可用宽度自动挑放大倍数，水平居中 */
static void fb_line(const char *s, int y, int max_scale, u32 c)
{
	int scale, w;

	if (!s || !*s || !fb_ok())
		return;
	if (y + FB_FONT_H > fb->ysize)
		return;

	scale = max_scale;
	w = fb_text_w(s, scale);
	while (scale > 1 && w > fb->xsize - 64) {
		scale--;
		w = fb_text_w(s, scale);
	}
	fb_text(s, (fb->xsize - w) / 2, y, scale, c);
}

/*
 * 启动项菜单：标题 + 若干条目，选中项加高亮条和 ">" 前缀。
 * 只支持 ASCII，U-Boot 这边没有中文字库。
 */
void rkweb_fb_menu(const char *title, const char *const *items, int n,
		   int sel, const char *hint)
{
	int h, top, step, i, scale, w, x;

	if (!fb_ok())
		return;

	fb_rect(0, 0, fb->xsize, fb->ysize, FB_BG);

	h = fb->ysize;
	fb_line(title, h * 10 / 100, 6, FB_TITLE);
	fb_rect(fb->xsize / 5, h * 10 / 100 + FB_FONT_H * 6 + 10,
		fb->xsize * 3 / 5, 4, FB_TITLE);

	scale = 4;
	step = h * 11 / 100;
	top = h * 26 / 100;

	for (i = 0; i < n; i++) {
		bool on = (i == sel);
		int y = top + i * step;

		w = fb_text_w(items[i], scale);
		x = (fb->xsize - w) / 2;

		if (on) {
			fb_rect(x - FB_FONT_W * scale * 2, y - 8,
				w + FB_FONT_W * scale * 3,
				FB_FONT_H * scale + 16, FB_SEL);
			fb_text(">", x - FB_FONT_W * scale, y, scale, FB_TITLE);
		}
		fb_text(items[i], x, y, scale, on ? FB_TEXT : FB_SUB);
	}

	if (hint)
		fb_line(hint, h * 88 / 100, 3, FB_SUB);

	video_sync(fb_dev, true);
}

void rkweb_fb_init(void)
{
	struct udevice *dev;
	const char *off;

	if (fb_dev)
		return;

	/* 默认点屏；rkweb_hdmi=0 时不 probe 显示，HDMI 交给内核独占（排查用） */
	off = env_get("rkweb_hdmi");
	if (off && *off == '0') {
		printf("rkweb: rkweb_hdmi=0, skip display init\n");
		return;
	}

	dev = NULL;
	uclass_first_device(UCLASS_VIDEO, &dev);
	if (!dev) {
		printf("rkweb: no video device, HDMI stays dark\n");
		return;
	}

	fb_dev = dev;
	fb = dev_get_uclass_priv(dev);
	fb_bpp = fb ? VNBYTES(fb->bpix) : 0;

	if (!fb_ok()) {
		printf("rkweb: video device %s has no framebuffer\n", dev->name);
		fb_dev = NULL;
		return;
	}
	printf("rkweb: display %ux%u %d bpp, fb 0x%p\n",
	       fb->xsize, fb->ysize, fb_bpp * 8, fb->fb);
}

void rkweb_fb_show(const char *title, const char *l1, const char *l2,
		   const char *l3)
{
	int h;

	if (!fb_ok())
		return;

	fb_rect(0, 0, fb->xsize, fb->ysize, FB_BG);

	h = fb->ysize;
	fb_line(title, h * 12 / 100, 6, FB_TITLE);
	/* 标题下面一条细线，屏幕上更容易分清是哪一段 */
	fb_rect(fb->xsize / 5, h * 12 / 100 + FB_FONT_H * 6 + 10,
		fb->xsize * 3 / 5, 4, FB_TITLE);

	fb_line(l1, h * 38 / 100, 5, FB_TEXT);
	fb_line(l2, h * 56 / 100, 5, FB_TEXT);
	fb_line(l3, h * 74 / 100, 3, FB_SUB);

	/* video_sync 里会按驱动的 flush_dcache 标记刷 cache */
	video_sync(fb_dev, true);
}

/*
 * 交接前把大屏彻底关掉。
 *
 * 我们这套 HDMI 在 rkweb 里只点到"能画字"的程度（日志里 phy power_on -22、
 * 几个 clk enable -38），VOP2 的 dclk 和 HDMI PHY 的 PLL 都留在半开状态。
 * 内核的 vop2/dw-hdmi-qp 起来后重新初始化，读 VOP 寄存器直接被总线打回
 * SError（kernel panic - not syncing: Asynchronous SError Interrupt，
 * PC regmap_mmio_read32le <- vop2_initial），屏幕也就一直黑着。
 * rockchip_show_bmp(NULL) 会把每个 display state 走一遍 display_disable：
 * VOP 关输出、connector 关、PHY 掉电，内核拿到的就是干净硬件。
 */
void rkweb_fb_off(void)
{
	if (!fb_dev)
		return;

	printf("rkweb: 交接前关显示（VOP2 + HDMI PHY 一起关）\n");
	rockchip_show_bmp(NULL);
	fb_dev = NULL;
	fb = NULL;
	fb_bpp = 0;
}

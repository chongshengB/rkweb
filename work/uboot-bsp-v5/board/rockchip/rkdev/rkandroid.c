// SPDX-License-Identifier: GPL-2.0+
/*
 * rkandroid - 从 eMMC 上的 Android 分区启动
 *
 * 主线 U-Boot 的 bootm 已经能解析 Android boot image（CONFIG_ANDROID_BOOT_IMAGE），
 * 这个命令只负责三件板级的事：
 *   1. 把 boot 分区（或 dts/env 给的裸偏移）读进内存；
 *   2. 按 parameter.txt 的布局给 eMMC 写一张 GPT，让 Android 的
 *      /dev/block/by-name 下的节点能对上；
 *   3. 拼 androidboot.* 的 bootargs，然后交给 bootm。
 */

#include <blk.h>
#include <command.h>
#include <cpu_func.h>
#include <env.h>
#include <image.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <malloc.h>
#include <part.h>
#include <vsprintf.h>
#include <android_bootloader.h>
#include <android_image.h>
#include <linux/libfdt.h>
#include <asm/byteorder.h>

#define RKAND_BOOT_OFF		0x01900000ULL
#define RKAND_BOOT_SIZE		0x0293d800ULL
/* boot.img 的暂存区，放在 512MiB，避开 kernel/fdt/ramdisk 的落点 */
#define RKAND_LOAD		0x20000000UL
#define RKAND_USERDATA_LBA	0x00819400ULL
#define RKAND_MAX_LOAD		0x20000000ULL
#define RKAND_MAX_PARTS		40

/*
 * parameter.txt 里的分区表（rk3588_u / DC-A588），单位是 512B 扇区。
 * userdata 占满剩余空间，所以运行时再按磁盘大小算。
 */
struct rkand_part {
	const char *name;
	u64 start;
	u64 size;
};

static const struct rkand_part rkand_parts[] = {
	{ "security", 0x00002000, 0x2000 },
	{ "uboot", 0x00004000, 0x2000 },
	{ "trust", 0x00006000, 0x2000 },
	{ "misc", 0x00008000, 0x2000 },
	{ "dtbo", 0x0000a000, 0x2000 },
	{ "vbmeta", 0x0000c000, 0x800 },
	{ "boot", 0x0000c800, 0x20000 },
	{ "recovery", 0x0002c800, 0x30000 },
	{ "backup", 0x0005c800, 0xc0000 },
	{ "cache", 0x0011c800, 0xc0000 },
	{ "metadata", 0x001dc800, 0x20000 },
	{ "frp", 0x001fc800, 0x400 },
	{ "baseparameter", 0x001fcc00, 0x800 },
	{ "logo", 0x001fd400, 0x8000 },
	{ "super", 0x00205400, 0x614000 },
	{ "userdata", 0x00819400, 0x0 },
};

static struct blk_desc *rkand_dev(void)
{
	const char *ifname = env_get("rkand_ifname") ? env_get("rkand_ifname")
						     : "mmc";

	return blk_get_dev(ifname, env_get_ulong("rkand_devnum", 10, 0));
}

static u32 rkand_crc32(const void *data, size_t len)
{
	const u8 *p = data;
	u32 crc = 0xffffffffU;
	size_t i;
	int k;

	for (i = 0; i < len; i++) {
		crc ^= p[i];
		for (k = 0; k < 8; k++)
			crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
	}

	return crc ^ 0xffffffffU;
}

static void rkand_put_le(u8 *p, u64 v, int n)
{
	int i;

	for (i = 0; i < n; i++)
		p[i] = (u8)(v >> (8 * i));
}

static u32 rkand_crc32(const void *data, size_t len);
static u32 rkand_le32(const u8 *p);
static u64 rkand_le64(const u8 *p);

static struct rkand_part rkand_live[RKAND_MAX_PARTS];
static char rkand_live_names[RKAND_MAX_PARTS][24];
static int rkand_live_n;

/*
 * eMMC 走 DMA，U-Boot 这个树里 mmc/sdhci 路径不做 cache 维护，
 * 写的时候卡拿到的可能是 DDR 里的旧内容（blk_dwrite 照样返回 1）。
 * 所有磁盘读写都走这里，强制 flush / invalidate，缓冲区一律 64 字节对齐。
 */
static void rkw_dma_flush(const void *b, size_t n)
{
	flush_dcache_range((ulong)b, (ulong)b + n);
}

static void rkw_dma_inval(const void *b, size_t n)
{
	invalidate_dcache_range((ulong)b, (ulong)b + n);
}

static ulong rkw_read(struct blk_desc *d, lbaint_t s, lbaint_t c, void *b)
{
	ulong r;

	if (!c)
		return 0;
	rkw_dma_inval(b, (size_t)c * d->blksz);
	r = blk_dread(d, s, c, b);
	rkw_dma_inval(b, (size_t)c * d->blksz);

	return r;
}

static ulong rkw_write(struct blk_desc *d, lbaint_t s, lbaint_t c, const void *b)
{
	if (!c)
		return 0;
	rkw_dma_flush(b, (size_t)c * d->blksz);

	return blk_dwrite(d, s, c, b);
}

/*
 * 刷机布局存档：放在 0x00F00000（在 uboot FIT 后面、loader 保护窗口里），
 * 网页刷机和 16MiB 整包都碰不到。下次开机拿它当权威校验盘上的 GPT。
 */
#define RKAND_LAYOUT_OFF	0x00F00000ULL
#define RKAND_LAYOUT_SIZE	2048
#define RKAND_LAYOUT_MAGIC	0x314c4b52U	/* "RKL1" */

static u8 rkand_layout_buf[RKAND_LAYOUT_SIZE] __attribute__((aligned(64)));
static char rkand_arch_names[RKAND_MAX_PARTS][24];

static int rkand_layout_save(struct blk_desc *desc)
{
	lbaint_t lba = (lbaint_t)(RKAND_LAYOUT_OFF / desc->blksz);
	lbaint_t cnt = RKAND_LAYOUT_SIZE / desc->blksz;
	u32 crc;
	int i;

	if (!rkand_live_n || !cnt)
		return -EINVAL;

	memset(rkand_layout_buf, 0, RKAND_LAYOUT_SIZE);
	rkand_put_le(rkand_layout_buf, RKAND_LAYOUT_MAGIC, 4);
	rkand_put_le(rkand_layout_buf + 8, 1, 4);
	rkand_put_le(rkand_layout_buf + 12, rkand_live_n, 4);
	rkand_put_le(rkand_layout_buf + 16, desc->lba, 8);

	for (i = 0; i < rkand_live_n && i < RKAND_MAX_PARTS; i++) {
		u8 *e = rkand_layout_buf + 24 + i * 40;

		snprintf((char *)e, 24, "%s", rkand_live[i].name);
		rkand_put_le(e + 24, rkand_live[i].start, 8);
		rkand_put_le(e + 32, rkand_live[i].size, 8);
	}
	crc = rkand_crc32(rkand_layout_buf + 8, RKAND_LAYOUT_SIZE - 8);
	rkand_put_le(rkand_layout_buf + 4, crc, 4);

	if (rkw_write(desc, lba, cnt, rkand_layout_buf) != cnt) {
		printf("rkandroid: 布局存档写失败\n");
		return -EIO;
	}

	return 0;
}

static int rkand_layout_load(struct blk_desc *desc)
{
	lbaint_t lba = (lbaint_t)(RKAND_LAYOUT_OFF / desc->blksz);
	lbaint_t cnt = RKAND_LAYOUT_SIZE / desc->blksz;
	u32 n;
	int i;

	if (!cnt || rkw_read(desc, lba, cnt, rkand_layout_buf) != cnt)
		return -EIO;
	if (rkand_le32(rkand_layout_buf) != RKAND_LAYOUT_MAGIC)
		return -EINVAL;
	if (rkand_crc32(rkand_layout_buf + 8, RKAND_LAYOUT_SIZE - 8) !=
	    rkand_le32(rkand_layout_buf + 4)) {
		printf("rkandroid: 布局存档 CRC 不对，忽略\n");
		return -EINVAL;
	}
	if ((u64)rkand_le64(rkand_layout_buf + 16) != (u64)desc->lba) {
		printf("rkandroid: 布局存档不是这块盘写的，忽略\n");
		return -EINVAL;
	}
	n = rkand_le32(rkand_layout_buf + 12);
	if (!n || n > RKAND_MAX_PARTS)
		return -EINVAL;

	for (i = 0; i < (int)n; i++) {
		u8 *e = rkand_layout_buf + 24 + i * 40;

		memset(rkand_arch_names[i], 0, sizeof(rkand_arch_names[i]));
		memcpy(rkand_arch_names[i], e, 23);
		rkand_live[i].name = rkand_arch_names[i];
		rkand_live[i].start = rkand_le64(e + 24);
		rkand_live[i].size = rkand_le64(e + 32);
	}
	rkand_live_n = (int)n;

	return 0;
}

/* 布局里没有 userdata 就补一项：从现有末尾一直到盘尾 */
static void rkand_ensure_userdata(struct blk_desc *desc)
{
	u64 tail = 0, lba = (u64)desc->lba;
	int i;

	for (i = 0; i < rkand_live_n; i++) {
		if (!strcmp(rkand_live[i].name, "userdata"))
			return;
		if (rkand_live[i].start + rkand_live[i].size > tail)
			tail = rkand_live[i].start + rkand_live[i].size;
	}
	if (!tail || tail >= lba - 34 || rkand_live_n >= RKAND_MAX_PARTS) {
		printf("rkandroid: userdata 补不了（tail=0x%llx）\n", tail);
		return;
	}
	snprintf(rkand_live_names[rkand_live_n], 24, "userdata");
	rkand_live[rkand_live_n].name = rkand_live_names[rkand_live_n];
	rkand_live[rkand_live_n].start = tail;
	rkand_live[rkand_live_n].size = 0;
	rkand_live_n++;
	printf("rkandroid: 布局里没有 userdata，补一项 @0x%llx 到盘尾\n",
	       tail);
}

/* 盘上这张 GPT 和存档布局是不是一回事（名字 + 起止 全对得上） */
static bool rkand_gpt_same(struct blk_desc *desc)
{
	static u8 hdr[512] __attribute__((aligned(64)));
	static u8 ents[128 * 128] __attribute__((aligned(64)));
	u64 ent_lba, lba = (u64)desc->lba;
	u32 nent;
	lbaint_t cnt;
	int i, used = 0;

	if (rkw_read(desc, 1, 1, hdr) != 1 || memcmp(hdr, "EFI PART", 8))
		return false;
	ent_lba = rkand_le64(hdr + 72);
	nent = rkand_le32(hdr + 80);
	if (!nent || nent > 128 || !ent_lba || ent_lba >= lba)
		return false;
	cnt = (nent * 128) / desc->blksz;
	if (!cnt || rkw_read(desc, ent_lba, cnt, ents) != cnt)
		return false;

	for (i = 0; i < 128; i++) {
		u8 *e = ents + i * 128;

		if (e[0] || e[1] || e[2])
			used++;
	}
	if (used != rkand_live_n)
		return false;

	for (i = 0; i < rkand_live_n; i++) {
		const struct rkand_part *pt = &rkand_live[i];
		u64 first = pt->start;
		u64 last = pt->size ? pt->start + pt->size - 1 : lba - 34;
		int k, hit = 0;

		for (k = 0; k < 128; k++) {
			u8 *e = ents + k * 128;
			char nm[24];
			int j;

			if (!e[0] && !e[1] && !e[2])
				continue;
			memset(nm, 0, sizeof(nm));
			for (j = 0; j < 23; j++) {
				u16 ch = (u16)(e[56 + j * 2] | (e[56 + j * 2 + 1] << 8));

				if (!ch)
					break;
				nm[j] = (char)ch;
			}
			if (!strcmp(nm, pt->name) && rkand_le64(e + 32) == first &&
			    rkand_le64(e + 40) == last) {
				hit = 1;
				break;
			}
		}
		if (!hit)
			return false;
	}

	return true;
}

/* 128B 的 GPT 分区项；类型统一用 EFI basic data，Android 只看名字 */
static void rkand_fill_entry(u8 *e, const struct rkand_part *pt, int idx)
{
	static const u8 basic[16] = {
		0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
		0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b
	};
	u8 guid[16] = {
		0x00, 0x00, 0x4e, 0x61, 0x00, 0x00, 0x4b, 0x53,
		0x80, 0x00, 0x1c, 0x00, 0x00, 0x00, 0x00, (u8)idx
	};
	int i, n;

	memset(e, 0, 128);
	memcpy(e, basic, 16);
	memcpy(e + 16, guid, 16);
	rkand_put_le(e + 32, pt->start, 8);
	rkand_put_le(e + 40, pt->start + pt->size - 1, 8);

	n = strlen(pt->name);
	if (n > 36)
		n = 36;
	for (i = 0; i < n; i++) {
		e[56 + i * 2] = (u8)pt->name[i];
		e[56 + i * 2 + 1] = 0;
	}
}

static const u8 rkand_disk_guid[16] = {
	0x00, 0x00, 0x4e, 0x61, 0x00, 0x00, 0x4b, 0x53,
	0x80, 0x00, 0x1c, 0x00, 0x00, 0x00, 0x00, 0xff
};

static void rkand_fill_header(u8 *h, u64 my, u64 alt, u64 first, u64 last,
			      u64 ent_lba, u32 nent, u32 ent_crc)
{
	memset(h, 0, 512);
	memcpy(h, "EFI PART", 8);
	rkand_put_le(h + 8, 0x00010000, 4);	/* revision 1.0 */
	rkand_put_le(h + 12, 92, 4);		/* header size */
	rkand_put_le(h + 24, my, 8);
	rkand_put_le(h + 32, alt, 8);
	rkand_put_le(h + 40, first, 8);
	rkand_put_le(h + 48, last, 8);
	memcpy(h + 56, rkand_disk_guid, 16);
	rkand_put_le(h + 72, ent_lba, 8);
	rkand_put_le(h + 80, nent, 4);
	rkand_put_le(h + 84, 128, 4);		/* sizeof_partition_entry */
	rkand_put_le(h + 88, ent_crc, 4);
	rkand_put_le(h + 16, rkand_crc32(h, 92), 4);
}

static u32 rkand_crc32(const void *data, size_t len);
static u32 rkand_le32(const u8 *p);
static u64 rkand_le64(const u8 *p);

/*
 * 盘上这张 GPT 到底能不能用。老版本只比 "EFI PART" 八个字节，遇到残留的
 * 半张表就会误判成“已有 GPT”而永不重写：U-Boot 靠裸偏移照样能拉起内核，
 * 内核却校验不过、把整张表丢掉，first-stage mount 于是报 boot/metadata/
 * super 全找不到。
 *
 * 四项全过才认这张表：
 *   1) magic + header_size == 92（1.0 规范）
 *   2) header CRC32（offset 16）
 *   3) entries CRC32（offset 88）
 *   4) last_usable 与本盘容量匹配（挡住从别的容量盘拷来的表）
 * 有一项不过就当坏表，交给上层按 parameter 重写。
 */
/*
 * GPT 规范：校验头 CRC 时，offset 16 的 CRC32 字段本身必须先当 0。
 * 1.9 之前这里漏了这一步，于是把每一张合法表都判成“header CRC 不对”，
 * 开机就"重建"一次，布局被一路带偏（boot 128M -> 64M，后面全部前移）。
 */
static u32 rkand_hdr_crc(const u8 *h)
{
	u8 t[92];

	memcpy(t, h, 92);
	memset(t + 16, 0, 4);

	return rkand_crc32(t, 92);
}

static bool rkand_hdr_crc_ok(const u8 *h)
{
	return rkand_hdr_crc(h) == rkand_le32(h + 16);
}

static const char *rkand_gpt_why = "未知";

static bool rkand_gpt_any(struct blk_desc *desc)
{
	static u8 hdr[512] __attribute__((aligned(64)));
	static u8 ents[128 * 128] __attribute__((aligned(64)));
	u64 ent_lba, last_usable;
	u32 nent, esz;
	lbaint_t cnt;

	rkand_gpt_why = "读 LBA1 失败";
	if (rkw_read(desc, 1, 1, hdr) != 1)
		return false;
	rkand_gpt_why = "LBA1 不是 EFI PART";
	if (memcmp(hdr, "EFI PART", 8))
		return false;
	rkand_gpt_why = "磁盘扇区数太少";
	if ((u64)desc->lba <= 34)
		return false;

	rkand_gpt_why = "header_size != 92";
	if (rkand_le32(hdr + 12) != 92)
		return false;
	rkand_gpt_why = "header CRC 不对";
	if (!rkand_hdr_crc_ok(hdr))
		return false;

	ent_lba = rkand_le64(hdr + 72);
	nent = rkand_le32(hdr + 80);
	esz = rkand_le32(hdr + 84);
	last_usable = rkand_le64(hdr + 48);

	rkand_gpt_why = "nent/esz 异常";
	if (!nent || nent > 128 || esz != 128)
		return false;
	if (!ent_lba || ent_lba >= (u64)desc->lba)
		return false;
	rkand_gpt_why = "last_usable 和磁盘容量对不上";
	if (last_usable >= (u64)desc->lba || last_usable + 64 < (u64)desc->lba)
		return false;

	cnt = (nent * 128) / desc->blksz;
	rkand_gpt_why = "分区项位置越界";
	if (!cnt || ent_lba + cnt > (u64)desc->lba)
		return false;
	rkand_gpt_why = "2..34 读失败";
	if (rkw_read(desc, ent_lba, cnt, ents) != cnt)
		return false;
	rkand_gpt_why = "entries CRC 不对";
	if (rkand_crc32(ents, nent * 128) != rkand_le32(hdr + 88))
		return false;

	rkand_gpt_why = "";
	return true;
}

static u32 rkand_le32(const u8 *p);
static u64 rkand_le64(const u8 *p);

/*
 * 盘上这张 GPT 到底能不能用。老版本只比 "EFI PART" 八个字节，遇到残留的
 * 半张表就会误判成“已有 GPT”而永不重写：U-Boot 靠裸偏移照样能拉起内核，
 * 内核却校验不过、把整张表丢掉，first-stage mount 于是报 boot/metadata/
 * super 全找不到。
 *
 * 四项全过才认这张表：
 *   1) magic + header_size == 92（1.0 规范）
 *   2) header CRC32（offset 16）
 *   3) entries CRC32（offset 88）
 *   4) last_usable 与本盘容量匹配（挡住从别的容量盘拷来的表）
 * 有一项不过就当坏表，交给上层按 parameter 重写。
 */
/*
 * 盘上这张表头部 CRC 对不上，但项目/地址都合理：
 * 按 GPT 规范重算一遍并写回。内核对 header CRC 是强校验，
 * 头负不对就把整张表丢掉，by-name 分区全没，
 * first-stage mount 就报 boot/metadata/super 找不到。
 */
/*
 * 探针：往一个确定不用的扇区（LBA 40，GPT 项表之后、idblock 之前）
 * 写 512 字节再读回，用来判断 U-Boot 的写到底有没有落盘。
 */
static int rkw_verify(const char *tag, struct blk_desc *desc, u64 lba,
		      lbaint_t cnt, const void *buf)
{
	static u8 rb[16384] __attribute__((aligned(64)));
	unsigned long hw = (unsigned long)cnt * desc->blksz;
	int t;
	unsigned long k;

	if (!hw || hw > sizeof(rb))
		return -EINVAL;

	for (t = 0; t < 3; t++) {
		if (rkw_write(desc, (lbaint_t)lba, cnt, buf) != cnt) {
			printf("rkandroid: [%s] LBA0x%llx 写调用返回失败\n", tag, (u64)lba);
			continue;
		}
		memset(rb, 0, hw);
		if (rkw_read(desc, (lbaint_t)lba, cnt, rb) != cnt) {
			printf("rkandroid: [%s] LBA0x%llx 回读失败\n", tag, (u64)lba);
			continue;
		}
		if (!memcmp(rb, buf, hw)) {
			if (t)
				printf("rkandroid: [%s] LBA0x%llx 第 %d 次写入才算数\n", tag, (u64)lba, t + 1);
			return 0;
		}
		for (k = 0; k < hw; k++)
			if (rb[k] != ((const u8 *)buf)[k])
				break;
		printf("rkandroid: [%s] LBA0x%llx 写丢：首个不同 @0x%lx 盘上=%02x 应为=%02x 共%lu字节\n",
		       tag, (u64)lba, k,
		       k < hw ? rb[k] : 0,
		       k < hw ? ((const u8 *)buf)[k] : 0, hw);
	}

	printf("rkandroid: [%s] LBA0x%llx 三次都写不进去\n", tag, (u64)lba);
	return -EIO;
}

static void rkand_write_probe(struct blk_desc *desc)
{
	printf("rkandroid: 块设备 uclass=%d dev=%d hwpart=%d part=%lu lba=0x%llx rawlba=0x%llx blksz=%d rawblksz=%d\n",
	       (int)desc->uclass_id, (int)desc->devnum, (int)desc->hwpart,
	       (unsigned long)desc->part_type, (unsigned long long)desc->lba,
	       (unsigned long long)desc->rawlba,
	       (int)desc->blksz, (int)desc->rawblksz);
}

static void rkand_dump_hdr(struct blk_desc *desc)
{
	static u8 b[512] __attribute__((aligned(64)));
	int i;

	if (rkw_read(desc, 1, 1, b) != 1)
		return;
	printf("rkandroid: LBA1 回读 ");
	for (i = 0; i < 16; i++)
		printf("%02x", b[i]);
	printf(" 存CRC=0x%08x 自算CRC=0x%08x 项CRC=0x%08x\n",
	       rkand_le32(b + 16), rkand_hdr_crc(b), rkand_le32(b + 88));
}

static void rkand_check_hdr(struct blk_desc *desc, const char *tag)
{
	static u8 b[512] __attribute__((aligned(64)));

	if (rkw_read(desc, 1, 1, b) != 1) {
		printf("rkandroid: [%s] LBA1 读不到\n", tag);
		return;
	}
	printf("rkandroid: [%s] 存CRC=0x%08x 自算=0x%08x my=0x%llx alt=0x%llx first=0x%llx last=0x%llx ent=0x%llx nent=%u\n",
	       tag, rkand_le32(b + 16), rkand_hdr_crc(b),
	       (u64)rkand_le64(b + 24), (u64)rkand_le64(b + 32),
	       (u64)rkand_le64(b + 40), (u64)rkand_le64(b + 48),
	       (u64)rkand_le64(b + 72), rkand_le32(b + 80));
}

static int rkand_gpt_fix_crc(struct blk_desc *desc)
{
	static u8 hdr[512] __attribute__((aligned(64)));
	static u8 ents[128 * 128] __attribute__((aligned(64)));
	u64 lba = (u64)desc->lba;
	u64 ent_lba;
	u32 nent, esz, ecrc;
	lbaint_t cnt;

	if (rkw_read(desc, 1, 1, hdr) != 1)
		return -EIO;
	if (memcmp(hdr, "EFI PART", 8) || rkand_le32(hdr + 12) != 92)
		return -EINVAL;

	ent_lba = rkand_le64(hdr + 72);
	nent = rkand_le32(hdr + 80);
	esz = rkand_le32(hdr + 84);
	if (!nent || nent > 128 || esz != 128 || !ent_lba || ent_lba >= lba)
		return -EINVAL;

	cnt = (nent * esz) / desc->blksz;
	if (!cnt || rkw_read(desc, ent_lba, cnt, ents) != cnt)
		return -EIO;

	ecrc = rkand_crc32(ents, nent * esz);
	if (rkand_le32(hdr + 88) != ecrc) {
		printf("rkandroid: GPT 分区项 CRC 重算\n");
		rkand_put_le(hdr + 88, ecrc, 4);
	}
	rkand_put_le(hdr + 16, 0, 4);
	rkand_put_le(hdr + 16, rkand_crc32(hdr, 92), 4);
	if (rkw_write(desc, 1, 1, hdr) != 1)
		return -EIO;

	/* 备份头同样处理（存在才算） */
	if (rkw_read(desc, lba - 1, 1, hdr) == 1 &&
	    !memcmp(hdr, "EFI PART", 8) && rkand_le32(hdr + 12) == 92) {
		rkand_put_le(hdr + 88, ecrc, 4);
		rkand_put_le(hdr + 16, 0, 4);
		rkand_put_le(hdr + 16, rkand_crc32(hdr, 92), 4);
		rkw_write(desc, lba - 1, 1, hdr);
	}

	printf("rkandroid: GPT 头 CRC 已按规范重算并写回\n");
	part_init(desc);

	return 0;
}

/*
 * 上一步只修了 CRC，但头里的 first/last usable 与本盘
 * 容量对不上（常见于把别的容量盘的表搬过来）。
 * 内核只要看到 last_usable > 磁盘末扇就把整张表丢掉，
 * 所以这里按盘上现有分区的起止把整张 GPT 重建一遍：
 * 分区位置一个字不改，只把头里的几个字段换成本盘的真实值。
 */
static int rkand_write_gpt_tbl(struct blk_desc *desc,
			       const struct rkand_part *tbl, int nparts,
			       bool verbose);

static int rkand_gpt_normalize(struct blk_desc *desc)
{
	static u8 hdr[512] __attribute__((aligned(64)));
	static u8 ents[128 * 128] __attribute__((aligned(64)));
	static struct rkand_part tbl[128];
	static char names[128][24];
	u64 lba = (u64)desc->lba;
	u64 ent_lba, last_usable;
	u32 nent, esz;
	lbaint_t cnt;
	int i, n = 0;

	if (rkw_read(desc, 1, 1, hdr) != 1)
		return -EIO;
	if (memcmp(hdr, "EFI PART", 8))
		return -EINVAL;

	ent_lba = rkand_le64(hdr + 72);
	nent = rkand_le32(hdr + 80);
	esz = rkand_le32(hdr + 84);
	last_usable = rkand_le64(hdr + 48);
	if (!nent || nent > 128 || esz != 128 || !ent_lba || ent_lba >= lba)
		return -EINVAL;

	printf("rkandroid: GPT 头 last_usable 0x%llx，本盘 0x%llx 扇区，差 0x%llx\n",
	       last_usable, lba,
	       last_usable > lba ? last_usable - lba : lba - last_usable);

	cnt = (nent * esz) / desc->blksz;
	if (!cnt || ent_lba + cnt > lba || rkw_read(desc, ent_lba, cnt, ents) != cnt)
		return -EIO;

	for (i = 0; i < (int)nent; i++) {
		u8 *e = ents + i * esz;
		u64 first = rkand_le64(e + 32);
		u64 last = rkand_le64(e + 40);
		int k, used = 0;

		for (k = 0; k < 16; k++) {
			if (e[k]) {
				used = 1;
				break;
			}
		}
		if (!used || !first || last < first || first >= lba - 33)
			continue;
		if (last > lba - 34)
			last = lba - 34;

		memset(names[n], 0, sizeof(names[n]));
		for (k = 0; k < 23; k++) {
			u16 ch = (u16)(e[56 + k * 2] | (e[56 + k * 2 + 1] << 8));

			if (!ch)
				break;
			names[n][k] = (char)ch;
		}
		if (!names[n][0])
			snprintf(names[n], sizeof(names[n]), "part%d", i);

		tbl[n].name = names[n];
		tbl[n].start = first;
		tbl[n].size = last - first + 1;
		n++;
	}

	if (!n) {
		printf("rkandroid: 盘上分区项全空，重建不了\n");
		return -EINVAL;
	}

	/*
	 * 厂商包里的表常常没有 userdata（grow 分区工具不建），
	 * 而安卓没有 /data 根本起不来。补一项，从现有末尾一直到盘尾。
	 */
	{
		int has = 0;
		u64 tail = 0;

		for (i = 0; i < n; i++) {
			if (!strcmp(tbl[i].name, "userdata"))
				has = 1;
			if (tbl[i].start + tbl[i].size > tail)
				tail = tbl[i].start + tbl[i].size;
		}
		if (!has && n < 127 && tail && tail < lba - 34) {
			snprintf(names[n], sizeof(names[n]), "userdata");
			tbl[n].name = names[n];
			tbl[n].start = tail;
			tbl[n].size = 0;
			printf("rkandroid: 盘上没有 userdata，补一项 @0x%llx 到盘尾\n",
			       tail);
			n++;
		}
	}

	printf("rkandroid: 按盘上 %d 个分区重建 GPT：", n);
	for (i = 0; i < n; i++)
		printf(" %s@0x%llx", tbl[i].name, tbl[i].start);
	printf("\n");

	i = rkand_write_gpt_tbl(desc, tbl, n, true);
	if (i)
		return i;

	/* 写完立刻读回，看盘上那张表自己自洽不自洽 */
	{
		static u8 back[512] __attribute__((aligned(64)));

		if (rkw_read(desc, 1, 1, back) == 1)
			printf("rkandroid: 写后回读 LBA1 [%.8s] 存CRC=0x%08x 自算CRC=0x%08x 项CRC=0x%08x ent_lba=0x%llx nent=%u\n",
			       back, rkand_le32(back + 16), rkand_hdr_crc(back),
			       rkand_le32(back + 88),
			       (u64)rkand_le64(back + 72),
			       rkand_le32(back + 80));
	}

	return 0;
}

static u32 rkand_le32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
	       ((u32)p[3] << 24);
}

static u64 rkand_le64(const u8 *p)
{
	u64 v = 0;
	int i;

	for (i = 7; i >= 0; i--)
		v = (v << 8) | p[i];

	return v;
}

/*
 * 自己读 GPT：U-Boot 那套 part 解析对这里写出来的表认不出来（`part list`
 * 一直是空的），但 Linux 内核认，所以启动时按盘上的 GPT 走才不会和镜像打架。
 */
static bool rkand_gpt_lookup(struct blk_desc *desc, const char *name,
			     u64 *offp, u64 *sizep)
{
	static u8 ents[128 * 128] __attribute__((aligned(64)));
	u8 hdr[512];
	u64 ent_lba;
	lbaint_t cnt = (128 * 128) / desc->blksz;
	int i, k;

	if (rkw_read(desc, 1, 1, hdr) != 1)
		return false;
	if (memcmp(hdr, "EFI PART", 8))
		return false;
	ent_lba = rkand_le64(hdr + 72);
	if (!ent_lba || ent_lba >= (u64)desc->lba)
		return false;
	if (rkw_read(desc, ent_lba, cnt, ents) != cnt)
		return false;

	for (i = 0; i < 128; i++) {
		u8 *e = ents + i * 128;
		char nm[37];
		bool used = false;

		for (k = 0; k < 16; k++) {
			if (e[k]) {
				used = true;
				break;
			}
		}
		if (!used)
			continue;

		memset(nm, 0, sizeof(nm));
		for (k = 0; k < 36; k++) {
			u16 ch = (u16)(e[56 + k * 2] | (e[56 + k * 2 + 1] << 8));

			if (!ch)
				break;
			nm[k] = (char)ch;
		}
		if (strcasecmp(nm, name))
			continue;

		*offp = rkand_le64(e + 32) * 512ULL;
		*sizep = (rkand_le64(e + 40) - rkand_le64(e + 32) + 1) * 512ULL;

		return *sizep != 0;
	}

	return false;
}

/*
 * 把盘上 GPT 的分区表导出成 JSON，给网页“单刷分区”用。
 * 和 rkand_gpt_lookup() 一样自己读表：U-Boot 的 part 解析对这张表认不出来。
 */
int rkand_gpt_list(struct blk_desc *desc, char *buf, int len)
{
	static u8 ents[128 * 128] __attribute__((aligned(64)));
	u8 hdr[512];
	u64 ent_lba;
	lbaint_t cnt;
	int i, k, n, listed = 0;

	if (!desc || !buf || len < 128)
		return -ENODEV;
	cnt = (128 * 128) / desc->blksz;
	if (rkw_read(desc, 1, 1, hdr) != 1)
		return -EIO;
	if (memcmp(hdr, "EFI PART", 8))
		return -ENOENT;
	ent_lba = rkand_le64(hdr + 72);
	if (!ent_lba || ent_lba >= (u64)desc->lba)
		return -ENOENT;
	if (rkw_read(desc, ent_lba, cnt, ents) != cnt)
		return -EIO;

	n = snprintf(buf, len, "{\"ok\":1,\"blksz\":%lu,\"bytes\":%llu,\"parts\":[",
		     desc->blksz,
		     (unsigned long long)((u64)desc->lba * desc->blksz));

	for (i = 0; i < 128; i++) {
		u8 *e = ents + i * 128;
		char nm[37];
		u64 first, last;
		bool used = false;

		for (k = 0; k < 16; k++) {
			if (e[k]) {
				used = true;
				break;
			}
		}
		if (!used)
			continue;

		first = rkand_le64(e + 32);
		last = rkand_le64(e + 40);
		if (last < first || last >= (u64)desc->lba)
			continue;

		memset(nm, 0, sizeof(nm));
		for (k = 0; k < 36; k++) {
			u16 ch = (u16)(e[56 + k * 2] | (e[56 + k * 2 + 1] << 8));

			if (!ch)
				break;
			nm[k] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '_';
		}
		if (!nm[0])
			snprintf(nm, sizeof(nm), "part%d", i + 1);

		if (len - n < 192)
			break;
		n += snprintf(buf + n, len - n,
			      "%s{\"no\":%d,\"name\":\"%s\",\"off\":%llu,"
			      "\"bytes\":%llu,\"first\":%llu}",
			      listed ? "," : "", i + 1, nm,
			      (unsigned long long)(first * 512ULL),
			      (unsigned long long)((last - first + 1) * 512ULL),
			      (unsigned long long)first);
		listed++;
	}

	n += snprintf(buf + n, len - n, "],\"count\":%d}", listed);
	return 0;
}

/*
 * 按给定布局写 GPT（表里 size==0 表示“吃掉剩余空间”）。
 * 不调 `gpt write`：那条路里 set_gpt_info/gpt_fill_pte 的任何 log_debug 级
 * 检查失败都只留一句 "Writing GPT: error!"，看不出原因。这里自己拼头和项。
 */
static int rkand_write_gpt_tbl(struct blk_desc *desc,
			       const struct rkand_part *tbl, int nparts,
			       bool verbose)
{
	u64 lba = (u64)desc->lba;
	lbaint_t ent_sectors = (128 * 128) / desc->blksz;
	static u8 hdr[512] __attribute__((aligned(64)));
	static u8 mbr[512] __attribute__((aligned(64)));
	u8 *ents;
	u32 ecrc;
	int ret = 0, i, nent = 0;
	u64 biggest = 0;

	if (lba < 0x8000) {
		printf("rkandroid: 磁盘太小（%llu 扇区），放不下安卓布局\n", lba);
		return -ENOSPC;
	}

	ents = memalign(64, 128 * 128);
	if (!ents)
		return -ENOMEM;
	memset(ents, 0, 128 * 128);

	for (i = 0; i < nparts && nent < 128; i++) {
		struct rkand_part pt = tbl[i];

		if (!pt.start || pt.start >= lba - 33)
			continue;
		if (!pt.size)
			pt.size = lba - 33 - pt.start;
		if (pt.start + pt.size > lba - 33)
			pt.size = lba - 33 - pt.start;
		if (pt.size > biggest)
			biggest = pt.size;
		rkand_fill_entry(ents + nent * 128, &pt, nent);
		nent++;
	}
	if (!nent) {
		free(ents);
		return -EINVAL;
	}
	ecrc = rkand_crc32(ents, 128 * 128);

	if (verbose)
		printf("rkandroid: 写 GPT：%d 个分区，last_usable 0x%llx\n",
		       nent, lba - 34);

	/* 主项 LBA2、备份项 lba-33、主头 LBA1、备份头 lba-1，每笔写完都回读比对 */
	if (rkw_verify("主分区项", desc, 2, ent_sectors, ents))
		ret = -EIO;
	if (rkw_verify("备份分区项", desc, (u64)lba - 33, ent_sectors, ents))
		ret = -EIO;

	rkand_fill_header(hdr, 1, lba - 1, 34, lba - 34, 2, 128, ecrc);
	if (verbose)
		printf("rkandroid: 主头自算 CRC=0x%08x 项CRC=0x%08x\n",
		       rkand_le32(hdr + 16), ecrc);
	if (rkw_verify("主GPT头", desc, 1, 1, hdr))
		ret = -EIO;
	if (verbose)
		rkand_check_hdr(desc, "写主头后");
	rkand_fill_header(hdr, lba - 1, 1, 34, lba - 34, lba - 33, 128, ecrc);
	if (rkw_verify("备份GPT头", desc, (u64)lba - 1, 1, hdr))
		ret = -EIO;

	/* 保护性 MBR：LBA0 上只有这一项，指向 LBA1 的 GPT（RK 的 loader 从 0x40 扇区起，不冲突） */
	memset(mbr, 0, sizeof(mbr));
	mbr[446 + 1] = 0x00;	/* 起始 CHS */
	mbr[446 + 2] = 0x02;
	mbr[446 + 3] = 0x00;
	mbr[446 + 4] = 0xee;	/* 类型：GPT 保护 */
	mbr[446 + 5] = 0xff;
	mbr[446 + 6] = 0xff;
	mbr[446 + 7] = 0xff;
	rkand_put_le(mbr + 446 + 8, 1, 4);
	rkand_put_le(mbr + 446 + 12, lba - 1 > 0xffffffffULL ?
		     0xffffffffULL : lba - 1, 4);
	mbr[510] = 0x55;
	mbr[511] = 0xaa;
	if (rkw_write(desc, 0, 1, mbr) != 1)
		printf("rkandroid: 写保护性 MBR 失败（不影响启动）\n");
	free(ents);

	if (ret)
		return ret;

	/*
	 * 这里不能用 `part scan`：这套配置没开 CONFIG_CMD_PART_SCAN，命令只会
	 * 打一屏 usage，分区表还停在旧状态。直接 part_init() 让块设备重读。
	 */
	if (verbose)
		rkand_check_hdr(desc, "part_init 前");
	part_init(desc);
	if (verbose)
		rkand_check_hdr(desc, "part_init 后");
	if (!verbose)
		printf("rkandroid: GPT 已写（%d 个分区）\n", nent);

	return 0;
}

static int rkand_write_gpt(struct blk_desc *desc, bool verbose)
{
	return rkand_write_gpt_tbl(desc, rkand_parts,
				   (int)(sizeof(rkand_parts) / sizeof(rkand_parts[0])),
				   verbose);
}

/*
 * 网页刷机带上来的布局：update.img 里的 parameter.txt 被前端压成
 * "name:start:size,name:start:size,..."（扇区、十六进制、不带 0x，
 * size 写成 "-" 表示吃掉剩余空间），刷完立刻按它重写 GPT。
 */

int rkand_apply_param(const char *spec)
{
	char buf[1024];
	char *tok, *next;
	int n = 0;

	if (!spec || !*spec)
		return -EINVAL;
	if (strlen(spec) >= sizeof(buf))
		return -EINVAL;
	strcpy(buf, spec);

	for (tok = buf; tok && *tok && n < RKAND_MAX_PARTS; tok = next) {
		char *nm, *st, *sz;
		struct rkand_part *pt = &rkand_live[n];

		next = strchr(tok, ',');
		if (next)
			*next++ = 0;
		nm = tok;
		st = strchr(nm, ':');
		if (!st)
			break;
		*st++ = 0;
		sz = strchr(st, ':');
		if (!sz)
			break;
		*sz++ = 0;
		if (!*nm || strlen(nm) >= sizeof(rkand_live_names[0]))
			continue;

		snprintf(rkand_live_names[n], sizeof(rkand_live_names[0]), "%s", nm);
		pt->name = rkand_live_names[n];
		pt->start = simple_strtoul(st, NULL, 16);
		pt->size = (*sz == '-' || !*sz) ? 0 : simple_strtoul(sz, NULL, 16);
		n++;
	}
	rkand_live_n = n;

	if (!n) {
		printf("rkandroid: 布局串解析不出分区\n");
		return -EINVAL;
	}

	printf("rkandroid: 收到 %d 个分区的布局\n", n);

	return 0;
}

/* 刷机过程中收到的布局：写 GPT 让内核/by-name 看到一致的表 */
int rkand_apply_layout(struct blk_desc *desc, const char *spec)
{
	if (rkand_apply_param(spec))
		return -EINVAL;

	return rkand_write_gpt_tbl(desc, rkand_live, rkand_live_n, true);
}

/* 网页刷机：先只解析布局（数据按它写），刷完再落到 GPT */
int rkand_stage_layout(const char *spec)
{
	return rkand_apply_param(spec);
}

int rkand_live_count(void)
{
	return rkand_live_n;
}

/* 整包写完之后才动 GPT：中途失败不会把盘上变成半截子 */
int rkand_commit_layout(struct blk_desc *desc)
{
	if (!rkand_live_n)
		return -EINVAL;

	/*
	 * 先把“这次刷的是什么布局”存档，再写盘上的 GPT：
	 * 万一 GPT 没写进去，下次开机还能按这份布局自愈。
	 */
	rkand_ensure_userdata(desc);
	rkand_layout_save(desc);
	rkand_write_gpt_tbl(desc, rkand_live, rkand_live_n, true);
	if (!rkand_gpt_any(desc))
		printf("rkandroid: 布局已存档，GPT 写完读回不对（%s），开机时再试\n",
		       rkand_gpt_why);

	return 0;
}

static bool rkand_is_android(struct blk_desc *desc, u64 off, ulong addr)
{
	const u8 *p = (const void *)addr;
	lbaint_t start = off / desc->blksz;

	/* 一次读一个块（blksz 字节），必须用够大的缓冲，别用栈上的小数组 */
	if (rkw_read(desc, start, 1, (void *)addr) != 1) {
		printf("rkandroid: 读 LBA 0x%llx 失败\n", (u64)start);
		return false;
	}
	if (!memcmp(p, ANDR_BOOT_MAGIC, ANDR_BOOT_MAGIC_SIZE))
		return true;
	if (env_get("rkandroid_debug"))
		printf("rkandroid: LBA 0x%llx 不是 ANDROID!（%02x %02x %02x %02x）\n",
		       (u64)start, p[0], p[1], p[2], p[3]);

	return false;
}

/*
 * 头占多少字节：boot.img 的 kernel 从 page_size 边界开始，不是从 header_size
 * 开始。v2 头是 1660B 但 kernel 落在第 2048 字节，按 header_size 取会整体错
 * 388 字节，落到内核上的就是头尾部那堆 0（booti 报 Bad Linux ARM64 Image magic）。
 */
/* 给 rkdevboot 用：不查分区表，直接看静态 boot 偏移处有没有 Android 镜像 */
bool rkand_has_android(struct blk_desc *desc)
{
	if (!desc)
		return false;
	return rkand_is_android(desc, RKAND_BOOT_OFF, RKAND_LOAD);
}

static u64 rkand_hdr_span(const struct andr_img_hdr *h)
{
	u32 pg = h->page_size ? h->page_size : 2048;
	u64 hs = (h->header_version >= 2 && h->header_size) ? h->header_size : 1;

	if (hs <= pg)
		return pg;

	return (hs + pg - 1) / pg * pg;
}

/* 按 boot.img 头算真实占用，别把整个 boot 分区（128MiB）都读一遍 */
static u64 rkand_need(const struct andr_img_hdr *h)
{
	u32 pg = h->page_size ? h->page_size : 2048;
	u64 n;

	n = rkand_hdr_span(h);
	n += (u64)h->kernel_size + h->ramdisk_size + h->second_size;
	if (h->header_version >= 1)
		n += h->recovery_dtbo_size;
	if (h->header_version >= 2)
		n += h->dtb_size;

	return (n + pg - 1) & ~(u64)(pg - 1);
}

/* boot/recovery 分区的默认裸偏移（parameter.txt），GPT 好了就不看 */
static void rkand_defaults(const char *name, u64 *offp, u64 *sizep)
{
	if (!strcmp(name, "recovery")) {
		*offp = env_get_ulong("rkandroid_recovery_off", 16, 0x09900000);
		*sizep = env_get_ulong("rkandroid_recovery_size", 16, 0x06000000);
	} else if (!strcmp(name, "misc")) {
		*offp = env_get_ulong("rkandroid_misc_off", 16, 0x01000000);
		*sizep = env_get_ulong("rkandroid_misc_size", 16, 0x00400000);
	} else {
		*offp = env_get_ulong("rkandroid_boot_off", 16, RKAND_BOOT_OFF);
		*sizep = env_get_ulong("rkandroid_boot_size", 16, 0x08000000);
	}
}

/* 直接按 parameter.txt 的静态表算地址，不信 U-Boot 的分区解析 */
static bool rkand_lookup_static(const char *name, u64 *offp, u64 *sizep)
{
	int n = (int)(sizeof(rkand_parts) / sizeof(rkand_parts[0]));
	int i;

	for (i = 0; i < n; i++) {
		if (strcmp(rkand_parts[i].name, name))
			continue;
		*offp = rkand_parts[i].start * 512ULL;
		*sizep = rkand_parts[i].size * 512ULL;
		return true;
	}

	return false;
}

/*
 * 取一个分区的区域。优先级：
 *   1. 盘上的 GPT —— 内核认的就是这张表，必须和它一致（刷不同 parameter.txt
 *      的包时，全靠这一条）；
 *   2. 本次网页刷机带上来的布局（刷完还没重启时用）；
 *   3. U-Boot 自己的分区表（对自写 GPT 一般查不到）；
 *   4. 编译期的静态表 / 默认值（老包兜底）。
 * 返回值只表示“是不是从上面 1~3 拿到的”，给日志用。
 */
static bool rkand_region(struct blk_desc *desc, const char *name,
			 u64 *offp, u64 *sizep)
{
	struct disk_partition info;
	int i;

	/* 本次刷机带上来的 parameter 最优先：数据就是按它写的 */
	for (i = 0; i < rkand_live_n; i++) {
		const struct rkand_part *pt = &rkand_live[i];

		if (strcmp(pt->name, name))
			continue;
		*offp = pt->start * 512ULL;
		*sizep = pt->size ? pt->size * 512ULL :
			 ((u64)desc->lba - 33 - pt->start) * 512ULL;
		return true;
	}

	if (rkand_gpt_lookup(desc, name, offp, sizep))
		return true;

	if (!part_get_info_by_name(desc, name, &info) && info.size) {
		*offp = (u64)info.start * desc->blksz;
		*sizep = (u64)info.size * desc->blksz;
		return true;
	}
	if (rkand_lookup_static(name, offp, sizep))
		return false;
	rkand_defaults(name, offp, sizep);

	return false;
}

static int rkand_load(struct blk_desc *desc, const char *name, ulong addr,
		      u64 *offp, u64 *sizep)
{
	struct andr_img_hdr *h = (void *)addr;
	u64 off, size, need;
	lbaint_t start, count, got;
	bool from_part = rkand_region(desc, name, &off, &size);

	printf("rkandroid: %s %s @0x%llx (%llu MiB)\n", name,
	       from_part ? "分区" : "裸偏移", off, size >> 20);

	/*
	 * 分区本身可能有 2 GiB（新式 RK Linux 包就是这样），但真正要读多少
	 * 由 boot.img 头决定，所以先只读一个扇区拿头，再按头的尺寸读。
	 */
	start = off / desc->blksz;
	got = rkw_read(desc, start, 1, (void *)addr);
	if (got != 1) {
		printf("rkandroid: 读 %s 头失败\n", name);
		return -EIO;
	}
	if (memcmp(h->magic, ANDR_BOOT_MAGIC, ANDR_BOOT_MAGIC_SIZE)) {
		printf("rkandroid: %s 区没有 ANDROID! 头\n", name);
		return -ENOENT;
	}

	need = rkand_need(h);
	if (need > size)
		need = size;
	if (need > RKAND_MAX_LOAD) {
		printf("rkandroid: %s 头声明 %llu MiB，超过加载上限\n",
		       name, need >> 20);
		return -EFBIG;
	}
	count = (need + desc->blksz - 1) / desc->blksz;
	if (count > 1) {
		got = rkw_read(desc, start + 1, count - 1,
				(void *)(addr + desc->blksz));
		if (got != count - 1) {
			printf("rkandroid: 读 %s 失败 (%lu/%lu)\n", name, got,
			       count - 1);
			return -EIO;
		}
	}

	*offp = off;
	*sizep = need;
	return 0;
}

static void rkand_print_header(ulong addr)
{
	struct andr_img_hdr *h = (void *)addr;

	printf("rkandroid: hdr %u page %u os 0x%08x\n", h->header_version,
	       h->page_size, h->os_version);
	printf("rkandroid: kernel  %u B -> 0x%08x\n", h->kernel_size,
	       h->kernel_addr);
	printf("rkandroid: ramdisk %u B -> 0x%08x\n", h->ramdisk_size,
	       h->ramdisk_addr);
	printf("rkandroid: second  %u B -> 0x%08x\n", h->second_size,
	       h->second_addr);
	if (h->cmdline[0])
		printf("rkandroid: cmdline \"%s\"\n", (char *)h->cmdline);
}

static u64 rkand_align(u64 v, u64 a)
{
	return (v + a - 1) / a * a;
}

static void rkand_set_args(const char *img_cmdline)
{
	const char *extra = env_get("rkandroid_args");

	if (!extra)
		extra = "androidboot.selinux=permissive"
			" androidboot.verifiedbootstate=orange"
			" androidboot.flash.locked=0"
			" androidboot.vbmeta.device_state=unlocked";

	/* boot.img 里的 cmdline 是 RK 定制的，必须带上；再补自己的 androidboot.* */
	if (img_cmdline && img_cmdline[0]) {
		char buf[2048];

		snprintf(buf, sizeof(buf), "%s %s", img_cmdline, extra);
		env_set("bootargs", buf);
	} else {
		env_set("bootargs", extra);
	}
	if (!env_get("adtb_idx"))
		env_set("adtb_idx", "0");
}

/* 老的路径：整包交给 bootm 自己摆放（Android image 支持） */
static int rkand_boot_bootm(ulong addr)
{
	char cmd[64];

	rkand_set_args(NULL);
	printf("rkandroid: bootm 0x%lx\n", addr);
	snprintf(cmd, sizeof(cmd), "bootm 0x%lx", addr);

	return run_command(cmd, 0) ? -EIO : 0;
}

static bool rkand_addr_ok(ulong addr, u64 size)
{
	/* 只接受 16MiB…1GiB 之间的地址，且不给 staging 区（默认 0x08000000+60M）挡住 */
	if (!addr || addr < 0x00200000UL || addr > 0x40000000UL)
		return false;
	if (size && addr + size < addr)
		return false;

	return true;
}

/*
 * boot.img 头里的 kernel_addr/ramdisk_addr 互相矛盾（kernel 41MiB 摆在
 * 0x10008000 会盖住 0x11000000 的 ramdisk），而且这份 Image 的 text_offset
 * 是 0，必须落在 2MiB 对齐的地址上。所以不走头里的地址，按 RK3588 惯用的
 * kernel/fdt/ramdisk 地址摆放，全部可用环境变量覆盖。
 */

/*
 * RK 这份 v5 的 android_image_get_dtb_by_index() 整段实现被 #if 0 掉了，
 * 永远 return false，所以 dsize 恒为 0。这里按 AOSP boot image v2 布局
 * 自己算偏移并解析，兼容 DTBO 表 / 单个 FDT / 多个 FDT 拼接。
 */
static bool rkand_dtb_find(ulong stage, u32 index, ulong *addr, u32 *size)
{
	struct andr_img_hdr *h = (void *)stage;
	u32 pg = h->page_size ? h->page_size : 2048;
	u32 total;
	u8 *base;

	if (h->header_version < 2 || !h->dtb_size)
		return false;

	base = (u8 *)stage + rkand_hdr_span(h)
	     + rkand_align(h->kernel_size, pg)
	     + rkand_align(h->ramdisk_size, pg)
	     + rkand_align(h->second_size, pg)
	     + rkand_align(h->recovery_dtbo_size, pg);
	total = h->dtb_size;

	printf("rkandroid: dtb 区 @0x%lx size=%u magic=%08x\n",
	       (ulong)base, total, total >= 4 ? be32_to_cpup((u32 *)base) : 0);

	if (total >= 4 && be32_to_cpup((u32 *)base) != 0xd00dfeed &&
	    be32_to_cpup((u32 *)base) != 0xd7b7ab1e) {
		u8 *p = base, *lim = base + (2 << 20);

		while (p < lim && be32_to_cpup((u32 *)p) != 0xd00dfeed &&
		       be32_to_cpup((u32 *)p) != 0xd7b7ab1e)
			p += pg;
		if (p < lim) {
			printf("rkandroid: dtb 不在算出来的位置，向后扫到 @0x%lx（+0x%lx）\n",
			       (ulong)p, (ulong)(p - base));
			base = p;
		}
	}

	/* 1) DTBO 表：magic 0xd7b7ab1e */
	if (total >= 32 && be32_to_cpup((u32 *)base) == 0xd7b7ab1e) {
		u32 esz = be32_to_cpup((u32 *)(base + 12));
		u32 cnt = be32_to_cpup((u32 *)(base + 16));
		u32 eoff = be32_to_cpup((u32 *)(base + 20));
		u8 *e;

		if (index >= cnt || esz < 16 || eoff + cnt * esz > total)
			return false;
		e = base + eoff + index * esz;
		*size = be32_to_cpup((u32 *)e);
		*addr = (ulong)(base + be32_to_cpup((u32 *)(e + 4)));
		return *size != 0;
	}

	/* 2) 单个 FDT，或连续拼接的多个 FDT */
	{
		u8 *q = base, *end = base + total;
		u32 i = 0;

		while (q + 8 <= end) {
			u32 sz;

			if (fdt_check_header((void *)q))
				break;
			sz = fdt_totalsize((void *)q);
			if (!sz || q + sz > end)
				break;
			if (i == index) {
				*addr = (ulong)q;
				*size = sz;
				return true;
			}
			q += sz;
			++i;
		}
	}

	return false;
}

/*
 * RK 的 Linux boot.img（GB/ubuntu、fnos 这类）没有 ramdisk，cmdline 也是空的：
 * rootfs 原本靠 U-Boot 读 parameter 里 uuid:rootfs 拼 root=PARTUUID 交给内核。
 * 我们写 GPT 时用的是自生成的分区 GUID，所以反过来从盘上 rootfs 项把 GUID
 * 读出来拼 root=，内核按 PARTUUID 自己解析，不依赖 udev。
 */
static void rkand_uuid_str(const u8 *g, char *out)
{
	sprintf(out, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
		(u32)g[0] | (u32)g[1] << 8 | (u32)g[2] << 16 | (u32)g[3] << 24,
		(u32)g[4] | (u32)g[5] << 8, (u32)g[6] | (u32)g[7] << 8,
		g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

/* 从盘上 GPT 找 rootfs 分区的 GUID */
static bool rkand_rootfs_guid(struct blk_desc *desc, u8 *guid)
{
	static u8 ents[128 * 128] __attribute__((aligned(64)));
	u8 hdr[512];
	char nm[37];
	lbaint_t cnt;
	u64 ent_lba;
	int i, k;

	if (!desc)
		return false;
	if (rkw_read(desc, 1, 1, hdr) != 1 || memcmp(hdr, "EFI PART", 8))
		return false;
	ent_lba = rkand_le64(hdr + 72);
	if (!ent_lba || ent_lba >= (u64)desc->lba)
		return false;
	cnt = (128 * 128) / desc->blksz;
	if (rkw_read(desc, ent_lba, cnt, ents) != cnt)
		return false;

	for (i = 0; i < 128; i++) {
		u8 *e = ents + i * 128;

		for (k = 0; k < 16; k++)
			if (e[k])
				break;
		if (k == 16)
			continue;
		memset(nm, 0, sizeof(nm));
		for (k = 0; k < 36; k++) {
			u16 ch = (u16)(e[56 + k * 2] | (e[56 + k * 2 + 1] << 8));

			if (!ch)
				break;
			nm[k] = (char)ch;
		}
		if (!strcasecmp(nm, "rootfs")) {
			memcpy(guid, e + 16, 16);
			return true;
		}
	}

	return false;
}

/* 盘上 GPT 里有 rootfs 分区就认为这是 Linux 盘（安卓盘只有 super/userdata） */
static bool rkand_disk_is_linux(void)
{
	u8 guid[16];

	return rkand_rootfs_guid(rkand_dev(), guid);
}

/*
 * 无 ramdisk 的 Linux boot.img 用这份命令行。参数照 vendor dtb 的 /chosen 抄，
 * 只把里面那个截断的 root=PARTUUID=614e0000-0000 换成盘上 rootfs 的真实 GUID。
 * console=ttyFIQ0 / rw / rcu 这几项不能省，少了内核起来之后串口就没输出了。
 */
static void rkand_linux_args(void)
{
	struct blk_desc *desc = rkand_dev();
	char uuid[40], buf[640];
	u8 guid[16];

	if (!rkand_rootfs_guid(desc, guid)) {
		printf("rklinux: 盘上没有 rootfs 分区，root= 不补\n");
		return;
	}
	rkand_uuid_str(guid, uuid);
	snprintf(buf, sizeof(buf),
		 "root=PARTUUID=%s rootwait rw console=ttyFIQ0 "
		 "earlycon=uart8250,mmio32,0xfeb50000,1500000 keep_bootcon "
		 "irqchip.gicv3_pseudo_nmi=0 systemd.unified_cgroup_hierarchy=0 "
		 "rcupdate.rcu_expedited=1 rcu_nocbs=all "
		 "ignore_loglevel loglevel=7",
		 uuid);
	env_set("bootargs", buf);
	printf("rklinux: bootargs=\"%s\"\n", buf);
}

static void rkand_add_root(void)
{
	static u8 ents[128 * 128] __attribute__((aligned(64)));
	struct blk_desc *desc = rkand_dev();
	const char *ba = env_get("bootargs");
	u8 hdr[512], guid[16] = {0};
	char nm[37], uuid[40], buf[768];
	lbaint_t cnt;
	u64 ent_lba;
	int i, k, found = 0;

	if (!desc || !ba || strstr(ba, "root="))
		return;
	if (rkw_read(desc, 1, 1, hdr) != 1 || memcmp(hdr, "EFI PART", 8))
		return;
	ent_lba = rkand_le64(hdr + 72);
	if (!ent_lba || ent_lba >= (u64)desc->lba)
		return;
	cnt = (128 * 128) / desc->blksz;
	if (rkw_read(desc, ent_lba, cnt, ents) != cnt)
		return;

	for (i = 0; i < 128; i++) {
		u8 *e = ents + i * 128;

		for (k = 0; k < 16; k++)
			if (e[k])
				break;
		if (k == 16)
			continue;
		memset(nm, 0, sizeof(nm));
		for (k = 0; k < 36; k++) {
			u16 ch = (u16)(e[56 + k * 2] | (e[56 + k * 2 + 1] << 8));

			if (!ch)
				break;
			nm[k] = (char)ch;
		}
		if (!strcasecmp(nm, "rootfs")) {
			memcpy(guid, e + 16, 16);
			found = 1;
			break;
		}
	}
	if (!found) {
		printf("rklinux: 盘上没有 rootfs 分区，root= 不补\n");
		return;
	}
	rkand_uuid_str(guid, uuid);
	snprintf(buf, sizeof(buf), "%s root=PARTUUID=%s rootwait", ba, uuid);
	env_set("bootargs", buf);
	printf("rklinux: 无 ramdisk，补 root=PARTUUID=%s\n", uuid);
}

static int rkand_boot_bsp(ulong stage)
{
	struct andr_img_hdr *h = (void *)stage;
	u32 pg = h->page_size ? h->page_size : 2048;
	u64 koff;

	/* 头里尺寸离谱就别搬了，省得 memmove 读到没映射的地址直接 abort */
	if (h->kernel_size > 256 * 1024 * 1024 ||
	    h->ramdisk_size > 256 * 1024 * 1024 ||
	    h->second_size > 64 * 1024 * 1024) {
		printf("rkandroid: 头部尺寸异常（k %u r %u s %u），不启动\n",
		       h->kernel_size, h->ramdisk_size, h->second_size);
		return -EFBIG;
	}
	koff = rkand_hdr_span(h);
	u64 roff = koff + rkand_align(h->kernel_size, pg);
	u64 soff = roff + rkand_align(h->ramdisk_size, pg);
	ulong kaddr = env_get_ulong("rkandroid_kernel_addr", 16, 0x02000000);
	ulong raddr = env_get_ulong("rkandroid_ramdisk_addr", 16, 0x0a200000);
	ulong saddr = env_get_ulong("rkandroid_second_addr", 16, 0x0a000000);
	ulong dtb_tgt = env_get_ulong("rkandroid_dtb_addr", 16, 0x08300000);
	ulong dsrc = 0;
	u32 dsize = 0;
	char cmd[128];

	/* text_offset == 0 时内核要求 2MiB 对齐 */
	kaddr &= ~0x1FFFFFUL;
	if (!h->kernel_size || !rkand_addr_ok(kaddr, h->kernel_size) ||
	    (h->ramdisk_size && !rkand_addr_ok(raddr, h->ramdisk_size))) {
		printf("rkandroid: 摆放地址不可用（k 0x%lx r 0x%lx），不启动\n",
		       kaddr, raddr);
		return -EINVAL;
	}
	if (!rkand_addr_ok(dtb_tgt, 0) || (h->second_size &&
					   !rkand_addr_ok(saddr, h->second_size)))
		saddr = 0;

	printf("rkandroid: kernel 0x%lx ramdisk 0x%lx second 0x%lx dtb 0x%lx (stage 0x%lx)\n",
	       kaddr, raddr, saddr, dtb_tgt, stage);
	printf("rkandroid: hdr ver=%u page=%u k=%u r=%u s=%u dtb=%u\n",
	       h->header_version, pg, h->kernel_size, h->ramdisk_size,
	       h->second_size, h->dtb_size);

	memmove((void *)kaddr, (void *)stage + koff, h->kernel_size);
	if (h->ramdisk_size)
		memmove((void *)raddr, (void *)stage + roff, h->ramdisk_size);
	if (saddr)
		memmove((void *)saddr, (void *)stage + soff, h->second_size);

	if (rkand_dtb_find(stage, env_get_ulong("adtb_idx", 10, 0),
				  &dsrc, &dsize) && dsize) {
		if (dtb_tgt + dsize < dtb_tgt) {
			printf("rkandroid: dtb 地址溢出\n");
			return -EINVAL;
		}
		memmove((void *)dtb_tgt, (void *)dsrc, dsize);
		printf("rkandroid: dtb %u B -> 0x%lx\n", dsize, dtb_tgt);
		snprintf(cmd, sizeof(cmd), "fdt addr 0x%lx", dtb_tgt);
		run_command(cmd, 0);
		/* 这个构建不带 BL32：DT 里再有 optee 节点，内核会去敲 TEE 然后卡死 */
		if (!env_get_ulong("rkandroid_keep_optee", 10, 0))
			run_command("fdt rm /firmware/optee", 0);
	} else if (saddr && h->second_size &&
		   !fdt_check_header((void *)saddr)) {
		/*
		 * RK 老式 boot.img（header_version < 2）没有 dtb 段，dtb 就是
		 * second。原厂流程也是拿它当 fdt，这里同样用。
		 */
		dsize = fdt_totalsize((void *)saddr);
		if (!dsize || dtb_tgt + dsize < dtb_tgt) {
			printf("rkandroid: second 里的 dtb 长度异常 %u\n", dsize);
			return -EINVAL;
		}
		memmove((void *)dtb_tgt, (void *)saddr, dsize);
		printf("rkandroid: dtb 取 second（%u B）-> 0x%lx\n", dsize, dtb_tgt);
		snprintf(cmd, sizeof(cmd), "fdt addr 0x%lx", dtb_tgt);
		run_command(cmd, 0);
		if (!env_get_ulong("rkandroid_keep_optee", 10, 0))
			run_command("fdt rm /firmware/optee", 0);
	} else if (env_get_ulong("fdtcontroladdr", 16, 0) &&
		   !fdt_check_header((void *)env_get_ulong("fdtcontroladdr", 16, 0))) {
		/* 再兜一层：U-Boot 自己那份板级 dtb（和原厂 fdt 0x8300000 同源） */
		ulong ctl = env_get_ulong("fdtcontroladdr", 16, 0);

		dsize = fdt_totalsize((void *)ctl);
		if (!dsize || dtb_tgt + dsize < dtb_tgt) {
			printf("rkandroid: 控制 dtb 长度异常 %u\n", dsize);
			return -EINVAL;
		}
		memmove((void *)dtb_tgt, (void *)ctl, dsize);
		printf("rkandroid: dtb 取 U-Boot 控制 dtb（%u B）-> 0x%lx\n",
		       dsize, dtb_tgt);
		snprintf(cmd, sizeof(cmd), "fdt addr 0x%lx", dtb_tgt);
		run_command(cmd, 0);
		if (!env_get_ulong("rkandroid_keep_optee", 10, 0))
			run_command("fdt rm /firmware/optee", 0);
	} else {
		/*
		 * 这套配置没开 FDT/ATAGS 支持，bootm 走到 fixup 只会打
		 * "FDT and ATAGS support not compiled in" 然后复位，形成重启循环。
		 * 干脆报错，让 boot_system() 继续走它原来的 usb/sata/sd/emmc 顺序。
		 */
		printf("rkandroid: 这个 boot.img 里没有可用的 dtb（ver %u, dtb_size=%u, second=%u, 读到 %u）\n",
		       h->header_version, h->dtb_size, h->second_size, dsize);
		return -ENOENT;
	}

	if (!rkand_disk_is_linux()) {
		rkand_set_args((const char *)h->cmdline);
		{
			const char *ba = env_get("bootargs");
			char ab[512];

			snprintf(ab, sizeof(ab),
				 "%s earlycon=uart8250,mmio32,0xfeb50000,1500000 keep_bootcon ignore_loglevel loglevel=8",
				 ba ? ba : "");
			env_set("bootargs", ab);
		}
	} else {
		/*
		 * 盘上有 rootfs 分区 = Linux 盘：命令行由我们给全。vendor 的
		 * dtb 里 root=PARTUUID 常常是截断的占位值，原厂 U-Boot 会按
		 * parameter 重写它，我们不重写就只能给一份完整的。
		 */
		rkand_linux_args();
	}

	/* 落位自检：内核头 8 个字应该是 1f 20 03 d5 / 2d ac 7f 14 开头，0x38 处是 ARMd */
	if (env_get_ulong("rkandroid_verify", 10, 1)) {
		u32 *kw = (u32 *)kaddr;
		u32 *dw = (u32 *)dtb_tgt;

		printf("rkandroid: verify k=%08x %08x %08x %08x magic@38=%08x dtb=%08x\n",
		       kw[0], kw[1], kw[2], kw[3], kw[14], dw[0]);
		if (env_get_ulong("rkandroid_strict", 10, 0) &&
		    (kw[1] != 0x147fac2d || kw[14] != 0x644d5241)) {
			printf("rkandroid: 内核落位不对，不启动\n");
			return -EINVAL;
		}
	}

	/*
	 * ramdisk 是 Android 的 gzip cpio，没有 uImage/FIT 头，booti 必须用
	 * "addr:len" 的裸格式写法（CONFIG_SUPPORT_RAW_INITRD），否则报
	 * Wrong Ramdisk Image Format。
	 */
	if (h->ramdisk_size)
		snprintf(cmd, sizeof(cmd), "booti 0x%lx 0x%lx:0x%x 0x%lx",
			 kaddr, raddr, h->ramdisk_size, dtb_tgt);
	else
		/* 第二参数必须是 "-"：给 0x0 会让 boot_get_ramdisk 拿 NULL 去
		 * genimg_get_format()，直接 Data abort（far 0x0） */
		snprintf(cmd, sizeof(cmd), "booti 0x%lx - 0x%lx",
			 kaddr, dtb_tgt);
	printf("rkandroid: %s\n", cmd);

	return run_command(cmd, 0) ? -EIO : 0;
}

static int rkand_boot(ulong addr)
{
	const char *mode = env_get("rkandroid_mode");

	if (mode && !strcmp(mode, "bootm"))
		return rkand_boot_bootm(addr);

	return rkand_boot_bsp(addr);
}

/* 按分区名（boot / recovery）装载并启动 */
static int rkand_boot_named(struct blk_desc *desc, ulong addr, const char *name)
{
	u64 off = 0, size = 0;
	int ret;

	ret = rkand_load(desc, name, addr, &off, &size);
	if (ret)
		return ret;

	rkand_print_header(addr);

	return rkand_boot(addr);
}

/*
 * misc 分区开头的 Android BCB（bootloader control block）：
 * command[32] + status[32] + recovery[768]。系统里 `reboot recovery`
 * 或“恢复出厂设置”都是先往这里写 command="boot-recovery"，再复位，
 * 然后由 bootloader 翻译成“起 recovery 分区”。没有这一步，系统自己
 * 想进 recovery 格式化 data 时，复位回来还是起 boot，就死循环。
 */
struct rkand_bcb {
	char command[32];
	char status[32];
	char recovery[768];
};

/*
 * 写 misc BCB：让下一次开机进 recovery 把 data 重新格式化。
 * 网页刷完安卓整包后自动调用，对应原厂刷机工具
 * "刷完先起一次 recovery" 的行为。
 */
int rkand_write_bcb_cmd(struct blk_desc *desc, const char *cmd,
			const char *args)
{
	static u8 raw[1024];
	struct rkand_bcb *bcb = (void *)raw;
	u64 off, size;
	lbaint_t start, cnt;

	if (!rkand_region(desc, "misc", &off, &size)) {
		printf("rkandroid: 找不到 misc 分区，BCB 没写\n");
		return -ENOENT;
	}
	if (size < sizeof(*bcb))
		return -ENOSPC;

	start = off / desc->blksz;
	cnt = (sizeof(*bcb) + desc->blksz - 1) / desc->blksz;
	if (cnt > sizeof(raw) / desc->blksz)
		return -EINVAL;

	memset(raw, 0, sizeof(raw));
	if (cmd)
		snprintf(bcb->command, sizeof(bcb->command), "%s", cmd);
	if (args)
		snprintf(bcb->recovery, sizeof(bcb->recovery), "%s", args);
	if (rkw_write(desc, start, cnt, raw) != cnt)
		return -EIO;

	return 0;
}

/* userdata 里已经有文件系统就不能再让 recovery 去格式化 */
static bool rkand_has_fs(struct blk_desc *desc, const char *name)
{
	static u8 buf[8192];
	u64 off, size;
	lbaint_t start, cnt;
	u32 magic;

	if (!rkand_region(desc, name, &off, &size))
		return false;
	if (!size)	/* userdata 是 grow，长度到盘尾 */
		size = ((u64)desc->lba * desc->blksz) - off;
	if (size < 8192)
		return false;
	if (desc->blksz > sizeof(buf))
		return false;
	start = off / desc->blksz;
	cnt = (4096 + desc->blksz - 1) / desc->blksz;
	if (rkw_read(desc, start, cnt, buf) != cnt)
		return false;
	if ((buf[0x438] | (buf[0x439] << 8)) == 0xEF53)		/* ext4 */
		return true;
	magic = buf[0x400] | ((u32)buf[0x401] << 8) |
		((u32)buf[0x402] << 16) | ((u32)buf[0x403] << 24);
	if (magic == 0xF2F52010)				/* f2fs */
		return true;

	return false;
}

int rkand_wipe_data_bcb(struct blk_desc *desc)
{
	int ret;

	if (rkand_has_fs(desc, "userdata")) {
		printf("rkandroid: userdata 里已有文件系统，不写 wipe 命令\n");
		return 1;
	}

	ret = rkand_write_bcb_cmd(desc, "boot-recovery",
				  "recovery\n--wipe_data\n");

	if (!ret)
		printf("rkandroid: 已写 misc BCB boot-recovery --wipe_data，下次开机进 recovery 搽 data\n");

	return ret;
}

int rkand_clear_bcb(struct blk_desc *desc)
{
	return rkand_write_bcb_cmd(desc, "", NULL);
}

static int rkand_read_bcb(struct blk_desc *desc, struct rkand_bcb *bcb)
{
	static u8 raw[1024];
	u64 off, size;
	lbaint_t start, cnt;

	rkand_region(desc, "misc", &off, &size);
	if (size < sizeof(*bcb))
		return -ENOSPC;
	start = off / desc->blksz;
	cnt = (sizeof(*bcb) + desc->blksz - 1) / desc->blksz;
	if (cnt > sizeof(raw) / desc->blksz)
		return -EINVAL;
	if (rkw_read(desc, start, cnt, raw) != cnt)
		return -EIO;

	memcpy(bcb, raw, sizeof(*bcb));
	bcb->command[sizeof(bcb->command) - 1] = 0;
	bcb->status[sizeof(bcb->status) - 1] = 0;
	bcb->recovery[sizeof(bcb->recovery) - 1] = 0;

	return 0;
}

/*
 * autoboot：给 bootcmd 用的静默入口。
 * 有 GPT 就在 boot 分区找，没有但裸偏移上是 ANDROID! 就顺手补一张 GPT，
 * 都不成立就安静失败，让 bootcmd 继续走原来的 rkdevboot。
 */
/*
 * 已刷进去的 a588（rk3588_u）安卓包的原始布局，取自刷机前盘上的厂商表。
 * 只在这块盘的表被我们 1.x 的误判带偏（super 起点不是 0x225400）时用来还原，
 * 不是通用兜底表：换别的包要先改这里。
 */
#define RKAND_SEED_SUPER	0x225400ULL

static const struct {
	const char *name;
	u64 start;
} rkand_a588_seed[] = {
	{ "security",		0x2000 },
	{ "uboot",		0x4000 },
	{ "trust",		0x6000 },
	{ "misc",		0x8000 },
	{ "dtbo",		0xa000 },
	{ "vbmeta",		0xc000 },
	{ "boot",		0xc800 },
	{ "recovery",		0x4c800 },
	{ "backup",		0x7c800 },
	{ "cache",		0x13c800 },
	{ "metadata",		0x1fc800 },
	{ "frp",		0x21c800 },
	{ "baseparameter",	0x21cc00 },
	{ "logo",		0x21d400 },
	{ "super",		0x225400 },
	{ "userdata",		0x839400 },
};

static int rkand_apply_seed(struct blk_desc *desc)
{
	u64 lba = (u64)desc->lba;
	int i, n = (int)ARRAY_SIZE(rkand_a588_seed);

	if (rkand_a588_seed[n - 1].start >= lba - 34)
		return -ERANGE;

	for (i = 0; i < n; i++) {
		snprintf(rkand_live_names[i], 24, "%s", rkand_a588_seed[i].name);
		rkand_live[i].name = rkand_live_names[i];
		rkand_live[i].start = rkand_a588_seed[i].start;
		rkand_live[i].size =
			(i + 1 < n ? rkand_a588_seed[i + 1].start : lba - 33) -
			rkand_a588_seed[i].start;
	}
	rkand_live_n = n;

	return 0;
}

static bool rkand_wipe_allowed(void)
{
	const char *ver = env_get("ver");
	const char *seen = env_get("rkandroid_wipe_ver");
	ulong n = env_get_ulong("rkandroid_wipe_try", 10, 0);

	/* 换了新的 U-Boot 就重新给 3 次机会，免得一次失败后永久放弃 */
	if (!ver)
		ver = "?";
	if (!seen || strcmp(seen, ver)) {
		n = 0;
		env_set("rkandroid_wipe_ver", ver);
		env_set_ulong("rkandroid_wipe_try", 0);
		env_save();
	}

	if (n >= 3)
		return false;

	env_set_ulong("rkandroid_wipe_try", n + 1);
	env_save();

	return true;
}

/*
 * 这块盘到底是不是安卓布局。
 * 只认分区名，不认裸偏移：Linux 固件（fnos 等）也可能有叫 boot 的分区，
 * 而残留的安卓 boot.img 还可能躺在 0x1900000 上，按偏移判会误判。
 */
bool rkand_disk_is_android(void)
{
	struct blk_desc *desc = rkand_dev();
	u64 o = 0, s = 0;

	if (!desc)
		return false;

	/* 动态分区是安卓 11+ 的硬标志 */
	if (rkand_gpt_lookup(desc, "super", &o, &s))
		return true;
	/* 老布局：misc + userdata 同时存在 */
	if (rkand_gpt_lookup(desc, "misc", &o, &s) &&
	    rkand_gpt_lookup(desc, "userdata", &o, &s))
		return true;
	/* 有 boot 但没有任何安卓标志：当 Linux 盘 */
	if (rkand_gpt_lookup(desc, "boot", &o, &s))
		return false;

	/*
	 * 只要盘上有一张合法 GPT，就说明分区是别人画的（Linux 固件），
	 * 不能拿 0x1900000 处残留的 ANDROID! 当依据 —— 那块区域在
	 * 32 MiB 之前，通常不属于 Linux 镜像的任何分区，刷机也不会覆盖它。
	 */
	if (rkand_gpt_any(desc))
		return false;

	/* 真的没有分区表时才退回裸偏移探测 */
	return rkand_has_android(desc);
}

static int rkand_autoboot(bool verbose)
{
	struct blk_desc *desc = rkand_dev();
	ulong addr = env_get_ulong("rkandroid_load", 16, RKAND_LOAD);
	static struct rkand_bcb bcb;
	u64 uoff_d = 0, usz_d = 0;
	const char *next;
	int ret;

	if (!desc)
		return -ENODEV;

	/*
	 * 非安卓盘（比如刷了 fnos）：绝不按安卓存档碰分区表，
	 * 直接返回让 rkdevboot 走 bootflow 扫描 Linux 启动文件。
	 */
	if (!rkand_disk_is_android()) {
		printf("rkandroid: 盘上不是安卓布局，不碰分区表，转 Linux 启动\n");
		return -ENOENT;
	}

	/*
	 * 盘上完全没有 GPT 时（全新 eMMC）才按编译期的布局补一张；已经有 GPT
	 * 就绝不动它 —— 分区布局以 update.img 自带的 parameter.txt 为准，网页
	 * 刷机时会连同数据一起重写，这样换包（rk3588_u / rk3588_box）也不会错位。
	 */
	/*
	 * 只在“按名字找不到 boot 分区”时才补表。原先用 rkand_gpt_any() 做结构自检，
	 * last_usable 差一两个扇区就判无效，然后把整张表按内置的 box 布局覆盖掉。
	 * 换 rk3588_u(a588) 包时 super 会被搬走 0x20000 扇区，安卓直接崩。
	 * 布局一律以盘上 GPT 为准。
	 */
	{
		u64 boff = 0, bsz = 0;

		rkand_live_n = 0;
		if (!rkand_layout_load(desc)) {
			u64 uo = 0, us = 0;
			bool gpt_ok = rkand_gpt_any(desc);
			bool has_ud = rkand_gpt_lookup(desc, "userdata", &uo, &us);

			rkand_ensure_userdata(desc);
			printf("rkandroid: 盘上有刷机布局存档（%d 个分区），盘上 GPT %s，%s userdata\n",
			       rkand_live_n, gpt_ok ? "自检通过" : "自检不过",
			       has_ud ? "有" : "缺");

			if (gpt_ok && has_ud) {
				if (!rkand_gpt_same(desc))
					printf("rkandroid: GPT 与存档略有差异，以盘上为准\n");
			} else {
				printf("rkandroid: 按布局存档重写 GPT\n");
				rkand_write_probe(desc);
				rkand_write_gpt_tbl(desc, rkand_live, rkand_live_n, true);
				rkand_dump_hdr(desc);
				if (rkand_gpt_any(desc) &&
				    rkand_gpt_lookup(desc, "userdata", &uo, &us))
					printf("rkandroid: GPT 已按存档重写，%d 个分区，含 userdata\n",
					       rkand_live_n);
				else
					printf("rkandroid: 写完读回不对（%s），盘上还是旧表\n",
					       rkand_gpt_why);
			}
		} else if (rkand_gpt_lookup(desc, "boot", &boff, &bsz)) {
			u64 so = 0, ss = 0;
			bool sok = rkand_gpt_lookup(desc, "super", &so, &ss) &&
				   so == RKAND_SEED_SUPER;

			if (!sok && rkand_is_android(desc, RKAND_BOOT_OFF, addr) &&
			    !rkand_apply_seed(desc)) {
				printf("rkandroid: 盘上表 super@0x%llx 与 a588 包（0x%llx）不符，按包布局重写\n",
				       so, (u64)RKAND_SEED_SUPER);
				rkand_write_probe(desc);
				rkand_write_gpt_tbl(desc, rkand_live, rkand_live_n, true);
				if (rkand_gpt_any(desc) &&
				    rkand_gpt_lookup(desc, "super", &so, &ss) &&
				    so == RKAND_SEED_SUPER) {
					printf("rkandroid: GPT 已按包布局重写（%d 个分区）\n",
					       rkand_live_n);
					rkand_layout_save(desc);
				} else {
					printf("rkandroid: 重写后 super 还是 0x%llx（%s）\n",
					       so, rkand_gpt_why);
				}
			} else if (!rkand_gpt_any(desc)) {
				printf("rkandroid: GPT 结构自检没过（%s），先修一下\n",
				       rkand_gpt_why);
				rkand_write_probe(desc);
				rkand_gpt_fix_crc(desc);
				if (!rkand_gpt_any(desc) &&
				    !rkand_gpt_normalize(desc) && rkand_gpt_any(desc))
					printf("rkandroid: GPT 已按盘上分区重建，内核这次能认出分区表\n");
				else if (rkand_gpt_any(desc))
					printf("rkandroid: GPT 已修好，内核这次能认出分区表\n");
				else
					printf("rkandroid: GPT 修不动（%s），按盘上布局硬着走\n",
					       rkand_gpt_why);
			}
		} else {
			printf("rkandroid: 盘上找不到 boot 分区，按内置布局补 GPT\n");
			if (rkand_is_android(desc, RKAND_BOOT_OFF, addr)) {
				if (!rkand_write_gpt(desc, verbose))
					desc = rkand_dev();
				if (!desc)
					return -ENODEV;
			} else if (verbose) {
				printf("rkandroid: 盘上没有 GPT，也没有安卓 boot，先不写\n");
			}
		}
	}

	if (!env_get("rkandroid_manual")) {
		const char *ka = env_get("kernel_addr_r");
		const char *fa = env_get("fdt_addr_r");
		const char *ra = env_get("ramdisk_addr_r");
		const char *ba;

		/*
		 * 无 ramdisk 的 boot.img 是 RK Linux 内核：android 原生流程会把
		 * vendor dtb 的 /chosen/bootargs 一起拼进来，而那份里 root=PARTUUID
		 * 是截断的（614e0000-0000），最终内核拿到的就是残缺值。这种包改走
		 * 自己的 booti：dtb 我们指定，/chosen/bootargs 由 booti 的 fixup
		 * 覆盖成完整命令行。
		 */
		if (rkand_disk_is_linux()) {
			u64 boff = 0, bsz = 0;

			/* 原生流程自己会去读 boot 分区，我们走手工路径就得自己读，
			 * 否则 addr 里是上一轮残留，头部一解析就飞 */
			ret = rkand_load(desc, "boot", addr, &boff, &bsz);
			if (!ret) {
				printf("rkandroid: 盘上有 rootfs 分区（Linux 系统），走手工 booti 接管 bootargs\n");
				ret = rkand_boot_bsp(addr);
				if (!ret)
					return 0;
				printf("rkandroid: 手工 Linux 启动失败 %d，回退原生流程\n", ret);
			} else {
				printf("rkandroid: 读 boot 分区失败 %d，回退原生流程\n", ret);
			}
		}

		if (rkand_disk_is_linux()) {
			/*
			 * Linux 包的 boot.img cmdline 是空的（或者被截断），root=
			 * 得我们提前塞进去，否则内核到 VFS 就 panic。
			 */
			rkand_add_root();
			/*
			 * 调 Linux 早期启动用的那组参数，只对 Linux 盘生效：
			 * 安卓包一条都不加，保持原厂 cmdline 原样（panic=-1、
			 * ignore_loglevel 这类会改变安卓的崩溃/日志行为）。
			 */
			if (env_get_ulong("rkandroid_debug", 10, 0))
				env_update("bootargs",
					   "nokaslr earlycon=uart8250,mmio32,0xfeb50000,1500000 "
					   "keep_bootcon ignore_loglevel loglevel=8 panic=-1");
		} else {
			printf("rkandroid: 安卓包，bootargs 交给原厂流程，我们不加料\n");
		}
		ba = env_get("bootargs");

		printf("rkandroid: 原生启动 kernel=%s fdt=%s ramdisk=%s\n",
		       ka ? ka : "-", fa ? fa : "-", ra ? ra : "-");
		printf("rkandroid: bootargs=\"%s\"\n", ba ? ba : "");
		/*
		 * 加载地址跟原厂一致用 kernel_addr_r(0x00400000)：
		 * 0x20000000 起是 DT 里的 cma(512MB)，内核 Image 落在 CMA
		 * 里会在早期 mm 初始化时被自己踩掉，静默重启。
		 */
		ret = android_bootloader_boot_flow(desc,
				env_get_ulong("kernel_addr_r", 16, 0x00400000UL));
		printf("rkandroid: 原生流程返回 %d\n", ret);
		if (!ret)
			return 0;
		printf("rkandroid: 原生流程失败，回退手工路径\n");
	}

	/* 一次性入口：setenv rkandroid_next recovery; saveenv 之后这一次进 recovery */
	next = env_get("rkandroid_next");
	if (next && *next) {
		printf("rkandroid: rkandroid_next=%s，本次按它启动\n", next);
		env_set("rkandroid_next", "");
		if (!strcmp(next, "recovery")) {
			if (!rkand_boot_named(desc, addr, "recovery"))
				return 0;
			printf("rkandroid: recovery 起不来，回退正常启动\n");
		}
	}

	/* Android 自己要求进 recovery（首次格式化 data、恢复出厂、OTA 都是这条路） */
	if (!rkand_read_bcb(desc, &bcb)) {
		if (!strncmp(bcb.command, "boot-recovery", 13)) {
			printf("rkandroid: misc 命令 \"%s\" %s%s → 起 recovery\n",
			       bcb.command, bcb.recovery[0] ? "参数 \"" : "",
			       bcb.recovery);
			if (!rkand_boot_named(desc, addr, "recovery"))
				return 0;
			printf("rkandroid: recovery 区起不来，清掉 misc 命令后回退正常启动\n");
			rkand_clear_bcb(desc);
		} else if (bcb.command[0] && env_get("rkandroid_debug")) {
			printf("rkandroid: misc 命令 \"%s\"（不认识，忽略）\n",
			       bcb.command);
		}
	}

	/*
	 * misc 里没命令、userdata 又连文件系统都没有：
	 * 刚刷完机的第一次开机就是这个状态，先起 recovery 把 data 格式化一次。
	 */
	printf("rkandroid: fs check: userdata=%d metadata=%d\n",
	       rkand_has_fs(desc, "userdata"), rkand_has_fs(desc, "metadata"));
	if (!rkand_region(desc, "userdata", &uoff_d, &usz_d))
		printf("rkandroid: 找不到 userdata 分区，不做擦除\n");
	else if (rkand_has_fs(desc, "userdata") &&
		 rkand_has_fs(desc, "metadata"))
		printf("rkandroid: userdata（@0x%llx）已有文件系统，不再格式化\n",
		       uoff_d);
	else {
		u64 uoff = 0, usz = 0;
		int rg, wa, bw;

		rg = rkand_region(desc, "userdata", &uoff, &usz);
		wa = rkand_wipe_allowed();
		printf("rkandroid: wipe: region=%d usz=0x%llx allow=%d\n",
		       rg, usz, wa);
		if (!wa) {
			printf("rkandroid: wipe 计数已用完，正常启动\n");
		} else {
			bw = rkand_write_bcb_cmd(desc, "boot-recovery",
						 "recovery\n--wipe_data\n");
			printf("rkandroid: bcb write=%d\n", bw);
			if (!bw) {
				printf("rkandroid: 先起 recovery 格式化 data/metadata\n");
				if (!env_get("rkandroid_manual")) {
					/* BCB 保留，下面原生流程自己读 misc 进 recovery */
				} else if (!rkand_boot_named(desc, addr, "recovery")) {
					return 0;
				} else {
					printf("rkandroid: recovery 起不来，清掉命令继续启动\n");
					rkand_clear_bcb(desc);
				}
			}
		}
	}

	ret = rkand_boot_named(desc, addr, "boot");
	if (ret)
		return ret;

	return 0;
}

static int do_rkandroid(struct cmd_tbl *cmdtp, int flag, int argc,
			char *const argv[])
{
	const char *sub = argc > 1 ? argv[1] : "boot";
	ulong addr = env_get_ulong("rkandroid_load", 16, RKAND_LOAD);
	const char *name = "boot";
	bool info_only = false;
	struct blk_desc *desc;
	u64 off = 0, size = 0;
	int ret;

	if (!strcmp(sub, "autoboot"))
		return rkand_autoboot(false) ? CMD_RET_FAILURE
					     : CMD_RET_SUCCESS;

	desc = rkand_dev();
	if (!desc) {
		printf("rkandroid: 找不到块设备\n");
		return CMD_RET_FAILURE;
	}

	if (!strcmp(sub, "gpt")) {
		/* rkandroid gpt [name:start:size,...] —— 不带参数就用编译期静态表 */
		if (argc > 2)
			return rkand_apply_layout(desc, argv[2]) ? CMD_RET_FAILURE
							       : CMD_RET_SUCCESS;

		return rkand_write_gpt(desc, true) ? CMD_RET_FAILURE
						   : CMD_RET_SUCCESS;
	}

	if (!strcmp(sub, "recovery")) {
		name = "recovery";
	} else if (!strcmp(sub, "info")) {
		info_only = true;
	} else if (!strcmp(sub, "recovery-info")) {
		name = "recovery";
		info_only = true;
	} else if (strcmp(sub, "boot")) {
		return CMD_RET_USAGE;
	}

	ret = rkand_load(desc, name, addr, &off, &size);
	if (ret)
		return CMD_RET_FAILURE;

	rkand_print_header(addr);

	if (info_only) {
		printf("rkandroid: dtb_size=%u（此版本无 dtb 内容列表）\n",
		       ((const struct andr_img_hdr *)addr)->dtb_size);
		return CMD_RET_SUCCESS;
	}

	return rkand_boot(addr) ? CMD_RET_FAILURE : CMD_RET_SUCCESS;
}

U_BOOT_CMD(rkandroid, 3, 0, do_rkandroid,
	   "boot Android from eMMC (rkweb companion)",
	   "rkandroid          - 读 boot 分区、摆位、booti\n"
	   "rkandroid recovery - 从 recovery 分区起 Android recovery（刷完机格式化 data 用）\n"
	   "rkandroid info     - 只打印 boot.img 头与 dtb 列表\n"
	   "rkandroid recovery-info - 同上，但看的是 recovery 分区\n"
	   "rkandroid gpt      - 按 parameter.txt 布局写 GPT（一次性）\n"
	   "rkandroid gpt name:start:size,... - 按给定布局写 GPT（扇区、十六进制）\n"
	   "rkandroid autoboot - 静默探测（给 bootcmd 用）\n"
	   "env: rkandroid_load / rkandroid_boot_off / rkandroid_boot_size /\n"
	   "     rkandroid_recovery_off / rkandroid_recovery_size / rkandroid_next /\n"
	   "     rkandroid_args（覆盖默认 androidboot.*）");

/* ------------------------------------------------------------------ */
/*
 * 按名字查 GPT 里的分区号（1 起），找不到返回 0。
 */
static int rkand_gpt_partno(struct blk_desc *desc, const char *name)
{
	static u8 ents[128 * 128] __attribute__((aligned(64)));
	u8 hdr[512];
	u64 ent_lba;
	lbaint_t cnt = (128 * 128) / desc->blksz;
	int i, k;

	if (rkw_read(desc, 1, 1, hdr) != 1)
		return 0;
	if (memcmp(hdr, "EFI PART", 8))
		return 0;
	ent_lba = rkand_le64(hdr + 72);
	if (!ent_lba || ent_lba >= (u64)desc->lba)
		return 0;
	if (rkw_read(desc, ent_lba, cnt, ents) != cnt)
		return 0;

	for (i = 0; i < 128; i++) {
		u8 *e = ents + i * 128;
		char nm[37];

		for (k = 0; k < 16; k++) {
			if (e[k])
				break;
		}
		if (k == 16)		/* type guid 全 0：空项 */
			continue;

		memset(nm, 0, sizeof(nm));
		for (k = 0; k < 36; k++) {
			u16 ch = (u16)(e[56 + k * 2] | (e[56 + k * 2 + 1] << 8));

			if (!ch)
				break;
			nm[k] = (char)ch;
		}
		if (!strcasecmp(nm, name))
			return i + 1;
	}

	return 0;
}

/*
 * 通用 Linux 启动（fnos / Radxa / Armbian 那套 boot.scr 镜像）。
 *
 * 这类 boot.cmd 里写死了：setenv load_addr "0x9000000"
 * 而 0x08400000 - 0x09400000 是 preloader/BL31 在 DRAM 34MiB 处留的
 * tos_param 里公布的 OP-TEE 保留区（tee_mem.flags=1），U-Boot 自己算
 * DRAM bank 时就把它挖掉了（arch/arm/mach-rockchip/param.c 的
 * param_parse_optee_mem），TZC 也不允许非安全态访问 —— 往那里 load
 * 立刻 "Exception from SError interrupt"，整个 U-Boot 直接死。
 *
 * 所以这里不跑它的脚本，按同样的流程自己走一遍，地址全部落在安全区：
 *   1. 读 BOOT 分区根目录的 fnEnv.txt 并 env import（拿 kernelfile/fdtfile）；
 *   2. 内核 -> kernel_addr_r(0x00400000)，initrd -> ramdisk_addr_r(0x0a200000)，
 *      dtb -> fdt_addr_r(0x08300000)，中间文件用 0x0c000000 暂存；
 *   3. 用 rootfs 分区的 PARTUUID 组 bootargs，booti 下去。
 */
#define RKL_SCRATCH	0x0c000000UL

int rkand_boot_linux(void)
{
	struct blk_desc *desc = rkand_dev();
	const char *kfile, *dfile, *ifile;
	ulong kaddr, raddr, faddr, ksize = 0, dsize = 0;
	char cmd[420], bootargs[640], rdarg[32] = "-";
	char rootuuid[80] = "";
	int pnum, rpnum;

	if (!desc)
		return -ENODEV;

	kaddr = env_get_ulong("kernel_addr_r", 16, 0x00400000UL);
	raddr = env_get_ulong("ramdisk_addr_r", 16, 0x0a200000UL);
	faddr = env_get_ulong("fdt_addr_r", 16, 0x08300000UL);

	pnum = rkand_gpt_partno(desc, "BOOT");
	if (!pnum)
		pnum = rkand_gpt_partno(desc, "boot");
	if (!pnum)
		pnum = 1;
	rpnum = rkand_gpt_partno(desc, "rootfs");
	if (!rpnum)
		rpnum = pnum + 1;

	printf("rklinux: BOOT=mmc 0:%d rootfs=mmc 0:%d kernel=0x%lx dtb=0x%lx ramdisk=0x%lx\n",
	       pnum, rpnum, kaddr, faddr, raddr);

	/* 镜像自带变量表：kernelfile / fdtfile / initrdfile / extraargs */
	snprintf(cmd, sizeof(cmd), "load mmc 0:%d 0x%lx /fnEnv.txt", pnum, RKL_SCRATCH);
	if (!run_command(cmd, 0)) {
		snprintf(cmd, sizeof(cmd), "env import -t 0x%lx ${filesize}", RKL_SCRATCH);
		run_command(cmd, 0);
		printf("rklinux: 已导入 /fnEnv.txt\n");
	}

	kfile = env_get("kernelfile");
	dfile = env_get("fdtfile");
	ifile = env_get("initrdfile");
	if (!kfile || !*kfile)
		kfile = "vmlinuz";
	if (!dfile || !*dfile)
		dfile = "rockchip/rk3588s-rock-5c.dtb";

	/* 内核 */
	snprintf(cmd, sizeof(cmd), "load mmc 0:%d 0x%lx %s%s", pnum, kaddr,
		 kfile[0] == '/' ? "" : "/", kfile);
	if (run_command(cmd, 0)) {
		printf("rklinux: 读内核 %s 失败\n", kfile);
		return -ENOENT;
	}
	ksize = env_get_ulong("filesize", 16, 0);
	rkw_dma_inval((void *)kaddr, 0x100);
	if (*(u32 *)(kaddr + 0x38) != 0x644d5241) {
		printf("rklinux: 内核头 0x%08x / @38 0x%08x 不像 arm64 Image\n",
		       *(u32 *)kaddr, *(u32 *)(kaddr + 0x38));
		if ((*(u32 *)kaddr & 0xffffU) == 0x8b1fU)
			printf("rklinux: 这是 gzip，booti 得配 kernel_comp_addr_r\n");
	}
	printf("rklinux: 内核 %lu 字节 -> 0x%lx\n", ksize, kaddr);

	/* initrd：fnos 这颗没带，其它发行版有就一起装 */
	if (ifile && *ifile) {
		snprintf(cmd, sizeof(cmd), "load mmc 0:%d 0x%lx %s%s", pnum, raddr,
			 ifile[0] == '/' ? "" : "/", ifile);
		if (!run_command(cmd, 0)) {
			snprintf(rdarg, sizeof(rdarg), "0x%lx", raddr);
			printf("rklinux: initrd %lu 字节 -> 0x%lx\n",
			       env_get_ulong("filesize", 16, 0), raddr);
		}
	}

	/* dtb */
	snprintf(cmd, sizeof(cmd), "load mmc 0:%d 0x%lx /dtb/%s", pnum, faddr, dfile);
	if (run_command(cmd, 0)) {
		printf("rklinux: 读 dtb /dtb/%s 失败\n", dfile);
		return -ENOENT;
	}
	dsize = env_get_ulong("filesize", 16, 0);
	rkw_dma_inval((void *)faddr, 0x100);
	printf("rklinux: dtb %lu 字节 -> 0x%lx magic=0x%08x\n",
	       dsize, faddr, *(u32 *)faddr);

	/* 和镜像自带脚本一样，先把这个 fdt 设为工作树并留出 fixup 空间 */
	snprintf(cmd, sizeof(cmd), "fdt addr 0x%lx", faddr);
	run_command(cmd, 0);
	run_command("fdt resize 65536", 0);

	/* rootfs 分区的 PARTUUID */
	snprintf(cmd, sizeof(cmd), "part uuid mmc 0:%d rootuuid", rpnum);
	if (!run_command(cmd, 0)) {
		const char *u = env_get("rootuuid");

		if (u && *u)
			snprintf(rootuuid, sizeof(rootuuid), "PARTUUID=%s", u);
	}
	if (!rootuuid[0])
		snprintf(rootuuid, sizeof(rootuuid), "/dev/mmcblk0p%d", rpnum);

	snprintf(bootargs, sizeof(bootargs),
		 "earlycon=uart8250,mmio32,0xfeb50000,1500000 "
		 "console=ttyS2,1500000 console=tty1 "
		 "root=%s rootwait ro loglevel=7", rootuuid);
	env_set("bootargs", bootargs);
	printf("rklinux: bootargs=\"%s\"\n", bootargs);

	snprintf(cmd, sizeof(cmd), "booti 0x%lx %s 0x%lx", kaddr, rdarg, faddr);
	printf("rklinux: %s\n", cmd);
	run_command(cmd, 0);

	return -EIO;
}

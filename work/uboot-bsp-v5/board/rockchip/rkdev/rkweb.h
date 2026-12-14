/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * rkweb - in-U-Boot HTTP flasher for Rockchip boards.
 *
 * The board boots straight into U-Boot, brings up the on-board Ethernet
 * controller, serves one small page and accepts a raw firmware stream that
 * is written to a block device.  No Linux, no initramfs.
 */

#ifndef __RKWEB_H__
#define __RKWEB_H__

#include <blk.h>
#include <dm/ofnode.h>
#include <dm/uclass-id.h>
#include <linux/types.h>
#include <net.h>
#include <net-lwip.h>
#include <u-boot/sha256.h>

#define RKWEB_VERSION		"5.2"

#define RKWEB_MAX_TARGETS	8
#define RKWEB_MAX_CONN		6
#define RKWEB_HDR_MAX		4096
#define RKWEB_DHCP_TRIES	5
#define RKWEB_RESP_MAX		4096
#define RKWEB_TYPE_MAX		4
#define RKWEB_TYPE_LEN		8
#define RKWEB_ID_LEN		16
#define RKWEB_REGION_MAX	8
#define RKWEB_SKIP_MAX		40
#define RKWEB_SEG_MAX		24

struct rkweb_seg {
	u64 file_off;		/* update.img 里的数据起点 */
	u64 size;		/* 本段长度 */
	u64 dev_off;		/* 目标设备上的写入偏移 */
};

/* Default write window, overridden by the DT "window" property. */
#define RKWEB_WIN_DEFAULT	(4 * 1024 * 1024)
#define RKWEB_WIN_MIN		(64 * 1024)
#define RKWEB_WIN_MAX		(8 * 1024 * 1024)

struct rkweb_region {
	u64 off;
	u64 len;
	const char *name;
};

struct rkweb_target {
	const char *type;
	enum uclass_id cls;
	int devnum;
	struct blk_desc *desc;
	u64 bytes;
	bool ro;
	char id[RKWEB_ID_LEN];
	char label[48];
	char pname[RKWEB_ID_LEN];	/* 父设备名，排查重复注册用 */
};

struct rkweb_job {
	bool active;
	bool abort;
	bool failed;
	bool has_sha;
	bool do_sha;
	bool verify;
	bool preserve;
	int tgt;
	struct blk_desc *desc;
	u64 offset;
	u64 size;
	u64 got;
	u64 written;
	u64 skipped;
	u32 win_sz;
	u32 win_len;
	u8 *win;
	u8 *bak;
	sha256_context sha;
	u8 want[SHA256_SUM_LEN];
	u8 digest[SHA256_SUM_LEN];
	char err[384];
	ulong start_ms;
	ulong io_ms;
	u64 feeds;
	/* 写 uboot 前备份的 GPT 头部，写完回写 */
	bool keepgpt;
	u8 *gptbak;
	/* 本次作业显式指定的保留区间（优先于 DT 的保护区） */
	int nskip;
	u64 skip_off[RKWEB_SKIP_MAX];
	u64 skip_len[RKWEB_SKIP_MAX];
	/* update.img 散列写入：按段把文件区间映射到设备偏移 */
	int nseg;
	int cur_seg;
	u64 win_dev;
	struct rkweb_seg seg[RKWEB_SEG_MAX];
};

struct rkweb {
	bool running;
	int port;
	int idle_timeout_ms;
	bool default_on;
	bool allow_full;
	u32 win_sz;
	struct netif *netif;
	struct udevice *eth;
	struct tcp_pcb *listen;
	int ntgt;
	struct rkweb_target tgt[RKWEB_MAX_TARGETS];
	int self;
	char self_id[RKWEB_ID_LEN];
	int ntype;
	char type[RKWEB_TYPE_MAX][RKWEB_TYPE_LEN];
	char address[16];
	char netmask[16];
	char gateway[16];
	char ip[16];
	int nregions;
	struct rkweb_region region[RKWEB_REGION_MAX];
	ulong last_activity;
	ulong poweroff_at;
	ulong rx_bytes;
	ulong rx_pkts;
	ulong rx_poll;
	ulong reboot_at;
	int reboot_mode;	/* 0 = 普通重启, 1 = 重启到 Maskrom */
	ulong boot_at;		/* 到点后按 boot_id 直接引导，不等重启 */
	char boot_id[RKWEB_ID_LEN];
};

/* 分区导出：一次只驻留一个窗口，由 HTTP 层按需拉取 */
struct rkweb_dump {
	bool active;
	struct blk_desc *desc;
	u64 off;
	u64 size;
	u64 got;
	u32 seq;
	u32 win;
	u32 len;
	u32 pos;
	u8 *buf;
	/* 最近一次发送时的窗口/队列快照，供 /api/dumpstat 排查 */
	u32 dbg_wnd;
	u32 dbg_inflight;
	u32 dbg_sndbuf;
	u32 dbg_qlen;
	u32 dbg_limit;
};

extern struct rkweb g_rkweb;
extern struct rkweb_job g_job;
extern struct rkweb_dump g_dump;

/* rkandroid.c */
int rkand_boot_linux(void);
bool rkand_disk_is_android(void);

/* rkdev.c */
void rkdev_boot_target(const char *id);
/* USB 5V rail 重新拉高（usb stop/start 之后会掉电） */
void rkweb_usb_vbus_refresh(void);
/* 启动顺序里认得的接口类，rkweb_http.c 校验 /api/settings?order= 用 */
extern const char *const rkdev_boot_classes[];
extern const int rkdev_boot_nclasses;

/* rkweb.c */
void rkweb_log(const char *fmt, ...);
void rkweb_touch(void);
int rkweb_serve(void);
/* 开机网络魔术包：监听 UDP 广播 RKWEB1，收到返回 1 */
int rkweb_magic_listen(ulong timeout_ms);
/* 命中的启动项：web/mmc1/mmc0/usb/nvme/scsi；未命中返回 NULL */
const char *rkweb_magic_command(void);

/* rkweb_fb.c */
void rkweb_fb_init(void);
void rkweb_fb_off(void);
void rkweb_fb_show(const char *title, const char *l1, const char *l2,
		   const char *l3);
void rkweb_fb_menu(const char *title, const char *const *items, int n,
		   int sel, const char *hint);

/* rkweb_target.c */
void rkweb_target_scan(const char *only);
int rkweb_target_index(const char *id);
int rkand_gpt_list(struct blk_desc *desc, char *buf, int len);
struct blk_desc *rkweb_target_desc(int idx);
bool rkweb_region_hit(u64 off, u64 len);
bool rkweb_region_next(u64 from, u64 end, u64 *start, u64 *stop);
int rkweb_targets_json(char *buf, int len);
unsigned long rkweb_ram_mb(void);

/* rkweb_write.c */
int rkweb_job_begin(int tgt, u64 offset, u64 size, bool preserve,
		    const u8 *sha, bool verify);
int rkweb_job_set_skip(const char *spec);
/* 备份盘头 34 个扇区（MBR+GPT 主表），作业结束时回写 */
int rkweb_job_keep_gpt(bool on);
int rkweb_job_set_segments(const char *spec);
int rkweb_job_push(const u8 *buf, u32 len);
int rkweb_job_end(void);
void rkweb_job_drop(void);
int rkweb_job_json(char *buf, int len);

/* rkweb_dump.c */
bool rkweb_dump_busy(void);
int rkweb_dump_start(struct blk_desc *desc, u64 off, u64 size);
int rkweb_dump_next(u8 **buf, u32 *len);
void rkweb_dump_stop(void);

/* rkweb_http.c */
int rkweb_http_bind(void);
void rkweb_http_unbind(void);
void rkweb_http_poll(void);

#endif /* __RKWEB_H__ */

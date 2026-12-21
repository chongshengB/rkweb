// SPDX-License-Identifier: GPL-2.0+
/*
 * rkweb - in-U-Boot HTTP flasher for Rockchip boards.
 *
 * "rkweb" runs entirely inside U-Boot: it brings up the on-board Ethernet,
 * starts a tiny HTTP server on the lwIP raw API and lets a browser pick one
 * of the attached block devices and stream a firmware image into it.
 *
 * Board differences are expressed in the device tree, see
 * Documentation/rkweb.txt in this project for the rkdev,web binding.
 */

#include <command.h>
#include <console.h>
#include <dm.h>
#include <dm/device.h>
#include <dm/uclass.h>
#include <env.h>
#include <malloc.h>
#include <mmc.h>
#include <net.h>
#include <watchdog.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <dm/ofnode.h>
#include <linux/kernel.h>
#include <linux/libfdt.h>
#include <asm/global_data.h>
#include <time.h>
#include <sysreset.h>
#include <lwip/err.h>
#include <lwip/ip4_addr.h>
#include <lwip/netif.h>
#include <lwip/pbuf.h>
#include <lwip/timeouts.h>
#include <lwip/udp.h>
#include <vsprintf.h>

#include "rkweb.h"
#include "rkweb_layout.h"

/*
 * SMDT MCU watchdog keep-alive.  On boards with the STM8S00K3 companion MCU
 * (CONFIG_SMDT_MCU) the driver provides the strong symbol; everywhere else
 * this weak no-op is used so long web-flash sessions do not fail to link.
 */
void __weak smdtmcu_feed(void) { }

static ulong mcu_feed_at;

struct rkweb g_rkweb;
struct rkweb_job g_job;

static const struct rkweb_region default_regions[] = RKWEB_DEFAULT_REGIONS;

/* optional command line override: rkweb [ip] [mask] [gw] */
static char cli_addr[16];
static char cli_mask[16];
static char cli_gw[16];

void rkweb_log(const char *fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	vprintf(fmt, args);
	va_end(args);
}

void rkweb_touch(void)
{
	g_rkweb.last_activity = get_timer(0);
}

static void rkweb_copy(char *dst, int len, const char *src)
{
	if (!src) {
		dst[0] = 0;
		return;
	}
	strncpy(dst, src, len - 1);
	dst[len - 1] = 0;
}

/* "mmc0" -> type "mmc", devnum 0 */
static void rkweb_parse_id(const char *id, char *type, int *devnum)
{
	int n = 0;

	while (*id && !(*id >= '0' && *id <= '9')) {
		if (n < RKWEB_TYPE_LEN - 1)
			type[n++] = *id;
		id++;
	}
	type[n] = 0;
	*devnum = simple_strtoul(id, NULL, 10);
}

static void rkweb_dt_config(struct rkweb *w)
{
	ofnode node;
	const char *str, *env_allow;
	u32 val;
	int count, i, size;

	/* 自检：control FDT 到底是哪一份、完不完整 */
	printf("rkweb: fdt @%p magic=%08x size=%u\n",
	       gd->fdt_blob,
	       gd->fdt_blob ? *(const u32 *)gd->fdt_blob : 0,
	       gd->fdt_blob ? fdt_totalsize(gd->fdt_blob) : 0);

	/* defaults, used when the DT node is absent */
	w->port = 80;
	w->idle_timeout_ms = 0;
	w->win_sz = RKWEB_WIN_DEFAULT;
	w->default_on = true;
	/* 默认允许整段覆盖：是否保留当前 U-Boot 完全由网页上的开关决定。
	 * DT 里的 allow-full-write 不再是前提，env rkweb_allow_full=0 可强制关。 */
	w->allow_full = true;
	w->nregions = ARRAY_SIZE(default_regions);
	for (i = 0; i < w->nregions; i++)
		w->region[i] = default_regions[i];
	rkweb_copy(w->self_id, sizeof(w->self_id), RKWEB_SELF_ID);

	w->ntype = 4;
	rkweb_copy(w->type[0], RKWEB_TYPE_LEN, "mmc");
	rkweb_copy(w->type[1], RKWEB_TYPE_LEN, "nvme");
	rkweb_copy(w->type[2], RKWEB_TYPE_LEN, "scsi");
	rkweb_copy(w->type[3], RKWEB_TYPE_LEN, "usb");

	if (cli_addr[0])
		rkweb_copy(w->address, sizeof(w->address), cli_addr);
	if (cli_mask[0])
		rkweb_copy(w->netmask, sizeof(w->netmask), cli_mask);
	if (cli_gw[0])
		rkweb_copy(w->gateway, sizeof(w->gateway), cli_gw);

	node = ofnode_by_compatible(ofnode_null(), "rkdev,web");
	if (!ofnode_valid(node)) {
		ofnode sub;
		int n = 0;

		printf("rkweb: no rkdev,web node, using build defaults\n");
		printf("rkweb: fdt root children:");
		ofnode_for_each_subnode(sub, ofnode_root()) {
			printf(" %s", ofnode_get_name(sub));
			if (++n >= 24) {
				printf(" ...");
				break;
			}
		}
		printf("\n");
		goto out;
	}
	printf("rkweb: DT node %s\n", ofnode_get_name(node));

	if (!ofnode_read_u32(node, "port", &val) && val && val < 65536)
		w->port = val;
	if (!ofnode_read_u32(node, "idle-timeout-ms", &val))
		w->idle_timeout_ms = val;
	if (!ofnode_read_u32(node, "window", &val))
		w->win_sz = val;
	if (ofnode_read_bool(node, "default-on"))
		w->default_on = true;
	if (ofnode_read_bool(node, "no-default-on"))
		w->default_on = false;
	if (ofnode_read_bool(node, "allow-full-write"))
		w->allow_full = true;

	str = ofnode_read_string(node, "self");
	if (str)
		rkweb_copy(w->self_id, sizeof(w->self_id), str);
	str = ofnode_read_string(node, "address");
	if (str)
		rkweb_copy(w->address, sizeof(w->address), str);
	str = ofnode_read_string(node, "netmask");
	if (str)
		rkweb_copy(w->netmask, sizeof(w->netmask), str);
	str = ofnode_read_string(node, "gateway");
	if (str)
		rkweb_copy(w->gateway, sizeof(w->gateway), str);

	count = ofnode_read_string_count(node, "targets");
	if (count > 0) {
		w->ntype = 0;
		for (i = 0; i < count && i < RKWEB_TYPE_MAX; i++) {
			char id[RKWEB_ID_LEN];
			char type[RKWEB_TYPE_LEN];
			int devnum;

			if (ofnode_read_string_index(node, "targets", i, &str))
				continue;
			rkweb_copy(id, sizeof(id), str);
			rkweb_parse_id(id, type, &devnum);
			rkweb_copy(w->type[w->ntype], RKWEB_TYPE_LEN, type);
			w->ntype++;
		}
	}

	size = ofnode_read_size(node, "protect");
	if (size >= 8) {
		u32 cells[RKWEB_REGION_MAX * 2];
		int pairs = size / 8;

		if (pairs > RKWEB_REGION_MAX)
			pairs = RKWEB_REGION_MAX;
		if (ofnode_read_u32_array(node, "protect", cells, pairs * 2))
			goto out;
		w->nregions = pairs;
		for (i = 0; i < pairs; i++) {
			w->region[i].off = cells[i * 2];
			w->region[i].len = cells[i * 2 + 1];
			w->region[i].name = "protect";
		}
	}

out:
	/*
	 * env 兜底，优先级最高：DT 节点缺失或被 fdtgrep 裁掉时，仍能自救。
	 *   setenv rkweb_allow_full 1; saveenv   -- 允许覆盖 U-Boot 自身
	 *   setenv rkweb_allow_full 0; saveenv   -- 强制只写保留区
	 */
	env_allow = env_get("rkweb_allow_full");
	if (env_allow && *env_allow)
		w->allow_full = (*env_allow != '0');
	if (w->win_sz < RKWEB_WIN_MIN)
		w->win_sz = RKWEB_WIN_MIN;
	if (w->win_sz > RKWEB_WIN_MAX)
		w->win_sz = RKWEB_WIN_MAX;
}

static void rkweb_format_ip(struct rkweb *w)
{
	const ip4_addr_t *addr = netif_ip4_addr(w->netif);

	snprintf(w->ip, sizeof(w->ip), "%d.%d.%d.%d",
		 ip4_addr1(addr), ip4_addr2(addr), ip4_addr3(addr), ip4_addr4(addr));
}

/* 找一个能用的以太网设备；DHCP 失败时也要能拿到 */
static struct udevice *rkweb_eth_dev(void)
{
	struct udevice *dev;

	dev = eth_get_dev();
	if (dev && device_active(dev))
		return dev;
	if (!uclass_first_device_err(UCLASS_ETH, &dev))
		return dev;

	return NULL;
}

/*
 * DHCP 命令把地址放进 net_ip，但某些构建下 env 的 ipaddr 没写回，
 * 导致这里误判为失败并无限重试。用 net_ip 兜底并同步回 env。
 */
static const char *rkweb_ipaddr(char *buf, size_t len)
{
	const char *ip = env_get("ipaddr");
	struct udevice *edev = eth_get_dev();
	char name[24];
	int seq, i;

	if (ip && *ip && strcmp(ip, "0.0.0.0"))
		return ip;

	/*
	 * lwIP 的 dhcp 是按网卡序号写环境变量的：seq==0 才写 ipaddr，
	 * 其它写 ipaddr<N>/netmask<N>/gatewayip<N>，net_ip 也不更新。
	 * 板子上网卡被枚举成非 0 号时（比如 dts 里删了 gmac0、
	 * 或者有第二条 eth），这里就会误判成"没拿到 IP"并无限重试。
	 * 所以把 ipaddr<N> 也捞回来，并提升成全局 ipaddr/netmask/gatewayip。
	 */
	seq = edev ? dev_seq(edev) : 0;
	for (i = 0; i <= 9; i++) {
		if (i == 0 && seq == 0)
			continue;	/* 上面已经查过 ipaddr */

		snprintf(name, sizeof(name), "ipaddr%d", i);
		ip = env_get(name);
		if (!ip || !*ip || !strcmp(ip, "0.0.0.0"))
			continue;

		strlcpy(buf, ip, len);
		env_set("ipaddr", buf);

		snprintf(name, sizeof(name), "netmask%d", i);
		if (env_get(name))
			env_set("netmask", env_get(name));
		snprintf(name, sizeof(name), "gatewayip%d", i);
		if (env_get(name))
			env_set("gatewayip", env_get(name));

		printf("rkweb: dhcp addr from ipaddr%d (eth %s seq %d): %s\n",
		       i, edev ? edev->name : "?", seq, buf);
		return buf;
	}

	if (net_ip.s_addr) {
		ip_to_string(net_ip, buf);
		env_set("ipaddr", buf);
		return buf;
	}
	return NULL;
}

/*
 * 刚协商完 PHY 时交换机侧往往还没放行，第一次 DHCP 十有八九打空。
 * 所以先等一小会儿，再连打几次，别让用户自己去敲第二次 rkweb。
 */
static int rkweb_dhcp_retry(int tries)
{
	char saved[32] = "";
	char ipbuf[32];
	const char *cur = env_get("ipaddr");
	int i, ret = -1;

	/* 记住 env 里原有的地址，全部失败时还要靠它兜底 */
	if (cur && *cur && strcmp(cur, "0.0.0.0"))
		strlcpy(saved, cur, sizeof(saved));

	mdelay(600);

	for (i = 1; i <= tries; i++) {
		const char *ip;

		printf("rkweb: DHCP request %d/%d ...\n", i, tries);
		env_set("ipaddr", "");

		ret = run_command("dhcp", 0);
		ip = rkweb_ipaddr(ipbuf, sizeof(ipbuf));
		if (!ret && ip && *ip && strcmp(ip, "0.0.0.0")) {
			printf("rkweb: DHCP ok, ip %s\n", ip);
			return 0;
		}

		printf("rkweb: DHCP attempt %d/%d failed (ret %d, ipaddr '%s', ipaddr%d '%s')\n",
		       i, tries, ret,
		       env_get("ipaddr") ? env_get("ipaddr") : "",
		       eth_get_dev() ? dev_seq(eth_get_dev()) : 0,
		       env_get("ipaddr1") ? env_get("ipaddr1") : "");
		if (i < tries)
			mdelay(1200);
	}

	/*
	 * 以前这里直接失败返回，bootcmd 就往下走了，板子把 Android 拉起来，
	 * 看起来就像"到获取 IP 那步就重启"。现在原地等：插上网线或者 DHCP
	 * 服务器起来后自己就能继续；串口 Ctrl+C 可以退回命令行。
	 */
	while (!ctrlc()) {
		const char *ip;

		printf("rkweb: still no IP, retrying ... (Ctrl+C to stop)\n");
		rkweb_fb_show("RKWeb U-Boot Flasher",
			      "No IP address", "Check cable / DHCP server",
			      "Retrying every 5s (Ctrl+C on serial stops)");
		mdelay(5000);
		env_set("ipaddr", "");
		run_command("dhcp", 0);
		ip = rkweb_ipaddr(ipbuf, sizeof(ipbuf));
		if (ip && *ip && strcmp(ip, "0.0.0.0")) {
			printf("rkweb: DHCP ok, ip %s\n", ip);
			return 0;
		}
	}

	if (saved[0])
		env_set("ipaddr", saved);

	return ret ? ret : -1;
}

/*
 * env 在 0x3f0000，落在 16 MiB 引导器区里，刷整包或刷 Android 包都会把它冲掉，
 * ethaddr 一丢 MAC 就变，DHCP 每次给不同 IP。这里在网卡 probe 前按 eMMC CID
 * 派生一个确定性 MAC：同一块板永远同一个地址，刷多少次都不变。
 */
/*
 * 板级稳定 MAC：按 eMMC CID 派生，首字节 02 标本地管理地址。
 * eth_post_probe() 在网卡 probe 时先问这个钩子，所以 DHCP 拿到的 MAC
 * 每次开机都一致 —— 不依赖 env，整包刷机把 env 清零也不影响。
 */
int board_stable_mac(u8 *mac)
{
	struct udevice *dev = NULL, *parent;
	struct mmc *mmc;

	/*
	 * 不能按 uclass 序号取：本板 mmc0 是 sdhci eMMC，但按 seq 取到的有可能是
	 * 没插卡的 dwmmc，对它 mmc_init 会报 "Card did not respond to voltage select"。
	 * 直接用扫盘时已经 init 好的那个 blk 设备，顺着它的父节点拿 mmc。
	 */
	uclass_first_device(UCLASS_BLK, &dev);
	while (dev) {
		parent = dev_get_parent(dev);
		if (parent && !strncmp(parent->name, "mmc@", 4)) {
			mmc = mmc_get_mmc_dev(parent);
			if (mmc && mmc->has_init &&
			    (mmc->cid[0] || mmc->cid[1])) {
				mac[0] = 0x02;	/* locally administered, unicast */
				mac[1] = mmc->cid[0] >> 24;
				mac[2] = mmc->cid[0] >> 16;
				mac[3] = mmc->cid[0] >> 8;
				mac[4] = mmc->cid[0];
				mac[5] = mmc->cid[1] >> 24;
				return 0;
			}
		}
		uclass_next_device(&dev);
	}

	return -ENODEV;
}

static void rkweb_seed_mac(void)
{
	struct udevice *edev = NULL;
	struct eth_pdata *pdata;
	u8 m[6];
	char buf[20];
	int err;

	if (env_get("rkweb_mac_keep")) {
		printf("rkweb: ethaddr %s (kept by rkweb_mac_keep)\n",
		       env_get("ethaddr") ? env_get("ethaddr") : "(none)");
		return;
	}

	err = board_stable_mac(m);
	if (err) {
		/*
		 * X10 上扫盘时机不对时 CID 可能还没读到。这时如果 env 里没有
		 * 有效 MAC，DHCP 就会拿全 0 或随机地址发出去，交换机/DHCP 服务器
		 * 直接把这些包丢掉，表现就是"一直拿不到 IP"。
		 * 这里退到一个固定的本地管理地址，先保证能发得出去。
		 */
		const char *ea = env_get("ethaddr");

		if (!ea || !*ea) {
			m[0] = 0x02; m[1] = 0x52; m[2] = 0x4b;
			m[3] = 0x58; m[4] = 0x31; m[5] = 0x30;
			err = 0;
			printf("rkweb: mac: eMMC CID 取不到 (%d)，用兜底 MAC\n", -ENODEV);
		} else {
			printf("rkweb: mac: eMMC CID 取不到，沿用 env %s\n", ea);
			return;
		}
	}

	snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
		 m[0], m[1], m[2], m[3], m[4], m[5]);
	env_set("ethaddr", buf);

	/*
	 * 网卡很可能已经在 board_r 的 initr_net 里 probe 过，env 里那串地址就是它写进来的。
	 * 那时光改 env 没用，DHCP 用的是 platdata 里这份，得直接改掉。
	 */
	edev = eth_get_dev();
	if (!edev)
		uclass_get_device(UCLASS_ETH, 0, &edev);
	if (edev) {
		pdata = dev_get_plat(edev);
		memcpy(pdata->enetaddr, m, 6);
		if (eth_get_ops(edev)->write_hwaddr)
			eth_get_ops(edev)->write_hwaddr(edev);
		printf("rkweb: mac %s (eMMC CID, applied to %s)\n", buf, edev->name);
	} else {
		printf("rkweb: mac %s (eMMC CID)\n", buf);
	}
}


/* ------------------------------------------------------------------ */
/* 开机网络魔术包：Windows 端广播 "RKWEB1" 到 UDP 7777，设备开机时      */
/* 加载网口 + DHCP，收到就进 web 刷机模式。可选 "RKWEB1:<mac>" 定向。   */
/* ------------------------------------------------------------------ */

#define RKWEB_MAGIC_PORT	7777
#define RKWEB_MAGIC_PREFIX	"RKWEB1"

static volatile int rkweb_magic_hit;
static char rkweb_magic_cmd[16];	/* 归一化启动项 web/mmc1/mmc0/usb/nvme/scsi */
static ip_addr_t rkweb_magic_from;
static u16_t rkweb_magic_from_port;

static int rkweb_magic_mac_match(const char *want)
{
	const char *cur = env_get("ethaddr");
	int i;

	if (!want || !*want)
		return 1;
	if (!cur || !*cur)
		return 0;
	for (i = 0; want[i] && cur[i]; i++) {
		char a = want[i], b = cur[i];

		if (a >= 'A' && a <= 'Z')
			a += 32;
		if (b >= 'A' && b <= 'Z')
			b += 32;
		if (a != b)
			return 0;
	}
	return want[i] == 0 && cur[i] == 0;
}

/* 把 Windows 端命令词归一化成 rkdev 启动项 id；不认识返回 NULL */
static const char *rkweb_magic_map_cmd(const char *cmd)
{
	if (!cmd || !*cmd)
		return "web";
	if (!strcmp(cmd, "web") || !strcmp(cmd, "flasher") ||
	    !strcmp(cmd, "rkweb"))
		return "web";
	if (!strcmp(cmd, "tf") || !strcmp(cmd, "sd") ||
	    !strcmp(cmd, "mmc1"))
		return "mmc1";
	if (!strcmp(cmd, "emmc") || !strcmp(cmd, "mmc") ||
	    !strcmp(cmd, "mmc0"))
		return "mmc0";
	if (!strcmp(cmd, "usb"))
		return "usb";
	if (!strcmp(cmd, "nvme") || !strcmp(cmd, "pcie"))
		return "nvme";
	if (!strcmp(cmd, "sata") || !strcmp(cmd, "scsi"))
		return "scsi";
	return NULL;
}

const char *rkweb_magic_command(void)
{
	return rkweb_magic_cmd[0] ? rkweb_magic_cmd : NULL;
}

static void rkweb_magic_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p,
			     const ip_addr_t *addr, u16_t port)
{
	char buf[96];
	char *cmd = NULL, *mac = NULL;
	const char *id;
	int n;

	if (!p)
		return;
	n = p->len < (int)sizeof(buf) - 1 ? p->len : (int)sizeof(buf) - 1;
	memcpy(buf, p->payload, n);
	buf[n] = 0;
	pbuf_free(p);

	/*
	 * 协议（UDP 7777，ASCII）：
	 *   RKWEB1                 进 web 刷机（旧协议，兼容）
	 *   RKWEB1:<mac>           定向到指定 MAC，进 web 刷机
	 *   RKWEB2:<cmd>           按命令启动：web/tf/emmc/usb/nvme/sata
	 *   RKWEB2:<cmd>:<mac>     同上，但只对指定 MAC 生效
	 */
	if (!strncmp(buf, "RKWEB2", 6) && (buf[6] == ':' || buf[6] == 0)) {
		char *q = buf + 6;

		if (*q == ':')
			q++;
		cmd = q;
		{
			char *c = strchr(cmd, ':');

			if (c) {
				*c = 0;
				mac = c + 1;
			}
		}
	} else if (!strncmp(buf, "RKWEB1", 6) &&
		   (buf[6] == ':' || buf[6] == 0)) {
		char *q = buf + 6;

		if (*q == ':') {
			char *suffix = q + 1;

			/* 后缀是已知命令词就当命令，否则按 MAC 定向处理 */
			if (rkweb_magic_map_cmd(suffix))
				cmd = suffix;
			else
				mac = suffix;
		} else {
			cmd = "web";
		}
	} else {
		return;
	}

	if (mac && *mac && !rkweb_magic_mac_match(mac))
		return;

	id = rkweb_magic_map_cmd(cmd);
	if (!id)
		return;

	rkweb_magic_hit = 1;
	strlcpy(rkweb_magic_cmd, id, sizeof(rkweb_magic_cmd));
	ip_addr_copy(rkweb_magic_from, *addr);
	rkweb_magic_from_port = port;

	/* 回 ACK 让 Windows 端显示设备 IP 和命中的启动项；发不出不影响启动 */
	{
		char ack[64];
		struct pbuf *q;
		int len;

		snprintf(ack, sizeof(ack), "RKWEB-ACK:%s:%s",
			 ip4addr_ntoa(netif_ip4_addr(netif_default)), id);
		len = strlen(ack);
		q = pbuf_alloc(PBUF_TRANSPORT, len, PBUF_RAM);
		if (q) {
			memcpy(q->payload, ack, len);
			udp_sendto(pcb, q, addr, port);
			pbuf_free(q);
		}
	}
}

/*
 * 开机监听前把网口地址准备好。
 * 关键：即使 DHCP 失败 / 没插网线 / 没有 DHCP 服务器，也不能直接放弃——
 * lwIP 的 ip4_input_accept() 要求 netif 有非 0.0.0.0 的地址才会收包，
 * 而有限广播 255.255.255.255 只要 netif 带 BROADCAST 标志就会被接受。
 * 所以拿不到真实 IP 时给一个链路本地地址 169.254.1.1/16 把协议栈拉起来，
 * 广播包照样能收到；ACK 发不出去也不影响进入刷机，进去后 rkweb 会重新 DHCP。
 */
static void rkweb_magic_listen_ip(void)
{
	const char *dhcpenv = env_get("rkweb_dhcp");
	const char *sip = env_get("rkweb_addr");

	if (dhcpenv && *dhcpenv == '0' && sip && *sip) {
		env_set("ipaddr", sip);
		if (!env_get("netmask"))
			env_set("netmask", "255.255.255.0");
		printf("rkweb: magic listener static ip %s\n", sip);
		return;
	}

	/*
	 * 监听阶段不做阻塞 DHCP：UDP 广播监听不依赖本网段有效地址，
	 * 先配链路本地兜底地址让 netif 有合法地址；命中后由
	 * rkweb_serve() 重新按静态 / DHCP 取 IP。
	 */
	if (!env_get("ipaddr") || !strcmp(env_get("ipaddr"), "0.0.0.0"))
		env_set("ipaddr", "169.254.1.1");
	env_set("netmask", "255.255.0.0");
}



int rkweb_magic_listen(ulong timeout_ms)
{
	struct udevice *eth;
	struct netif *netif;
	struct udp_pcb *pcb;
	ulong start;

	if (timeout_ms < 1000)
		timeout_ms = 1000;
	if (timeout_ms > 30000)
		timeout_ms = 30000;

	rkweb_seed_mac();

	eth = rkweb_eth_dev();
	if (!eth) {
		printf("rkweb: magic listener: no ethernet device\n");
		return 0;
	}

	/* 无论有没有拿到 IP 都继续监听广播 */
	rkweb_magic_listen_ip();

	net_lwip_set_current();
	netif = net_lwip_new_netif(eth);
	if (!netif) {
		printf("rkweb: magic listener: netif failed\n");
		return 0;
	}

	pcb = udp_new();
	if (!pcb) {
		net_lwip_remove_netif(netif);
		return 0;
	}
	if (udp_bind(pcb, IP_ADDR_ANY, RKWEB_MAGIC_PORT) != ERR_OK) {
		printf("rkweb: magic listener: bind %d failed\n",
		       RKWEB_MAGIC_PORT);
		udp_remove(pcb);
		net_lwip_remove_netif(netif);
		return 0;
	}
	udp_recv(pcb, rkweb_magic_recv, NULL);

	rkweb_fb_show("NETWORK BOOT",
		      "Waiting for magic broadcast ...",
		      ip4addr_ntoa(netif_ip4_addr(netif)),
		      "Send RKWEB1 to UDP port 7777");

	rkweb_magic_hit = 0;
	rkweb_magic_cmd[0] = 0;
	printf("rkweb: listening for magic broadcast on UDP %d (%lu ms)\n",
	       RKWEB_MAGIC_PORT, timeout_ms);

	start = get_timer(0);
	while (!rkweb_magic_hit && get_timer(start) < timeout_ms) {
		net_lwip_rx(eth, netif);
		sys_check_timeouts();
		mdelay(2);
	}

	if (rkweb_magic_hit)
		printf("rkweb: magic packet from %s:%u -> %s\n",
	       ip4addr_ntoa(&rkweb_magic_from),
	       rkweb_magic_from_port,
	       rkweb_magic_cmd[0] ? rkweb_magic_cmd : "web");

	udp_remove(pcb);
	net_lwip_remove_netif(netif);
	return rkweb_magic_hit;
}

int rkweb_serve(void)
{
	struct rkweb *w = &g_rkweb;
	ulong start;
	int ret;

	memset(w, 0, sizeof(*w));
	rkweb_dt_config(w);

	/* 先把 HDMI 点起来，后面每一步都往大屏上写一行状态 */
	rkweb_fb_init();
	rkweb_fb_show("RKWeb U-Boot Flasher",
		      "Scanning storage devices ...", NULL,
		      "eMMC / SD / USB / NVMe / SATA");

	/*
	 * 先扫盘：这一步里的 "mmc rescan" 才会把 eMMC 真正 init 起来，
	 * CID 也才能读到。放在前面直接 mmc_init，会报 "Card did not respond
	 * to voltage select"，因为那时供电/时钟还没就绪。
	 */
	{
		/*
		 * 未设置或 rkweb_prescan=mmc：进页面时只枚举 eMMC/TF，跳过 pci enum 和
		 * usb reset 那段等待；要 U 盘/NVMe/SATA 时网页上点“重新扫描设备”。
		 */
		const char *ps = env_get("rkweb_prescan");

		rkweb_target_scan((!ps || !strcmp(ps, "mmc")) ? "mmc" : NULL);
	}
	/* usb reset 结束时 phy 会关 VBUS，扫完再拉一次 */
	rkweb_usb_vbus_refresh();
	rkweb_seed_mac();

	printf("rkweb: dram %lu MiB\n", rkweb_ram_mb());

	printf("\nrkweb %s: U-Boot web flasher\n", RKWEB_VERSION);
	printf("rkweb: self %s, window %u KiB, %d type(s)\n",
	       w->self_id, w->win_sz >> 10, w->ntype);
	printf("rkweb: allow-full-write %s\n",
	       w->allow_full ? "yes" : "no");
	for (int i = 0; i < w->nregions; i++)
		printf("rkweb: protect [0x%llx, +0x%llx) %s\n",
		       w->region[i].off, w->region[i].len, w->region[i].name);

	if (!env_get("ethaddr"))
		printf("rkweb: no ethaddr and no eMMC CID, MAC may be random\n");

	/*
	 * 网络方式：设置页保存的 rkweb_dhcp=0 优先，下次开机直接用静态地址。
	 */
	const char *dhcpenv = env_get("rkweb_dhcp");
	const char *sip = env_get("rkweb_addr");
	bool ip_static = false;

	if (dhcpenv && *dhcpenv == '0' && sip && *sip) {
		const char *smask = env_get("rkweb_mask");
		const char *sgw = env_get("rkweb_gw");

		env_set("ipaddr", sip);
		env_set("netmask", (smask && *smask) ? smask : "255.255.255.0");
		if (sgw && *sgw)
			env_set("gatewayip", sgw);
		printf("rkweb: static address %s (web setting)\n", sip);
		ip_static = true;
	} else if (w->address[0]) {
		env_set("ipaddr", w->address);
		env_set("netmask", w->netmask[0] ? w->netmask : "255.255.255.0");
		if (w->gateway[0])
			env_set("gatewayip", w->gateway);
		printf("rkweb: static address %s\n", w->address);
		ip_static = true;
	} else {
		rkweb_fb_show("RKWeb U-Boot Flasher",
			      "Getting IP address (DHCP) ...", NULL,
			      "waiting for the DHCP server");
		ret = rkweb_dhcp_retry(RKWEB_DHCP_TRIES);
		if (ret) {
			const char *ip = env_get("ipaddr");

			printf("rkweb: DHCP failed after %d tries\n", RKWEB_DHCP_TRIES);
			if (ip && *ip && strcmp(ip, "0.0.0.0")) {
				printf("rkweb: falling back to env ipaddr %s\n", ip);
			} else {
				printf("rkweb: no address. Either set one:\n");
				printf("rkweb:   setenv ipaddr 192.168.5.88; setenv netmask 255.255.255.0\n");
				printf("rkweb:   setenv gatewayip 192.168.5.1; saveenv\n");
				printf("rkweb: or run:  rkweb 192.168.5.88 255.255.255.0 192.168.5.1\n");
				return CMD_RET_FAILURE;
			}
		}
	}

	ret = 0;
	w->eth = rkweb_eth_dev();
	if (!w->eth) {
		printf("rkweb: no ethernet device\n");
		return CMD_RET_FAILURE;
	}
	net_lwip_set_current();
	w->netif = net_lwip_new_netif(w->eth);
	if (!w->netif) {
		printf("rkweb: cannot start network\n");
		return CMD_RET_FAILURE;
	}
	rkweb_format_ip(w);
	printf("rkweb: link up, ip %s, ethaddr %s\n", w->ip,
	       env_get("ethaddr") ? env_get("ethaddr") : "(none)");

	/* 大屏上给出最终的刷机地址：上是地址，下是提示 */
	{
		char l1[48], l2[48];

		snprintf(l1, sizeof(l1), "%s  %s",
			 ip_static ? "Static IP" : "DHCP IP  ", w->ip);
		snprintf(l2, sizeof(l2), "http://%s/", w->ip);
		rkweb_fb_show("RKWeb U-Boot Flasher", l1, l2,
			      "Open the address above in a browser to flash");
	}


	ret = rkweb_http_bind();
	if (ret) {
		printf("rkweb: cannot bind port %d (%d)\n", w->port, ret);
		net_lwip_remove_netif(w->netif);
		return CMD_RET_FAILURE;
	}

	w->running = true;
	start = get_timer(0);
	mcu_feed_at = start;
	rkweb_touch();
	printf("rkweb: ready at http://%s/  (Ctrl+C to leave)\n", w->ip);

	while (1) {
		int rx = net_lwip_rx(w->eth, w->netif);

		w->rx_poll++;
		if (rx > 0)
			w->rx_pkts += (ulong)rx;

		/* Keep the SMDT companion-MCU watchdog fed while serving.
		 * ~1s cadence is well inside the 5s vendor feed interval. */
		if (get_timer(mcu_feed_at) >= 1000) {
			smdtmcu_feed();
			mcu_feed_at = get_timer(0);
		}

		sys_check_timeouts();
		rkweb_http_poll();
		if (w->poweroff_at && (long)(get_timer(0) - w->poweroff_at) >= 0) {
			w->poweroff_at = 0;
			printf("rkweb: power off requested from web\n");
			/* PSCI SYSTEM_OFF -> BL31 -> PMIC 掉电 */
			if (sysreset_walk(SYSRESET_POWER_OFF))
				printf("rkweb: power off failed, stay in web flasher\n");
		}
		if (w->boot_at && (long)(get_timer(0) - w->boot_at) >= 0) {
			w->boot_at = 0;
			printf("rkweb: boot %s requested from web\n", w->boot_id);
			/* 成功就不返回；失败了继续留在刷机界面 */
			rkdev_boot_target(w->boot_id);
			printf("rkweb: boot %s returned, stay in web flasher\n",
			       w->boot_id);
		}
		if (w->reboot_at && (long)(get_timer(0) - w->reboot_at) >= 0) {
			if (w->reboot_mode) {
				printf("rkweb: reboot to maskrom requested from web\n");
				run_command("rbrom", 0);
			}
			printf("rkweb: reboot requested from web\n");
			do_reset(NULL, 0, 0, NULL);
		}
		if (ctrlc()) {
			printf("\nrkweb: aborted by user\n");
			break;
		}
		if (w->idle_timeout_ms && !g_job.active &&
		    get_timer(w->last_activity) > (ulong)w->idle_timeout_ms) {
			printf("rkweb: idle timeout after %lu ms\n",
			       get_timer(w->last_activity));
			break;
		}
		/* 有包进来就立刻再收一轮，空转时才让出 1ms */
		if (rx <= 0)
			mdelay(1);
	}

	rkweb_job_drop();
	rkweb_http_unbind();
	net_lwip_remove_netif(w->netif);
	w->netif = NULL;
	w->running = false;
	printf("rkweb: stopped after %lu ms\n", get_timer(start));

	return CMD_RET_SUCCESS;
}

static int do_rkweb(struct cmd_tbl *cmdtp, int flag, int argc,
		    char *const argv[])
{
	if (argc > 1)
		rkweb_copy(cli_addr, sizeof(cli_addr), argv[1]);
	if (argc > 2)
		rkweb_copy(cli_mask, sizeof(cli_mask), argv[2]);
	if (argc > 3)
		rkweb_copy(cli_gw, sizeof(cli_gw), argv[3]);

	return rkweb_serve();
}

U_BOOT_CMD(rkweb, 4, 1, do_rkweb,
	   "start the U-Boot web flasher",
	   "[ip] [netmask] [gateway]\n"
	   "    serve http://<ip>/ and flash block devices\n"
	   "    without arguments: dts address, DHCP, then env ipaddr\n");

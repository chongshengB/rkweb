// SPDX-License-Identifier: GPL-2.0+
/*
 * rkweb - minimal HTTP/1.1 server on the lwIP raw API.
 *
 * One request per connection, no keep-alive, no chunked encoding: the flash
 * upload is a raw application/octet-stream body with the parameters carried in
 * the query string.  That keeps the parser small and the browser happy.
 */

#include <env.h>
#include <malloc.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <time.h>
#include <vsprintf.h>
#include <lwip/err.h>
#include <lwip/ip_addr.h>
#include <lwip/pbuf.h>
#include <lwip/tcp.h>

#include "rkweb.h"
#include "rkweb_page.h"

#define RKWEB_IDLE_MS		20000
#define RKWEB_STALL_MS		12000
#define RKWEB_DRAIN_MS		15000

enum {
	ST_HEAD = 0,
	ST_BODY,
	ST_SEND,
	ST_DUMP,
};

struct rkweb_conn {
	bool used;
	struct tcp_pcb *pcb;
	int state;
	char hdr[RKWEB_HDR_MAX];
	u32 hlen;
	u64 clen;
	u64 body;
	const u8 *out[2];
	u32 out_len[2];
	u32 out_off[2];
	int cur;
	char buf[RKWEB_RESP_MAX];
	char payload[RKWEB_RESP_MAX];
	bool close_after;
	bool keep_alive;
	bool draining;
	bool dump_after;
	bool is_dump;
	bool dump_eof;
	u8 *dump_buf;
	u32 dump_len;
	u32 dump_off;
	u64 dump_sent;
	u64 dump_acked;
	ulong dump_note;
	ulong last_ms;
};

extern ulong g_net_rx_memerr;
extern ulong g_net_rx_eagain;

static struct rkweb_conn pool[RKWEB_MAX_CONN];

static err_t rkweb_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err);
static void rkweb_err(void *arg, err_t err);
static void dump_pump(struct rkweb_conn *c);

static const char *status_text(int code)
{
	switch (code) {
	case 200: return "OK";
	case 400: return "Bad Request";
	case 403: return "Forbidden";
	case 404: return "Not Found";
	case 405: return "Method Not Allowed";
	case 409: return "Conflict";
	case 411: return "Length Required";
	case 413: return "Payload Too Large";
	case 431: return "Request Header Fields Too Large";
	case 500: return "Internal Server Error";
	case 507: return "Insufficient Storage";
	default:  return "Error";
	}
}

static void conn_drop(struct rkweb_conn *c)
{
	c->pcb = NULL;
	c->used = false;
}

/* 异常收尾：对端消失或超时，直接 RST 把槽位放掉 */
static void conn_abort(struct rkweb_conn *c)
{
	struct tcp_pcb *pcb = c->pcb;

	if (c->is_dump) {
		c->is_dump = false;
		rkweb_dump_stop();
	}
	if (pcb) {
		tcp_arg(pcb, NULL);
		tcp_recv(pcb, NULL);
		tcp_err(pcb, NULL);
		tcp_abort(pcb);
	}
	conn_drop(c);
}

/*
 * 正常收尾：等发送队列排空（数据全部被 ACK）再发 FIN。
 * 不能 tcp_output() 后立刻 tcp_close()：数据尚未确认时 tcp_close 会返回
 * ERR_MEM，此时若转 tcp_abort() 就会把响应体全丢掉，对端看到 RST。
 * 小响应体（JSON 接口）每次都会命中这个坑，大页面反而因为写不完延后
 * 关闭而侥幸正常。
 */
static void conn_try_close(struct rkweb_conn *c)
{
	struct tcp_pcb *pcb = c->pcb;

	if (!pcb)
		return;
	if (tcp_sndqueuelen(pcb))
		return;
	tcp_arg(pcb, NULL);
	tcp_recv(pcb, NULL);
	tcp_err(pcb, NULL);
	if (tcp_close(pcb) != ERR_OK) {
		tcp_arg(pcb, c);
		tcp_recv(pcb, rkweb_recv);
		tcp_err(pcb, rkweb_err);
		return;
	}
	conn_drop(c);
}

static void conn_rearm(struct rkweb_conn *c);

/* 复用连接：把状态机退回读请求头，省掉每片一次三次握手和拥塞窗口爬升 */
static void conn_rearm(struct rkweb_conn *c)
{
	c->state = ST_HEAD;
	c->hlen = 0;
	c->clen = 0;
	c->body = 0;
	c->cur = 0;
	c->out_len[0] = c->out_len[1] = 0;
	c->out_off[0] = c->out_off[1] = 0;
	c->close_after = false;
	c->draining = false;
	c->dump_after = false;
	c->is_dump = false;
	c->dump_eof = false;
	/* 复用连接时这些字段还留着上一片的值，不清掉下一片会被
	   直接判成“已经读完”而立刻收尾，客户端拿到空响应 */
	c->dump_buf = NULL;
	c->dump_len = 0;
	c->dump_off = 0;
	c->dump_sent = 0;
	c->dump_acked = 0;
	c->dump_note = 0;
	c->last_ms = get_timer(0);
}

static void conn_pump(struct rkweb_conn *c)
{
	if (!c->pcb)
		return;

	if (c->state == ST_DUMP) {
		dump_pump(c);
		return;
	}

	for (;;) {
		u32 left, space, chunk;
		int err;

		while (c->cur < 2 && c->out_off[c->cur] >= c->out_len[c->cur])
			c->cur++;
		if (c->cur >= 2)
			break;
		left = c->out_len[c->cur] - c->out_off[c->cur];
		space = tcp_sndbuf(c->pcb);
		if (!space)
			break;
		chunk = min(min(left, space), (u32)tcp_mss(c->pcb));
		err = tcp_write(c->pcb, c->out[c->cur] + c->out_off[c->cur],
				chunk, TCP_WRITE_FLAG_COPY);
		if (err != ERR_OK)
			break;
		c->out_off[c->cur] += chunk;
	}

	tcp_output(c->pcb);
	if (c->cur < 2)
		return;
	if (c->dump_after) {
		/* 响应头已经发出去，接着把设备内容流式送走 */
		c->dump_after = false;
		c->state = ST_DUMP;
		dump_pump(c);
		return;
	}
	if (c->close_after) {
		/* 复用连接时直接退回读请求头，队列已空，握手只做一次 */
		if (c->keep_alive && !c->draining) {
			conn_rearm(c);
			return;
		}
		c->draining = true;
		conn_try_close(c);
	}
}

static void conn_reset_out(struct rkweb_conn *c)
{
	c->cur = 0;
	c->out_len[0] = c->out_len[1] = 0;
	c->out_off[0] = c->out_off[1] = 0;
	c->close_after = true;
}

static void send_json(struct rkweb_conn *c, int code, const char *json)
{
	int n;

	conn_reset_out(c);
	n = snprintf(c->buf, sizeof(c->buf),
		     "HTTP/1.1 %d %s\r\n"
		     "Content-Type: application/json\r\n"
		     "Cache-Control: no-store\r\n"
		     "Connection: close\r\n"
		     "Content-Length: %u\r\n\r\n",
		     code, status_text(code), (u32)strlen(json));
	c->out[0] = (const u8 *)c->buf;
	c->out_len[0] = n;
	c->out[1] = (const u8 *)json;
	c->out_len[1] = strlen(json);
	c->state = ST_SEND;
	conn_pump(c);
}

static void send_error(struct rkweb_conn *c, int code, const char *msg)
{
	snprintf(c->payload, sizeof(c->payload),
		 "{\"error\":%d,\"message\":\"%s\"}", code, msg);
	send_json(c, code, c->payload);
}

static void send_page(struct rkweb_conn *c)
{
	int n;

	conn_reset_out(c);
	n = snprintf(c->buf, sizeof(c->buf),
		     "HTTP/1.1 200 OK\r\n"
		     "Content-Type: text/html; charset=utf-8\r\n"
		     "Content-Encoding: gzip\r\n"
		     "Cache-Control: no-store\r\n"
		     "Connection: close\r\n"
		     "Content-Length: %u\r\n\r\n",
		     (u32)rkweb_page_gz_len);
	c->out[0] = (const u8 *)c->buf;
	c->out_len[0] = n;
	c->out[1] = rkweb_page_gz;
	c->out_len[1] = rkweb_page_gz_len;
	c->state = ST_SEND;
	printf("rkweb: serving gzip index, %u bytes\n", rkweb_page_gz_len);
	conn_pump(c);
}

/*
 * 下载文件名：只保留安全字符，缺省 partition.bin
 */
static void dump_file_name(const char *in, char *out, int len)
{
	int i = 0;

	while (in && *in && i < len - 5) {
		char ch = *in++;

		if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
		    (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')
			out[i++] = ch;
		else if (ch == ' ' || ch == '.')
			out[i++] = '_';
	}
	out[i] = 0;
	if (!i)
		snprintf(out, len, "partition");
	if (strlen(out) < 4 || strcmp(out + strlen(out) - 4, ".bin"))
		snprintf(out + strlen(out), len - strlen(out), ".bin");
}

/* 分区内容直接作为附件下发，Content-Length 是分区字节数 */
static void send_dump(struct rkweb_conn *c, const char *name, u64 size)
{
	int n;

	conn_reset_out(c);
	n = snprintf(c->buf, sizeof(c->buf),
		     "HTTP/1.1 200 OK\r\n"
		     "Content-Type: application/octet-stream\r\n"
		     "Content-Disposition: attachment; filename=\"%s\"\r\n"
		     "Cache-Control: no-store\r\n"
		     "Connection: close\r\n"
		     "Content-Length: %llu\r\n\r\n",
		     name, (unsigned long long)size);
	c->out[0] = (const u8 *)c->buf;
	c->out_len[0] = n;
	c->out_len[1] = 0;
	c->close_after = false;
	c->dump_after = true;
	c->dump_eof = false;
	c->dump_off = 0;
	c->dump_len = 0;
	c->dump_sent = 0;
	c->dump_acked = 0;
	c->dump_note = get_timer(0);
	c->state = ST_SEND;
	printf("rkweb: export %s, %llu bytes\n", name, (unsigned long long)size);
	conn_pump(c);
}

/*
 * 把设备窗口推给 lwIP，直到发送缓冲满了就返回，下一轮 poll 接着推。
 * 一次 poll 最多推几十 KB，主循环不会被大分区卡死。
 */
static void dump_pump(struct rkweb_conn *c)
{
	struct tcp_pcb *pcb = c->pcb;
	int guard;

	/* 一轮别把 16 个 TDES 全占满，留点余量给驱动 */
	for (guard = 0; guard < 6; guard++) {
		u32 left, space, chunk;
		int err, n;

		if (c->dump_off >= c->dump_len) {
			if (c->dump_eof) {
				/* 数据已经全部入队，但队里可能还压着没发出去的段。
				   直接用“读完了”判断收尾会把这些段丢掉，必须等
				   所有字节都发出去并被确认。 */
				if (pcb->snd_nxt == pcb->lastack &&
				    !tcp_sndqueuelen(pcb)) {
					printf("rkweb: export finished\n");
					c->is_dump = false;
					rkweb_dump_stop();
					if (c->keep_alive) {
						conn_rearm(c);
						return;
					}
					c->state = ST_SEND;
					c->cur = 2;
					c->close_after = true;
					conn_try_close(c);
					return;
				}
				break;
			}

			n = rkweb_dump_next(&c->dump_buf, &c->dump_len);

			c->dump_off = 0;
			if (n < 0) {
				printf("rkweb: export read error, dropping it\n");
				conn_abort(c);
				return;
			}
			if (n == 0) {
				/* 读到头了，剩下的交给下面的发送循环排空 */
				c->dump_eof = true;
				c->dump_len = 0;
				break;
			}
		}

		left = c->dump_len - c->dump_off;
		space = tcp_sndbuf(pcb);
		/* 对端通告的窗口也要算进来。只按 snd_buf 算空间，会把落在
		   窗口外的整段硬塞过去，接收方丢弃且不回 ACK，最后只能
		   abort 掉整条连接。 */
		{
			u32 inflight = pcb->snd_nxt - pcb->lastack;
			u32 wndleft = 0;

			if (pcb->snd_wnd > inflight)
				wndleft = (u32)pcb->snd_wnd - inflight;
			g_dump.dbg_wnd = (u32)pcb->snd_wnd;
			g_dump.dbg_inflight = inflight;
			g_dump.dbg_sndbuf = space;
			g_dump.dbg_qlen = tcp_sndqueuelen(pcb);
			if (wndleft < space)
				space = wndleft;
			g_dump.dbg_limit = space;
		}
		if (!space) {
			/* 每 3 秒报一次卡在哪：是发不出去还是没人 ACK */
			if (get_timer(c->dump_note) > 3000) {
				printf("rkweb: export wait snd=%u qlen=%u mss=%u "
				       "wnd=%u inflight=%u "
				       "sent=%llu ack=%llu off=%u/%u\n",
				       g_dump.dbg_sndbuf, tcp_sndqueuelen(pcb),
				       (u32)tcp_mss(pcb),
				       g_dump.dbg_wnd, g_dump.dbg_inflight,
				       (unsigned long long)c->dump_sent,
				       (unsigned long long)c->dump_acked,
				       c->dump_off, c->dump_len);
				c->dump_note = get_timer(0);
			}
			break;
		}
		chunk = min(min(left, space), (u32)tcp_mss(pcb));
		err = tcp_write(pcb, c->dump_buf + c->dump_off, chunk,
				TCP_WRITE_FLAG_COPY);
		if (err != ERR_OK) {
			if (get_timer(c->dump_note) > 3000) {
				printf("rkweb: export write err=%d chunk=%u "
				       "snd=%u qlen=%u\n", err, chunk, space,
				       tcp_sndqueuelen(pcb));
				c->dump_note = get_timer(0);
			}
			break;
		}
		c->dump_off += chunk;
		c->dump_sent += chunk;
		c->dump_acked = pcb->lastack;
		c->last_ms = get_timer(0);
		rkweb_touch();
	}

	tcp_output(pcb);
}

/* ASCII 大小写无关的前缀比较，两边都折成小写 */
static bool ci_prefix(const char *text, const char *pat)
{
	while (*pat) {
		char a = *text++;
		char b = *pat++;

		if (a >= 'A' && a <= 'Z')
			a += 'a' - 'A';
		if (b >= 'A' && b <= 'Z')
			b += 'a' - 'A';
		if (a != b)
			return false;
	}
	return true;
}

/* look up "Name:" in the header block, return pointer to the value */
static const char *hdr_value(char *hdrs, const char *name)
{
	char *line = hdrs;

	while (line && *line) {
		char *eol = strstr(line, "\r\n");

		if (!eol)
			break;
		if (ci_prefix(line, name)) {
			char *val = line + strlen(name);

			while (*val == ' ' || *val == '\t')
				val++;
			return val;
		}
		line = eol + 2;
	}
	return NULL;
}

static int hexval(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* 就地解码 %XX 与 '+'，浏览器会把 ':' 之类编码掉 */
static void q_unescape(char *s)
{
	char *d = s;

	while (*s) {
		int hi, lo;

		if (*s == '%' && (hi = hexval(s[1])) >= 0 && (lo = hexval(s[2])) >= 0) {
			*d++ = (char)((hi << 4) | lo);
			s += 3;
		} else if (*s == '+') {
			*d++ = ' ';
			s++;
		} else {
			*d++ = *s++;
		}
	}
	*d = 0;
}

static bool q_get(const char *query, const char *key, char *out, int len)
{
	const char *p = query;

	if (!p)
		return false;
	while (*p) {
		const char *eq = strchr(p, '=');
		const char *amp = strchr(p, '&');
		int klen;

		if (!eq)
			break;
		klen = eq - p;
		if (klen == (int)strlen(key) && !strncmp(p, key, klen)) {
			const char *end = amp ? amp : p + strlen(p);
			int vlen = end - (eq + 1);

			if (vlen >= len)
				vlen = len - 1;
			memcpy(out, eq + 1, vlen);
			out[vlen] = 0;
			q_unescape(out);
			return true;
		}
		if (!amp)
			break;
		p = amp + 1;
	}
	return false;
}

static u64 q_u64(const char *query, const char *key, u64 dflt)
{
	char tmp[32];
	const char *val = tmp;

	if (!q_get(query, key, tmp, sizeof(tmp)) || !tmp[0])
		return dflt;
	return simple_strtoull(val, NULL, 0);
}

static bool q_flag(const char *query, const char *key)
{
	char tmp[8];

	if (!q_get(query, key, tmp, sizeof(tmp)))
		return false;
	return !strcmp(tmp, "1") || !strcmp(tmp, "true") || !strcmp(tmp, "yes");
}

static bool hex_to_digest(const char *hex, u8 *digest)
{
	int i;

	if (!hex || strlen(hex) < 64)
		return false;
	for (i = 0; i < SHA256_SUM_LEN; i++) {
		char hi = hex[i * 2], lo = hex[i * 2 + 1];
		int h = (hi >= 'a') ? hi - 'a' + 10 : (hi >= 'A') ? hi - 'A' + 10 : hi - '0';
		int l = (lo >= 'a') ? lo - 'a' + 10 : (lo >= 'A') ? lo - 'A' + 10 : lo - '0';

		if (h < 0 || h > 15 || l < 0 || l > 15)
			return false;
		digest[i] = (h << 4) | l;
	}
	return true;
}

static bool g_pend_layout;
static int g_pend_tgt = -1;
static void rkweb_after_flash(void);

static void body_feed(struct rkweb_conn *c, const u8 *buf, u32 len)
{
	int ret;

	if (c->state != ST_BODY)
		return;
	if (c->body + len > c->clen)
		len = c->clen - c->body;
	if (len) {
		ret = rkweb_job_push(buf, len);
		c->body += len;
		if (ret) {
			rkweb_job_json(c->payload, sizeof(c->payload));
			send_json(c, 500, c->payload);
			return;
		}
	}
	if (c->body >= c->clen) {
		ret = rkweb_job_end();
		/* 数据写完就落 GPT，即使 job 收了告警（某些段被保护跳过之类），
		 * 否则盘上还是上一轮的旧分区表，安卓按名字找不到分区就起不来 */
		if (g_pend_layout) {
			if (ret)
				printf("rkweb: 刷写收尾报 %d，仍按本次布局重写 GPT\n", ret);
			rkweb_after_flash();
		}
		rkweb_job_json(c->payload, sizeof(c->payload));
		send_json(c, ret ? 500 : 200, c->payload);
	}
}

/* rkandroid.c 只在 --hook-rkdev 时编译进来，没有就退化成空操作 */
__weak int rkand_stage_layout(const char *spec)
{
	return -ENOSYS;
}

__weak int rkand_gpt_list(struct blk_desc *desc, char *buf, int len)
{
	return -ENOSYS;
}

__weak int rkand_live_count(void)
{
	return 0;
}

__weak int rkand_commit_layout(struct blk_desc *desc)
{
	return -ENOSYS;
}

__weak int rkand_wipe_data_bcb(struct blk_desc *desc)
{
	return -ENOSYS;
}

/* 整包刷完之后才落 GPT 与 misc：当前会话在 g_pend_* 里记着 */

static void rkweb_after_flash(void)
{
	struct blk_desc *desc = g_pend_tgt >= 0 ? rkweb_target_desc(g_pend_tgt) : NULL;

	g_pend_layout = false;
	if (!desc) {
		printf("rkweb: 找不到目标设备，跳过写 GPT\n");
		return;
	}
	if (rkand_commit_layout(desc)) {
		printf("rkweb: 写 GPT 失败，盘上分区表保持原样\n");
		return;
	}
	printf("rkweb: GPT 已按本次包内 parameter 重写\n");
	if (!rkand_wipe_data_bcb(desc))
		printf("rkweb: 下次开机会先进 recovery 把 data 格式化一次\n");
}

/* "a.b.c.d"，每段 0-255，不做前导零 */
static bool rkweb_ip_ok(const char *s)
{
	int part = 0, val = 0, digits = 0;

	for (; ; s++) {
		if (*s >= '0' && *s <= '9') {
			if (digits == 0 && *s == '0' && s[1] >= '0' && s[1] <= '9')
				return false;
			val = val * 10 + (*s - '0');
			if (++digits > 3 || val > 255)
				return false;
		} else if (*s == '.' || *s == 0) {
			if (!digits || part > 3)
				return false;
			part++;
			val = 0;
			digits = 0;
			if (*s == 0)
				return part == 4;
		} else {
			return false;
		}
	}
}

/*
 * 启动顺序串的校验：逗号分隔，元素只能是 rkdev_boot_classes 里的类名，
 * 或者类名后面跟一位 devnum（mmc1 / usb0）。顺带去重、去空项。
 */
static bool rkweb_order_clean(const char *in, char *out, int len)
{
	const char *p = in;
	int pos = 0;

	out[0] = 0;
	while (p && *p) {
		const char *e = strchr(p, ',');
		int n = e ? (int)(e - p) : (int)strlen(p);
		bool ok = false;
		int i;

		for (i = 0; i < rkdev_boot_nclasses; i++) {
			int cl = (int)strlen(rkdev_boot_classes[i]);

			if (!strncmp(p, rkdev_boot_classes[i], cl) &&
			    (n == cl || (n == cl + 1 && p[cl] >= '0' && p[cl] <= '9')))
				ok = true;
		}
		if (n > 0 && !ok)
			return false;
		if (n > 0) {
			char tok[8];

			if (n >= (int)sizeof(tok))
				return false;
			memcpy(tok, p, n);
			tok[n] = 0;
			/* 去重：同一个类只留第一次出现的位置 */
			if (!strstr(out, tok)) {
				int need = pos ? n + 1 : n;

				if (pos + need >= len)
					return false;
				if (pos)
					out[pos++] = ',';
				memcpy(out + pos, tok, n);
				pos += n;
				out[pos] = 0;
			}
		}
		p = e ? e + 1 : p + strlen(p);
	}

	return out[0] != 0;
}

/*
 * 扫描接口串校验：逗号分隔，元素只能是后端 ifaces 的类名
 * （mmc,usb,nvme,scsi,sata）。顺带去重、去空项；允许全空（全不勾选）。
 */
static bool rkweb_scan_clean(const char *in, char *out, int len)
{
	static const char *const classes[] =
		{ "mmc", "usb", "nvme", "scsi", "sata" };
	const char *p = in;
	int pos = 0;

	out[0] = 0;
	while (p && *p) {
		const char *e = strchr(p, ',');
		int n = e ? (int)(e - p) : (int)strlen(p);
		char tok[8];
		bool ok = false;
		int i;

		if (n >= (int)sizeof(tok))
			return false;
		memcpy(tok, p, n);
		tok[n] = 0;
		for (i = 0; i < ARRAY_SIZE(classes); i++)
			if (!strcmp(tok, classes[i])) {
				ok = true;
				break;
			}
		if (n > 0 && !ok)
			return false;
		if (n > 0 && !strstr(out, tok)) {
			int need = pos ? n + 1 : n;

			if (pos + need >= len)
				return false;
			if (pos)
				out[pos++] = ',';
			memcpy(out + pos, tok, n);
			pos += n;
			out[pos] = 0;
		}
		p = e ? e + 1 : p + strlen(p);
	}

	return true;
}

static int do_flash(struct rkweb_conn *c, const char *query)
{
	char id[RKWEB_ID_LEN];
	int tgt, ret;
	u64 offset = q_u64(query, "offset", 0);
	u64 size = q_u64(query, "size", 0);
	bool preserve = q_flag(query, "preserve");
	bool verify = q_flag(query, "verify");
	char hex[80];
	char skipbuf[1024];
	char mapbuf[1400];
	char partsbuf[1024];
	u8 digest[SHA256_SUM_LEN];
	u8 *sha = NULL;

	if (rkweb_dump_busy()) {
		send_error(c, 409, "partition export in progress");
		return 0;
	}
	if (!q_get(query, "target", id, sizeof(id))) {
		send_error(c, 400, "missing target");
		return 0;
	}
	tgt = rkweb_target_index(id);
	if (tgt < 0) {
		send_error(c, 404, "unknown target");
		return 0;
	}
	if (!c->clen) {
		send_error(c, 411, "missing Content-Length");
		return 0;
	}
	if (!size)
		size = c->clen;
	if (size != c->clen) {
		send_error(c, 400, "size does not match Content-Length");
		return 0;
	}
	if (q_get(query, "sha256", hex, sizeof(hex)) && hex_to_digest(hex, digest))
		sha = digest;

	g_pend_layout = false;	/* 上一轮没成功就不能带到这一轮 */
	g_pend_tgt = -1;

	ret = rkweb_job_begin(tgt, offset, size, preserve, sha, verify);
	if (ret) {
		switch (ret) {
		case -EBUSY:  send_error(c, 409, "another flash is running"); break;
		case -EPERM:  send_error(c, 403, "full write disabled in dts"); break;
		case -ERANGE: send_error(c, 413, "image does not fit the device"); break;
		case -EROFS:  send_error(c, 403, "target is read-only"); break;
		case -ENOMEM: send_error(c, 507, "no memory for the write window"); break;
		case -ENODEV: send_error(c, 404, "target disappeared"); break;
		default:      send_error(c, 400, "invalid parameters"); break;
		}
		return 0;
	}

	if (q_get(query, "skip", skipbuf, sizeof(skipbuf)) && skipbuf[0]) {
		if (rkweb_job_set_skip(skipbuf)) {
			rkweb_job_drop();
			send_error(c, 400, "bad skip list");
			return 0;
		}
	}

	if (q_get(query, "map", mapbuf, sizeof(mapbuf)) && mapbuf[0]) {
		if (rkweb_job_set_segments(mapbuf)) {
			rkweb_job_drop();
			send_error(c, 400, "bad segment map");
			return 0;
		}
	}

	/*
	 * 刷安卓整包时前端把 parameter.txt 的分区表压成一段带上来。
	 * 这里只解析：数据按它写，写完才重写 GPT。
	 */
	if (!q_get(query, "parts", partsbuf, sizeof(partsbuf)) || !partsbuf[0])
		printf("rkweb: 本次请求没带 parts（不是 RKFW 整包或页面太旧），GPT 不动\n");
	if (q_get(query, "parts", partsbuf, sizeof(partsbuf)) && partsbuf[0]) {
		if (!rkand_stage_layout(partsbuf)) {
			g_pend_layout = true;
			g_pend_tgt = tgt;
			printf("rkweb: 收到 %d 个分区的布局，数据按它写，刷完再重写 GPT\n",
			       rkand_live_count());
		} else {
			printf("rkweb: 布局串解析失败，数据按盘上 GPT 写\n");
		}
	}

	c->body = 0;
	c->state = ST_BODY;
	return 0;
}

/*
 * U-Boot 升级：从设备偏移 0 整体重写 loader 区。
 * keepenv=1（默认）只跳过 env，其余照写；keepenv=0 连 env 一起覆盖，
 * 此时镜像里的 env 会取代现有的启动参数。
 */
static int do_uboot(struct rkweb_conn *c, const char *query)
{
	struct rkweb *w = &g_rkweb;
	char tmp[8];
	char skiplist[96];
	char envspec[32] = "";
	bool env_known = false;
	u64 size;
	bool keepenv = true;
	bool keepgpt = true;
	bool verify = true;
	int tgt, ret;

	if (rkweb_dump_busy()) {
		send_error(c, 409, "partition export in progress");
		return 0;
	}
	if (!c->clen) {
		send_error(c, 411, "missing Content-Length");
		return 0;
	}
	size = c->clen;

	/* 保护区按当前启动盘算，所以目标必须就是 self */
	if (w->self >= 0 && w->self < w->ntgt)
		tgt = w->self;
	else
		tgt = rkweb_target_index(w->self_id);
	if (tgt < 0) {
		send_error(c, 404, "boot device not found");
		return 0;
	}
	if (size > w->tgt[tgt].bytes) {
		send_error(c, 413, "image does not fit the device");
		return 0;
	}
	/* 太小的文件多半选错了，别让它从偏移 0 把 idblock 啃掉一块 */
	if (size < 0x10000) {
		send_error(c, 400, "file is too small for a u-boot image");
		return 0;
	}

	if (q_get(query, "keepenv", tmp, sizeof(tmp)))
		keepenv = strcmp(tmp, "0") != 0 && strcmp(tmp, "false") != 0;
	if (q_get(query, "keepgpt", tmp, sizeof(tmp)))
		keepgpt = strcmp(tmp, "0") != 0 && strcmp(tmp, "false") != 0;
	if (q_get(query, "verify", tmp, sizeof(tmp)))
		verify = strcmp(tmp, "0") != 0 && strcmp(tmp, "false") != 0;

#ifdef CONFIG_ENV_OFFSET
	snprintf(envspec, sizeof(envspec), "0x%x:0x%x",
		 (unsigned)CONFIG_ENV_OFFSET, (unsigned)CONFIG_ENV_SIZE);
	env_known = true;
#endif

	/* 保留 env 却不知道 env 在哪，宁可拒绝也不能把 env 冲掉 */
	if (keepenv && !env_known) {
		send_error(c, 500, "environment offset unknown in this build");
		return 0;
	}

	/*
	 * 镜像从盘偏移 0 起写，而保护性 MBR 和 GPT 主表就在开头 34 个扇区
	 * （0 ~ 0x4400）。把它们排除在写入范围外，分区表才不会被镜像里
	 * 那一段覆盖，升级完系统还能按原来的分区启动。
	 */
	skiplist[0] = 0;
	if (keepgpt)
		strcpy(skiplist, "0x0:0x4400");
	if (keepenv) {
		if (skiplist[0])
			strcat(skiplist, ",");
		strcat(skiplist, envspec);
	}

	g_pend_layout = false;
	g_pend_tgt = -1;

	/*
	 * 只写 uboot 分区本体（设备 8 MiB 起）。以前从盘偏移 0 整段灌 16 MiB，
	 * 镜像里 security/trust 那两段是零填充，会直接把 ATF 清零，系统起不来。
	 */
	ret = rkweb_job_begin(tgt, 0x800000, size, keepenv, NULL, verify);
	if (ret) {
		switch (ret) {
		case -EBUSY:  send_error(c, 409, "another flash is running"); break;
		case -EPERM:  send_error(c, 403, "full write disabled, keep env or enable it"); break;
		case -ERANGE: send_error(c, 413, "image does not fit the device"); break;
		case -EROFS:  send_error(c, 403, "target is read-only"); break;
		case -ENOMEM: send_error(c, 507, "no memory for the write window"); break;
		case -ENODEV: send_error(c, 404, "target disappeared"); break;
		default:      send_error(c, 400, "invalid parameters"); break;
		}
		return 0;
	}

	if (skiplist[0] && rkweb_job_set_skip(skiplist)) {
		rkweb_job_drop();
		send_error(c, 400, "bad skip list");
		return 0;
	}
	/* 跳过区间之外再加一层保险：写前备份 GPT，写完回写 */
	if (keepgpt && rkweb_job_keep_gpt(true)) {
		rkweb_job_drop();
		send_error(c, 500, "cannot back up the partition table");
		return 0;
	}

	printf("rkweb: u-boot upgrade %s, %llu bytes, keepenv %d keepgpt %d verify %d\n",
	       w->tgt[tgt].id, (unsigned long long)size, keepenv, keepgpt, verify);

	c->body = 0;
	c->state = ST_BODY;
	return 0;
}

static void handle_request(struct rkweb_conn *c)
{
	char method[8];
	char path[128];
	char query[2400];
	char *p = c->hdr;
	char *sp1, *sp2, *qm;
	const char *val;

	/* keep-alive 会让“一个请求一个连接”的客户端和服务端对连接边界理解不一致，
	   实测成功率掉到 73%（短响应 + 槽位泄漏），先关掉这个开关 */
	c->keep_alive = false;

	sp1 = strchr(p, ' ');
	if (!sp1) {
		send_error(c, 400, "bad request line");
		return;
	}
	*sp1 = 0;
	snprintf(method, sizeof(method), "%s", p);

	p = sp1 + 1;
	sp2 = strchr(p, ' ');
	if (!sp2)
		sp2 = p + strlen(p);
	*sp2 = 0;
	qm = strchr(p, '?');
	if (qm) {
		*qm = 0;
		snprintf(query, sizeof(query), "%s", qm + 1);
	} else {
		query[0] = 0;
	}
	snprintf(path, sizeof(path), "%s", p);

	c->clen = 0;
	val = hdr_value(sp2 + 1, "content-length:");
	if (val)
		c->clen = simple_strtoull(val, NULL, 10);

	printf("rkweb: %s %s%s%s\n", method, path, query[0] ? "?" : "", query);

	val = hdr_value(sp2 + 1, "expect:");
	if (val && ci_prefix(val, "100-continue") && c->pcb) {
		static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";

		tcp_write(c->pcb, cont, sizeof(cont) - 1, TCP_WRITE_FLAG_COPY);
		tcp_output(c->pcb);
	}

	if (!strcmp(method, "GET")) {
		if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
			send_page(c);
			return;
		}
		if (!strcmp(path, "/api/dumpstat")) {
			snprintf(c->payload, sizeof(c->payload),
				 "{\"active\":%d,\"seq\":%u,\"got\":%llu,\"size\":%llu,"
				 "\"percent\":%d,"
				 "\"wnd\":%u,\"inflight\":%u,\"sndbuf\":%u,"
				 "\"qlen\":%u,\"limit\":%u,"
				 "\"rxpkt\":%lu,\"rxpoll\":%lu,\"memerr\":%lu,\"eagain\":%lu}",
				 g_dump.active ? 1 : 0, g_dump.seq,
				 (unsigned long long)g_dump.got,
				 (unsigned long long)g_dump.size,
				 g_dump.size ?
				 (int)(g_dump.got * 100 / g_dump.size) : 0,
				 g_dump.dbg_wnd, g_dump.dbg_inflight,
				 g_dump.dbg_sndbuf, g_dump.dbg_qlen,
				 g_dump.dbg_limit,
				 g_rkweb.rx_pkts, g_rkweb.rx_poll,
				 g_net_rx_memerr, g_net_rx_eagain);
			send_json(c, 200, c->payload);
			return;
		}
		if (!strcmp(path, "/api/dump")) {
			char id[RKWEB_ID_LEN];
			char soff[24], ssize[24], nm[48], fn[64];
			u64 off, size;
			int tgt, ret;

			if (g_job.active) {
				send_error(c, 409, "flash in progress");
				return;
			}
			if (!q_get(query, "target", id, sizeof(id))) {
				send_error(c, 400, "missing target");
				return;
			}
			tgt = rkweb_target_index(id);
			if (tgt < 0) {
				send_error(c, 404, "unknown target");
				return;
			}
			if (!q_get(query, "offset", soff, sizeof(soff)) ||
			    !q_get(query, "size", ssize, sizeof(ssize))) {
				send_error(c, 400, "missing range");
				return;
			}
			off = simple_strtoull(soff, NULL, 10);
			size = simple_strtoull(ssize, NULL, 10);
			if (!q_get(query, "name", nm, sizeof(nm)))
				nm[0] = 0;
			dump_file_name(nm, fn, sizeof(fn));

			ret = rkweb_dump_start(g_rkweb.tgt[tgt].desc, off, size);
			if (ret) {
				switch (ret) {
				case -EBUSY:
					send_error(c, 409, "another export is running");
					break;
				case -ENOMEM:
					send_error(c, 507, "no memory for the window");
					break;
				case -EIO:
				case -ENODEV:
					send_error(c, 404, "target disappeared");
					break;
				default:
					send_error(c, 400,
						   "range not block aligned or out of bounds");
					break;
				}
				return;
			}

			c->is_dump = true;
			rkweb_touch();
			send_dump(c, fn, size);
			return;
		}
		if (!strcmp(path, "/api/parts")) {
			char id[RKWEB_ID_LEN];
			int tgt, ret;

			if (!q_get(query, "target", id, sizeof(id))) {
				send_error(c, 400, "missing target");
				return;
			}
			tgt = rkweb_target_index(id);
			if (tgt < 0) {
				send_error(c, 404, "unknown target");
				return;
			}
			ret = rkand_gpt_list(g_rkweb.tgt[tgt].desc, c->payload,
					     sizeof(c->payload));
			if (ret) {
				snprintf(c->payload, sizeof(c->payload),
					 "{\"ok\":0,\"err\":\"%s\"}",
					 ret == -ENOENT ? "no GPT on this disk" :
					 ret == -ENODEV ? "target disappeared" :
					 "read error");
				send_json(c, 200, c->payload);
				return;
			}
			send_json(c, 200, c->payload);
			return;
		}
		if (!strcmp(path, "/api/targets")) {
			rkweb_targets_json(c->payload, sizeof(c->payload));
			send_json(c, 200, c->payload);
			return;
		}
		if (!strcmp(path, "/api/status")) {
			rkweb_job_json(c->payload, sizeof(c->payload));
			send_json(c, 200, c->payload);
			return;
		}
		if (!strcmp(path, "/api/settings")) {
			const char *fb = env_get("rkweb_boot_fallback");
			const char *dh = env_get("rkweb_dhcp");
			const char *ip = env_get("rkweb_addr");
			const char *mk = env_get("rkweb_mask");
			const char *gw = env_get("rkweb_gw");
			const char *bt = env_get("rkweb_boot");
			const char *au = env_get("rkweb_auto");
			const char *od = env_get("rkweb_order");
			const char *sc = env_get("rkweb_scan");
			const char *ps = env_get("rkweb_prescan");
			const char *km = env_get("rkweb_key_mode");
			const char *uk = env_get("rkweb_usbkb");
			const char *pk = env_get("rkweb_pwrkey");
			const char *rl = env_get("rkweb_reboot_loader");
			const char *nb = env_get("rkweb_netboot");

			snprintf(c->payload, sizeof(c->payload),
				 "{\"boot_fallback\":%d,\"dhcp\":%d,"
				 "\"ip\":\"%s\",\"mask\":\"%s\",\"gw\":\"%s\","
				 "\"boot\":\"%s\",\"auto\":%d,\"order\":\"%s\","
				 "\"scan\":\"%s\",\"prescan\":%d,\"key_mode\":\"%s\",\"usbkb\":%d,"
				 "\"pwrkey\":%d,\"reboot_loader\":%d,\"netboot\":%d}",
				 (!fb || *fb != '0') ? 1 : 0,
				 (!dh || *dh != '0') ? 1 : 0,
				 ip ? ip : "",
				 (mk && *mk) ? mk : "255.255.255.0",
				 gw ? gw : "",
				 (bt && !strcmp(bt, "web")) ? "web" : "android",
				 (au && *au == '1') ? 1 : 0,
				 (od && *od) ? od : "mmc,usb,nvme,scsi",
				 (sc && *sc) ? sc : "mmc,usb,nvme,scsi",
				 (!ps || !strcmp(ps, "mmc")) ? 0 : 1,
				 (km && *km) ? km : "web",
				 (uk && *uk == '0') ? 0 : 1,
				 (pk && *pk == '0') ? 0 : 1,
				 (!rl || *rl != '0') ? 1 : 0,
				 (!nb || *nb != '0') ? 1 : 0);
			send_json(c, 200, c->payload);
			return;
		}
		send_error(c, 404, "no such resource");
		return;
	}

	if (!strcmp(method, "POST")) {
		if (!strcmp(path, "/api/flash")) {
			do_flash(c, query);
			return;
		}
		if (!strcmp(path, "/api/uboot")) {
			do_uboot(c, query);
			return;
		}
		if (!strcmp(path, "/api/power")) {
			int maskrom = strstr(query, "mode=maskrom") != NULL;
			const char *mode = maskrom ? "maskrom" : "reboot";

			if (g_job.active) {
				send_error(c, 409, "flash in progress");
				return;
			}
			/* 关机：先回响应，800ms 后在主循环里走 PSCI SYSTEM_OFF */
			if (!maskrom && strstr(query, "mode=off")) {
				g_rkweb.poweroff_at = get_timer(0) + 800;
				printf("rkweb: power off scheduled\n");
				snprintf(c->payload, sizeof(c->payload),
					 "{\"power\":\"off\"}");
				send_json(c, 200, c->payload);
				return;
			}
			/*
			 * 重启到网页刷机：写一个一次性标志，
			 * 下次开机 rkdev_poll_key() 看到就不等 3 秒直接进来，进去后自动清掉。
			 */
			if (!maskrom && strstr(query, "mode=web")) {
				env_set("rkweb_boot", "web");
				env_save();
				mode = "web";
			}
			g_rkweb.reboot_mode = maskrom;
			g_rkweb.reboot_at = get_timer(0) + 800;
			printf("rkweb: reboot to %s scheduled\n", mode);
			snprintf(c->payload, sizeof(c->payload),
				 "{\"power\":\"%s\"}", mode);
			send_json(c, 200, c->payload);
			return;
		}
		if (!strcmp(path, "/api/reboot")) {
			/* 作业已经失败/已中止时不能再挡着重启 */
			if (g_job.active && !g_job.failed && !g_job.abort) {
				send_error(c, 409, "flash in progress");
				return;
			}
			/* 先把响应发出去，800ms 后在主循环里复位 */
			g_rkweb.reboot_at = get_timer(0) + 800;
			printf("rkweb: reboot scheduled\n");
			snprintf(c->payload, sizeof(c->payload), "{\"reboot\":1}");
			send_json(c, 200, c->payload);
			return;
		}
		if (!strcmp(path, "/api/boot")) {
			char id[RKWEB_ID_LEN];
			int tgt;

			if (g_job.active) {
				send_error(c, 409, "flash in progress");
				return;
			}
			if (!q_get(query, "target", id, sizeof(id))) {
				send_error(c, 400, "missing target");
				return;
			}
			tgt = rkweb_target_index(id);
			if (tgt < 0) {
				send_error(c, 404, "unknown target");
				return;
			}
			/*
			 * 不在这里直接启动：先把响应发出去，1 秒后由主循环
			 * 调 rkdev_boot_target()，和电源页的重启同一种节奏。
			 */
			snprintf(g_rkweb.boot_id, sizeof(g_rkweb.boot_id), "%s", id);
			g_rkweb.boot_at = get_timer(0) + 1000;
			printf("rkweb: boot %s scheduled\n", id);
			snprintf(c->payload, sizeof(c->payload),
				 "{\"boot\":\"%s\"}", id);
			send_json(c, 200, c->payload);
			return;
		}
		if (!strcmp(path, "/api/rescan")) {
			if (g_job.active) {
				send_error(c, 409, "flash in progress");
				return;
			}
			printf("rkweb: rescan requested from web\n");
			rkweb_target_scan(NULL);
			rkweb_targets_json(c->payload, sizeof(c->payload));
			send_json(c, 200, c->payload);
			return;
		}
		if (!strcmp(path, "/api/abort")) {
			if (g_job.active)
				g_job.abort = true;
			snprintf(c->payload, sizeof(c->payload),
				 "{\"aborted\":%d}", g_job.abort);
			send_json(c, 200, c->payload);
			return;
		}
		if (!strcmp(path, "/api/settings")) {
			const char *v = strstr(query, "boot_fallback=");
			char ip[20] = "", mask[20] = "", gw[20] = "";
			char boot[12] = "";
			char order[48] = "";
			char scan[48] = "";
			int scan_set = 0;
			int on = -1, dhcp = -1, saved, auto_web = -1, prescan = -1;
			int usbkb = -1;
			int pwrkey = -1;
			int reboot_loader = -1;
			int netboot = -1;
			char km[12] = "";

			if (v)
				on = (v[sizeof("boot_fallback=") - 1] != '0');

			v = strstr(query, "dhcp=");
			if (v)
				dhcp = (v[sizeof("dhcp=") - 1] != '0');

			v = strstr(query, "auto=");
			if (v)
				auto_web = (v[sizeof("auto=") - 1] != '0');

			v = strstr(query, "prescan=");
			if (v)
				prescan = (v[sizeof("prescan=") - 1] != '0');

			v = strstr(query, "usbkb=");
			if (v)
				usbkb = (v[sizeof("usbkb=") - 1] != '0');

			v = strstr(query, "pwrkey=");
			if (v)
				pwrkey = (v[sizeof("pwrkey=") - 1] != '0');

			v = strstr(query, "reboot_loader=");
			if (v)
				reboot_loader =
					(v[sizeof("reboot_loader=") - 1] != '0');

			v = strstr(query, "netboot=");
			if (v)
				netboot =
					(v[sizeof("netboot=") - 1] != '0');

			if (q_get(query, "key_mode", km, sizeof(km)) && km[0]) {
				if (strcmp(km, "web") && strcmp(km, "loader") &&
				    strcmp(km, "rom") && strcmp(km, "menu")) {
					send_error(c, 400, "bad key_mode");
					return;
				}
				env_set("rkweb_key_mode", km);
			}

			if (q_get(query, "order", order, sizeof(order))) {
				char clean[48];

				if (!rkweb_order_clean(order, clean,
						       sizeof(clean))) {
					send_error(c, 400, "bad order");
					return;
				}
				strcpy(order, clean);
			} else {
				order[0] = 0;
			}

			if (q_get(query, "scan", scan, sizeof(scan))) {
				char clean[48];

				if (!rkweb_scan_clean(scan, clean,
						      sizeof(clean))) {
					send_error(c, 400, "bad scan");
					return;
				}
				strcpy(scan, clean);
				scan_set = 1;
			} else {
				scan[0] = 0;
			}

			if (dhcp == 0) {
				if (!q_get(query, "ip", ip, sizeof(ip)) ||
				    !rkweb_ip_ok(ip)) {
					send_error(c, 400, "bad ip");
					return;
				}
				if (!q_get(query, "mask", mask, sizeof(mask)) ||
				    !mask[0])
					strcpy(mask, "255.255.255.0");
				if (!rkweb_ip_ok(mask)) {
					send_error(c, 400, "bad netmask");
					return;
				}
				q_get(query, "gw", gw, sizeof(gw));
				if (gw[0] && !rkweb_ip_ok(gw)) {
					send_error(c, 400, "bad gateway");
					return;
				}
			}

			if (q_get(query, "boot", boot, sizeof(boot)) && boot[0]) {
				if (strcmp(boot, "web") && strcmp(boot, "android")) {
					send_error(c, 400, "bad boot");
					return;
				}
				env_set("rkweb_boot", boot);
			}

			if (on >= 0)
				env_set("rkweb_boot_fallback", on ? "1" : "0");
			if (dhcp >= 0)
				env_set("rkweb_dhcp", dhcp ? "1" : "0");
			if (auto_web >= 0)
				env_set("rkweb_auto", auto_web ? "1" : "0");
			if (prescan >= 0)
				env_set("rkweb_prescan", prescan ? "all" : "mmc");
			if (usbkb >= 0)
				env_set("rkweb_usbkb", usbkb ? "1" : "0");
			if (pwrkey >= 0)
				env_set("rkweb_pwrkey", pwrkey ? "1" : "0");
			if (reboot_loader >= 0)
				env_set("rkweb_reboot_loader",
					reboot_loader ? "1" : "0");
			if (netboot >= 0)
				env_set("rkweb_netboot",
					netboot ? "1" : "0");
			if (order[0])
				env_set("rkweb_order", order);
			if (scan_set)
				env_set("rkweb_scan", scan);
			if (dhcp == 0) {
				env_set("rkweb_addr", ip);
				env_set("rkweb_mask", mask);
				env_set("rkweb_gw", gw);
			}
			saved = (env_save() == 0);
			printf("rkweb: settings fallback=%s dhcp=%s auto=%s prescan=%s order=%s key=%s usbkb=%s pwrkey=%s saved=%d\n",
			       env_get("rkweb_boot_fallback") ? env_get("rkweb_boot_fallback") : "-",
			       env_get("rkweb_dhcp") ? env_get("rkweb_dhcp") : "-",
			       env_get("rkweb_auto") ? env_get("rkweb_auto") : "-",
			       env_get("rkweb_prescan") ? env_get("rkweb_prescan") : "-",
			       env_get("rkweb_order") ? env_get("rkweb_order") : "-",
			       env_get("rkweb_key_mode") ? env_get("rkweb_key_mode") : "web",
			       env_get("rkweb_usbkb") ? env_get("rkweb_usbkb") : "1",
			       env_get("rkweb_pwrkey") ? env_get("rkweb_pwrkey") : "1",
			       saved);
			snprintf(c->payload, sizeof(c->payload),
				 "{\"boot_fallback\":%d,\"dhcp\":%d,\"ip\":\"%s\","
				 "\"boot\":\"%s\",\"auto\":%d,\"order\":\"%s\","
				 "\"scan\":\"%s\",\"prescan\":%d,\"key_mode\":\"%s\","
				 "\"usbkb\":%d,\"pwrkey\":%d,\"reboot_loader\":%d,\"netboot\":%d,\"saved\":%d}",
				 (env_get("rkweb_boot_fallback") &&
				  !strcmp(env_get("rkweb_boot_fallback"), "0")) ? 0 : 1,
				 (env_get("rkweb_dhcp") &&
				  !strcmp(env_get("rkweb_dhcp"), "0")) ? 0 : 1,
				 (env_get("rkweb_dhcp") &&
				  !strcmp(env_get("rkweb_dhcp"), "0")) ?
				 (env_get("rkweb_addr") ? env_get("rkweb_addr") : "") : "",
				 (env_get("rkweb_boot") &&
				  !strcmp(env_get("rkweb_boot"), "web")) ? "web" : "android",
				 (env_get("rkweb_auto") &&
				  !strcmp(env_get("rkweb_auto"), "1")) ? 1 : 0,
				 (env_get("rkweb_order") && *env_get("rkweb_order")) ?
				 env_get("rkweb_order") : "mmc,usb,nvme,scsi",
				 (env_get("rkweb_scan") && *env_get("rkweb_scan")) ?
				 env_get("rkweb_scan") : "mmc,usb,nvme,scsi",
				 (!env_get("rkweb_prescan") ||
				  !strcmp(env_get("rkweb_prescan"), "mmc")) ? 0 : 1,
				 (env_get("rkweb_key_mode") &&
				  *env_get("rkweb_key_mode")) ?
				 env_get("rkweb_key_mode") : "web",
				 (env_get("rkweb_usbkb") &&
				  !strcmp(env_get("rkweb_usbkb"), "0")) ? 0 : 1,
				 (env_get("rkweb_pwrkey") &&
				  !strcmp(env_get("rkweb_pwrkey"), "0")) ? 0 : 1,
				 (env_get("rkweb_reboot_loader") &&
				  !strcmp(env_get("rkweb_reboot_loader"), "0")) ?
				 0 : 1,
				 (env_get("rkweb_netboot") &&
				  !strcmp(env_get("rkweb_netboot"), "0")) ?
				 0 : 1,
				 saved);
			send_json(c, 200, c->payload);
			return;
		}
		send_error(c, 404, "no such resource");
		return;
	}

	send_error(c, 405, "unsupported method");
}

static err_t rkweb_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
	struct rkweb_conn *c = arg;
	u32 len;

	if (!c) {
		if (p)
			pbuf_free(p);
		return ERR_OK;
	}
	c->last_ms = get_timer(0);
	rkweb_touch();

	if (!p) {
		/* 对端半关：正在排空响应就让它发完，由 poll 收尾 */
		if (c->state == ST_SEND || c->state == ST_DUMP)
			return ERR_OK;
		conn_abort(c);
		return ERR_ABRT;
	}
	if (err != ERR_OK) {
		pbuf_free(p);
		conn_abort(c);
		return ERR_ABRT;
	}

	len = p->tot_len;

	if (c->state == ST_HEAD) {
		u32 room = RKWEB_HDR_MAX - 1 - c->hlen;
		u32 cp = min(len, room);
		char *end;

		pbuf_copy_partial(p, c->hdr + c->hlen, cp, 0);
		c->hlen += cp;
		c->hdr[c->hlen] = 0;
		if (cp < len) {
			send_error(c, 431, "header too large");
			goto out;
		}
		end = strstr(c->hdr, "\r\n\r\n");
		if (end) {
			u32 head = end - c->hdr + 4;
			u32 extra = c->hlen - head;

			handle_request(c);
			if (c->state == ST_BODY && extra)
				body_feed(c, (const u8 *)c->hdr + head, extra);
		}
	} else if (c->state == ST_BODY) {
		struct pbuf *q;

		/* 链式 pbuf 直接逐段喂，省掉一次 bounce 拷贝 */
		for (q = p; q && c->state == ST_BODY; q = q->next)
			body_feed(c, q->payload, q->len);
	}

out:
	if (c->used)
		tcp_recved(pcb, len);
	pbuf_free(p);
	return ERR_OK;
}

static void rkweb_err(void *arg, err_t err)
{
	struct rkweb_conn *c = arg;

	if (!c)
		return;
	printf("rkweb: tcp error %d\n", err);
	if (c->is_dump) {
		c->is_dump = false;
		rkweb_dump_stop();
	}
	/* lwIP already freed the pcb here */
	c->pcb = NULL;
	c->used = false;
}

static err_t rkweb_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
	struct rkweb_conn *c = arg;

	if (c) {
		c->last_ms = get_timer(0);
		c->dump_acked += len;
	}
	return ERR_OK;
}

static err_t rkweb_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
	struct rkweb_conn *c = NULL;
	int i;

	if (err != ERR_OK)
		return err;

	for (i = 0; i < RKWEB_MAX_CONN; i++) {
		if (!pool[i].used) {
			c = &pool[i];
			break;
		}
	}
	if (!c) {
		printf("rkweb: no free connection slot, dropping SYN\n");
		tcp_abort(pcb);
		return ERR_ABRT;
	}

	memset(c, 0, sizeof(*c));
	c->used = true;
	c->pcb = pcb;
	c->state = ST_HEAD;
	c->last_ms = get_timer(0);
	tcp_arg(pcb, c);
	tcp_recv(pcb, rkweb_recv);
	tcp_err(pcb, rkweb_err);
	tcp_sent(pcb, rkweb_sent);

	return ERR_OK;
}

int rkweb_http_bind(void)
{
	struct rkweb *w = &g_rkweb;
	struct tcp_pcb *pcb;

	pcb = tcp_new();
	if (!pcb)
		return -ENOMEM;
	if (tcp_bind(pcb, IP_ADDR_ANY, w->port) != ERR_OK) {
		tcp_close(pcb);
		return -EADDRINUSE;
	}
	pcb = tcp_listen(pcb);
	if (!pcb) {
		tcp_close(pcb);
		return -ENOMEM;
	}
	tcp_accept(pcb, rkweb_accept);
	w->listen = pcb;

	return 0;
}

void rkweb_http_unbind(void)
{
	struct rkweb *w = &g_rkweb;
	int i;

	for (i = 0; i < RKWEB_MAX_CONN; i++) {
		if (pool[i].used)
			conn_abort(&pool[i]);
	}
	rkweb_dump_stop();
	if (w->listen) {
		tcp_close(w->listen);
		w->listen = NULL;
	}
}

void rkweb_http_poll(void)
{
	ulong now = get_timer(0);
	int i;

	for (i = 0; i < RKWEB_MAX_CONN; i++) {
		struct rkweb_conn *c = &pool[i];

		if (!c->used)
			continue;
		conn_pump(c);
		if (!c->used)
			continue;
		if (c->state == ST_BODY) {
			if (now - c->last_ms > RKWEB_STALL_MS) {
				printf("rkweb: upload stalled\n");
				g_job.abort = true;
				conn_abort(c);
			}
		} else if (c->state == ST_HEAD) {
			if (now - c->last_ms > RKWEB_IDLE_MS) {
				printf("rkweb: idle connection dropped\n");
				conn_abort(c);
			}
		} else if (c->state == ST_DUMP) {
			/* 导出时对端一直不收，收尾避免卡住槽位 */
			if (now - c->last_ms > RKWEB_STALL_MS) {
				printf("rkweb: export stalled, dropping it\n");
				conn_abort(c);
			}
		} else if (c->state == ST_SEND) {
			/* 数据迟迟发不出去（对端不 ACK），兜底回收槽位 */
			if (now - c->last_ms > RKWEB_DRAIN_MS) {
				printf("rkweb: response timeout, queued %u/%u + %u/%u\n",
				       c->out_off[0], c->out_len[0],
				       c->out_off[1], c->out_len[1]);
				conn_abort(c);
			}
		}
	}
}

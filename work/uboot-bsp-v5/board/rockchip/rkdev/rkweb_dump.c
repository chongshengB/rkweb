// SPDX-License-Identifier: GPL-2.0+
/*
 * rkweb - partition export.
 *
 * Hands one window at a time to the HTTP layer, which pushes it into lwIP and
 * pulls the next one when the socket drains, so a multi-hundred MB partition
 * never has to fit in RAM.
 */

#include <blk.h>
#include <cpu_func.h>
#include <malloc.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <vsprintf.h>

#include "rkweb.h"

#define RKWEB_DUMP_WIN		65536
#define RKWEB_DUMP_ALIGN	4096

struct rkweb_dump g_dump;

static u8 *dump_buf;
static u32 dump_win;

bool rkweb_dump_busy(void)
{
	return g_dump.active;
}

int rkweb_dump_start(struct blk_desc *desc, u64 off, u64 size)
{
	struct rkweb_dump *d = &g_dump;
	u64 end;
	u32 win;

	if (d->active)
		return -EBUSY;
	if (!desc || !desc->blksz || !size)
		return -EINVAL;
	if ((off % desc->blksz) || (size % desc->blksz))
		return -EINVAL;

	end = off + size;
	if (end < off || end > (u64)desc->lba * desc->blksz)
		return -EINVAL;

	win = RKWEB_DUMP_WIN / desc->blksz * desc->blksz;
	if (!win)
		return -EINVAL;

	if (dump_buf && dump_win != win) {
		free(dump_buf);
		dump_buf = NULL;
	}
	if (!dump_buf) {
		dump_buf = memalign(RKWEB_DUMP_ALIGN, win);
		if (!dump_buf)
			return -ENOMEM;
		dump_win = win;
	}

	d->seq++;
	d->desc = desc;
	d->off = off;
	d->size = size;
	d->got = 0;
	d->len = 0;
	d->pos = 0;
	d->win = win;
	d->buf = dump_buf;
	d->active = true;

	printf("rkweb: export %llu bytes at %llu (%u KiB window)\n",
	       (unsigned long long)size, (unsigned long long)off, win >> 10);

	return 0;
}

int rkweb_dump_next(u8 **buf, u32 *len)
{
	struct rkweb_dump *d = &g_dump;
	lbaint_t lba;
	u64 left;
	u32 blocks;

	if (!d->active)
		return -ENODEV;

	if (d->pos < d->len) {
		*buf = d->buf + d->pos;
		*len = d->len - d->pos;
		d->pos = d->len;
		return (int)*len;
	}

	left = d->size - d->got;
	if (!left)
		return 0;

	blocks = min(d->win, (u32)left) / d->desc->blksz;
	if (!blocks)
		return 0;

	lba = (lbaint_t)(d->off / d->desc->blksz +
			 d->got / d->desc->blksz);

	invalidate_dcache_range((ulong)d->buf,
				(ulong)d->buf + blocks * d->desc->blksz);
	if (blk_dread(d->desc, lba, blocks, d->buf) != blocks) {
		printf("rkweb: export read failed at lba %lu\n",
		       (unsigned long)lba);
		return -EIO;
	}
	invalidate_dcache_range((ulong)d->buf,
				(ulong)d->buf + blocks * d->desc->blksz);

	d->got += (u64)blocks * d->desc->blksz;
	d->len = blocks * d->desc->blksz;
	d->pos = d->len;

	*buf = d->buf;
	*len = d->len;

	return (int)d->len;
}

void rkweb_dump_stop(void)
{
	struct rkweb_dump *d = &g_dump;

	if (d->active)
		printf("rkweb: export stopped at %llu/%llu\n",
		       (unsigned long long)d->got,
		       (unsigned long long)d->size);

	d->active = false;
	d->desc = NULL;
	d->len = 0;
	d->pos = 0;
	d->buf = NULL;
}

// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 */

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/glob.h>
#include <linux/kernel.h>
#include <linux/namei.h>
#include <linux/time.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/vmalloc.h>
#ifdef CONFIG_COMPAT
#include <linux/compat.h>
#endif
#include "ccci_config.h"
#include "ccci_common_config.h"
#include "ccci_bm.h"
#include "port_proxy.h"
#include "port_char.h"
#include "port_smem.h"
#include "ccci_fsm.h"

#define MAX_QUEUE_LENGTH 32

unsigned int port_char_dev_poll(struct file *fp,
	struct poll_table_struct *poll)
{
	struct port_t *port = fp->private_data;
	unsigned int mask = 0;
	int md_state = ccci_fsm_get_md_state();

	CCCI_DEBUG_LOG(0, CHAR, "poll on %s\n", port->name);
	poll_wait(fp, &port->rx_wq, poll);
	/* TODO: lack of poll wait for Tx */
	if (!skb_queue_empty(&port->rx_skb_list))
		mask |= POLLIN | POLLRDNORM;
	if (port_write_room_to_md(port) > 0)
		mask |= POLLOUT | POLLWRNORM;
	if (port->rx_ch == CCCI_UART1_RX &&
	    md_state != READY &&
		md_state != EXCEPTION) {
		/* notify MD logger to save its log
		 * before md_init kills it
		 */
		mask |= POLLERR;
		CCCI_NORMAL_LOG(0, CHAR,
			"poll error for MD logger at state %d,mask=%d\n",
			md_state, mask);
	}

	return mask;
}

static const struct file_operations char_dev_fops = {
	.owner = THIS_MODULE,
	.open = &port_dev_open, /*use default API*/
	.read = &port_dev_read, /*use default API*/
	.write = &port_dev_write, /*use default API*/
	.release = &port_dev_close,/*use default API*/
	.unlocked_ioctl = &port_dev_ioctl,/*use default API*/
#ifdef CONFIG_COMPAT
	.compat_ioctl = &port_dev_compat_ioctl,/*use default API*/
#endif
	.poll = &port_char_dev_poll,/*use port char self API*/
	.mmap = &port_dev_mmap,
};

static void port_char_md_state_notify(struct port_t *port, unsigned int state)
{
	struct sk_buff *skb = NULL;
	unsigned long flags;

	switch (state) {
	case GATED:
		/* when MD is stopped, the skb list of ccci_fs should be clean */
		if (port->rx_ch == CCCI_FS_RX)
			CCCI_NORMAL_LOG(0, FSM, "[%s]cccifs + GATED\n", __func__);

		if (port->flags & PORT_F_CLEAN) {
			spin_lock_irqsave(&port->rx_skb_list.lock, flags);
			while ((skb = __skb_dequeue(&port->rx_skb_list)) != NULL)
				ccci_free_skb(skb);
			spin_unlock_irqrestore(&port->rx_skb_list.lock, flags);
		}

		break;
	default:
		break;
	};
}

static int port_char_init(struct port_t *port)
{
	struct cdev *dev = NULL;
	int ret = 0;
	int tty_ret = 0;

	CCCI_DEBUG_LOG(0, CHAR,
		"char port %s is initializing\n", port->name);
	port->rx_length_th = MAX_QUEUE_LENGTH;
	port->skb_from_pool = 1;
	port->interception = 0;
	if (port->flags & PORT_F_WITH_CHAR_NODE) {
		dev = kmalloc(sizeof(struct cdev), GFP_KERNEL);
		if (unlikely(!dev)) {
			CCCI_ERROR_LOG(0, CHAR,
				"alloc char dev fail!!\n");
			return -1;
		}
		cdev_init(dev, &char_dev_fops);
		dev->owner = THIS_MODULE;
		ret = cdev_add(dev, MKDEV(port->major,
				port->minor_base + port->minor), 1);
		ret = ccci_register_dev_node(port->name, port->major,
				port->minor_base + port->minor);
		port->flags |= PORT_F_ADJUST_HEADER;
	}

	if (port->rx_ch == CCCI_UART2_RX) {
		/* Expose the AT port as a standard tty (/dev/ttyCCCI0) on top
		 * of this same port_t; the char node keeps working as before.
		 */
		tty_ret = ccci_tty_port_register(port);
		if (tty_ret)
			CCCI_ERROR_LOG(0, CHAR,
				"register tty front-end for %s fail, ret=%d\n",
				port->name, tty_ret);
	}

	return ret;
}

#if IS_ENABLED(CONFIG_MTK_ECCCI_C2K_USB)
static usb_upstream_buffer_cb_t usb_upstream_cb;
void ccci_c2k_set_usb_callback(usb_upstream_buffer_cb_t callback)
{
	usb_upstream_cb = callback;
}
EXPORT_SYMBOL(ccci_c2k_set_usb_callback);

static int c2k_req_push_to_usb(struct port_t *port, struct sk_buff *skb)
{
	int read_len, read_count, ret = 0;
	int c2k_ch_id;
	int ppp_rx_ch = CCCI_C2K_PPP_RX;

	if (port->rx_ch == ppp_rx_ch)
		c2k_ch_id = DATA_PPP_CH_C2K-1;
	else if (port->rx_ch == CCCI_MD_LOG_RX)
		c2k_ch_id = MDLOG_CH_C2K-2;
	else {
		ret = -ENODEV;
		CCCI_ERROR_LOG(0, CHAR,
			"Err: wrong ch_id(%d) from usb bypass\n", port->rx_ch);
		return ret;
	}

	/* calculate available data */
	read_len = skb->len - sizeof(struct ccci_header);
	/* remove CCCI header */
	skb_pull(skb, sizeof(struct ccci_header));

retry_push:
	/* push to usb: USB_RAWBULK_READY: requires C2K USB driver */
	if (!usb_upstream_cb) {
		CCCI_ERROR_LOG(0, CHAR,
				"usb upstream callback is not set\n");
		return -EINVAL;
	}
	read_count = usb_upstream_cb(c2k_ch_id, skb->data, read_len);

	CCCI_DEBUG_LOG(0, CHAR,
		"data push to usb bypass (ch%d)(%d)\n",
		port->rx_ch, read_count);

	if (read_count > 0) {
		skb_pull(skb, read_count);
		read_len -= read_count;
		if (read_len > 0)
			goto retry_push;
		else if (read_len == 0)
			ccci_free_skb(skb);
		else if (read_len < 0)
			CCCI_ERROR_LOG(0, CHAR,
				"read_len error, check why come here\n");
	} else {
		CCCI_NORMAL_LOG(0, CHAR, "usb buf full\n");
		msleep(20);
		goto retry_push;
	}

	return read_len;

}
#endif

/*
 * mainline runs no ccci_mdinit, so nothing answers the MD's FS requests on
 * ch14 and the modem stalls there during boot.  Reply framing mirrors what
 * the vendor daemon writes back, see doc/CCCI_FS_RE_HANDOFF.md section 7:
 *
 *   [ccci header][u32 op | 0xffff0000][u32 n_entry][u32 len_i][data_i]...
 *
 * data[0] keeps only the low 31 bits of the request, data[1] is the total
 * frame length, channel becomes CCCI_FS_TX and seq/assert/reserved are
 * echoed.
 */
#define CCCI_FS_OP_OPEN		0x1001
#define CCCI_FS_OP_SEEK		0x1002
#define CCCI_FS_OP_READ		0x1003
#define CCCI_FS_OP_CLOSE	0x1005
#define CCCI_FS_OP_CREATE_DIR	0x1007
#define CCCI_FS_OP_GET_SIZE	0x1009
#define CCCI_FS_OP_GET_ATTR	0x1010
#define CCCI_FS_OP_FIND_FIRST	0x1012
#define CCCI_FS_OP_FIND_NEXT	0x1013
#define CCCI_FS_OP_FIND_CLOSE	0x1014
#define CCCI_FS_OP_UNLOCK_ALL	0x1016
#define CCCI_FS_OP_SHUT_DOWN	0x1017
#define CCCI_FS_OP_RESTORE	0x1021
#define CCCI_FS_OP_CMPT_WRITE	0x1024
#define CCCI_FS_OP_GET_INFO	0x1025
#define CCCI_FS_OP_MOVE		0x100c
#define CCCI_FS_OP_DELETE	0x100f
#define CCCI_FS_OP_CMPT_READ	0x1026

#define CCCI_FS_MAX_REQ_TLV	4
#define CCCI_FS_MAX_RSP_TLV	5
#define FS_ZERO_DATA_LEN	4096
#define FS_PATH_MAX		64
#define FS_HANDLE_MAX		1000
#define FS_ERR_NOT_FOUND	((u32)-9)
#define FS_ERR_BAD_HANDLE	(-10)
#define FS_ERR_IO		(-18)
/* 0x1026 reply is hdr(16)+8+{8,4,4,nread,4} TLVs = 64 + ALIGN(nread,4), and
 * ccci_alloc_skb() rejects anything above SKB_4K (CCCI_MTU+128 = 3584).
 * Stock mdinit is capped even lower by port_dev_write()'s
 * CCCI_MTU + header_len (3456+20), so the MD already has to cope with a
 * short nread and re-issue at off += nread.
 */
#define FS_READ_MAX_DATA	3408

struct fs_tlv {
	u32 len;
	const void *data;
};

/*
 * mdinit maps ENOENT to -9 (see its errno switch: 2 -> -9, 13 -> -16,
 * 24 -> -5, else -18), and the MD forwards that straight through as the
 * FS_OP_OPEN handle / CMPT_READ status.  The device's own nv_mini_dump
 * confirms which paths are absent on real hardware:
 *
 *   [path:Z:\FACTORY4952155F.log][ret:4097]FS_OP_OPEN[hd:-9] @202
 *   [path:Z:\NVRA56C1012.log][ret:4097]CMPTR fail[fs_ret:-9][handle:-1]@977
 *   [path:X:\nv_config][ret:4097]FS_OP_OPEN[hd:-9] @202
 *
 * X:\DEV_INFO does exist (protect1/protect2:/md/DEV_INFO, 16 bytes, both
 * images identical) and the MD reads it to feed SST_Verify_HRID, so the
 * responder has to hand back the real bytes instead of zeros.  Same for
 * X:\MTBT_000 (LID 0xF00A) and the rest of the drive, and for Z:\ (nvdata)
 * with its NVRAM LID records (LID 0xF008 lives in
 * Z:\NVRAM\NVD_IMEI\NV0S_000; serving zeros there made its recovery read
 * fail with 4224 and assert).  X:/Z:/T: are served live from the device's
 * own mounted partitions -- there is no embedded fallback image, so a path
 * that is missing on the partition answers -9 exactly like stock.
 */

/*
 * Paths that are absent on real hardware as well, and which the responder must
 * keep answering -9 for.  X:\nv_config used to be listed here, but the modem
 * opens it with FS_CREATE after init_index 11 -- stock creates it, so the plain
 * open path has to be reachable (see fs_vfs_bind()).
 */
static const char * const fs_absent[] = { NULL };
static int fs_open_log = 64;

static const u8 fs_zero_data[FS_ZERO_DATA_LEN];
static atomic_t fs_handle_seq = ATOMIC_INIT(0);
static char fs_handle_path[FS_HANDLE_MAX + 1][FS_PATH_MAX];
static u32 fs_handle_size[FS_HANDLE_MAX + 1];
static u32 fs_pos[FS_HANDLE_MAX + 1];
static loff_t fs_wpos[FS_HANDLE_MAX + 1];
/* read position keyed by path: the MD's 0x1026 continuation reads
 * (steps=0x8, off=0) have to keep advancing even if the echoed handle
 * is 0/unstable, so never rely on the handle slot alone. */
#define FS_RPOS_N 24
static struct fs_rpos {
	char path[FS_PATH_MAX];
	u32 pos;
} fs_rpos[FS_RPOS_N];
static u32 fs_rpos_next;

/* CMPT_WRITE persistence: 0 = stock-less accounting only, 1 = flush to the
 * live partition (Android's ccci_mdinit/ccci_fsd writes through). */
static unsigned int ccci_fs_write = 1;   /* commit MD NV writes; 0 = accounting only (breaks MD read-back) */
module_param_named(fs_write, ccci_fs_write, uint, 0644);
MODULE_PARM_DESC(fs_write, "flush CCCI FS CMPT_WRITE data to the live partition");

/*
 * Two op-level behaviours that used to be faked, kept switchable so they can
 * be A/B'd on the device without a rebuild (see MODEM-NOT-READY §18):
 *   attr_check  0x1010 GetAttributes answers whether the path exists instead
 *               of a blanket status 0.
 *   create_dir  0x1007 CreateDir really mkdirs inside the mapped drive,
 *               instead of answering success and creating nothing.
 */
static unsigned int ccci_fs_attr_check = 1;
module_param_named(attr_check, ccci_fs_attr_check, uint, 0644);
MODULE_PARM_DESC(attr_check, "0x1010 GetAttributes: 1 = report existence, 0 = old blanket status 0");

static unsigned int ccci_fs_create_dir = 1;
module_param_named(create_dir, ccci_fs_create_dir, uint, 0644);
MODULE_PARM_DESC(create_dir, "0x1007 CreateDir: 1 = real mkdir, 0 = old bare status 0");

static u8 fs_handle_used[FS_HANDLE_MAX + 1];
static struct file *fs_handle_file[FS_HANDLE_MAX + 1];
static u8 fs_vfs_buf[FS_READ_MAX_DATA];
static u32 fs_cont_cnt;
unsigned long ccci_fs_rx_jiffies;

static void fs_handle_file_close(u32 h)
{
	if (h == 0 || h > FS_HANDLE_MAX)
		return;
	if (fs_handle_file[h]) {
		filp_close(fs_handle_file[h], NULL);
		fs_handle_file[h] = NULL;
	}
}

/*
 * fs_handle_used[] marks a slot as live; without it the plain modulo
 * allocator below wrapped every MD session (~2700 allocations per cycle
 * against FS_HANDLE_MAX=1000 and only ~84 closes) and handed MD a handle
 * whose slot had been re-bound to an unrelated file.
 *
 * Called from fsm_routine_start(): the MD is dead at that point, so every
 * handle it may still be holding is stale.
 */
void ccci_fs_handles_reset(void)
{
	unsigned int i;

	for (i = 1; i <= FS_HANDLE_MAX; i++)
		fs_handle_file_close(i);
	memset(fs_handle_path, 0, sizeof(fs_handle_path));
	memset(fs_handle_size, 0, sizeof(fs_handle_size));
	memset(fs_pos, 0, sizeof(fs_pos));
	memset(fs_wpos, 0, sizeof(fs_wpos));
	memset(fs_rpos, 0, sizeof(fs_rpos));
	fs_rpos_next = 0;
	memset(fs_handle_used, 0, sizeof(fs_handle_used));
	atomic_set(&fs_handle_seq, 0);
	fs_cont_cnt = 0;
}

static void fs_path_ascii(const u8 *utf16, u32 len, char *out, u32 outsz)
{
	u32 i, n = 0;

	for (i = 0; i + 1 < len && n + 1 < outsz; i += 2) {
		if (!utf16[i] && !utf16[i + 1])
			break;
		out[n++] = utf16[i + 1] ? '?' : (char)utf16[i];
	}
	out[n] = '\0';
}

/* the modem sometimes spells a path with a doubled separator
 * ("Z:\NVRAM\NVD_IMEI\\NV01_000"); collapse them so handle lookups, the
 * bin-region suffix match and the logs all see one canonical string
 */
static void fs_path_clean(char *p)
{
	char *d = p;

	if (!p || !*p)
		return;
	while (p[0]) {
		*d++ = p[0];
		if (p[0] == '\\')
			while (p[1] == '\\')
				p++;
		p++;
	}
	*d = '\0';
}

static bool fs_drive_known(char d);

/*
 * A real request always starts "<drive>:\\".  A continuation fragment of a
 * chunked 0x1024 has record bytes there instead, which is what this test is
 * for -- but it used to accept only X:/Y:/Z:, so a genuine CMPT_WRITE to T: or
 * S: was misfiled as a fragment by port_fs_dispatch() and dropped *without a
 * reply*, leaving the MD waiting on an FS round trip it can only escape by
 * asserting.  The MD does write outside X:/Z: on stock (nvcfg/mdota/nv/* is
 * rewritten every boot), so accept every drive ccci_mdinit maps.
 */
static bool fs_path_ok(const char *p)
{
	return p[1] == ':' && p[2] == '\\' && fs_drive_known(p[0]);
}

static int fs_is_absent(const char *path)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(fs_absent); i++) {
		if (!fs_absent[i])
			break;
		if (!strcmp(fs_absent[i], path))
			return 1;
	}
	return 0;
}

/*
 * The modem writes its own diagnostics (nv_boot_trace, nv_mini_dump, the
 * factory/NVRA logs) through the very same 0x1024 CMPT_WRITE path it uses for
 * NV records.  Those are not NV state -- they are the only view we have of why
 * the MD aborted -- so they are allowed to land even when write-through is
 * off.  NV records (Z:\NVRAM\*, X:/Y: LIDs, BITMAP, ...) still need
 * ccci_port.fs_write=1, because our create/delete semantics are not complete
 * enough to let the modem rewrite them safely.
 */
static bool fs_wr_log_path(const char *path)
{
	static const char * const names[] = { "nv_boot_trace", "nv_mini_dump" };
	size_t l = strlen(path);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(names); i++)
		if (strstr(path, names[i]))
			return true;
	if (strstr(path, "nv_config"))
		return true;
	return l > 4 && !strcmp(path + l - 4, ".log");
}

static u32 fs_rpos_get(const char *path)
{
	unsigned int i;

	for (i = 0; i < FS_RPOS_N; i++)
		if (fs_rpos[i].path[0] && !strcmp(fs_rpos[i].path, path))
			return fs_rpos[i].pos;
	return 0;
}

static void fs_rpos_set(const char *path, u32 pos)
{
	unsigned int i;

	for (i = 0; i < FS_RPOS_N; i++)
		if (!strcmp(fs_rpos[i].path, path)) {
			fs_rpos[i].pos = pos;
			return;
		}
	i = fs_rpos_next++ % FS_RPOS_N;
	strscpy(fs_rpos[i].path, path, sizeof(fs_rpos[i].path));
	fs_rpos[i].pos = pos;
}

static u32 fs_handle_alloc(const char *path)
{
	u32 h, i;

	for (i = 0; i < FS_HANDLE_MAX; i++) {
		h = ((u32)atomic_inc_return(&fs_handle_seq) % FS_HANDLE_MAX) + 1;
		if (!fs_handle_used[h])
			break;
	}
	if (i == FS_HANDLE_MAX) {
		h = ((u32)atomic_inc_return(&fs_handle_seq) % FS_HANDLE_MAX) + 1;
		CCCI_NORMAL_LOG(0, CHAR,
				"FS handle table full, reusing hd=%u\n", h);
	}
	fs_handle_file_close(h);
	fs_handle_used[h] = 1;
	fs_handle_size[h] = 0;
	fs_pos[h] = 0;
	fs_wpos[h] = 0;
	if (path)
		strscpy(fs_handle_path[h], path, sizeof(fs_handle_path[h]));
	else
		fs_handle_path[h][0] = '\0';
	return h;
}

static void fs_handle_release(u32 h)
{
	if (h <= FS_HANDLE_MAX) {
		fs_handle_file_close(h);
		fs_handle_used[h] = 0;
		fs_handle_path[h][0] = '\0';
		fs_handle_size[h] = 0;
		fs_pos[h] = 0;
		fs_wpos[h] = 0;
	}
}

/* ---- live-partition backend (what ccci_mdinit does in Android) -------- */

/*
 * init-rootfs.c mounts the phone's own nvdata / protect1+2 / mdota
 * partitions under /mnt/vendor/ (as /newroot/mnt/vendor/... before its
 * switch_root).  FS requests are served from those files when they exist;
 * the embedded blobs stay as the per-file fallback, so the modem sees the
 * live NVRAM state instead of this image's boot-time snapshot.
 *
 * port_fs_reply() runs in the CCIF rxq worker (process context), so the
 * sleeping file IO below is fine.  Handles are serialised by the single FS
 * channel, hence the shared fs_vfs_buf.  Writes only update the in-RAM
 * accounting for now, they are not flushed to the partition yet.
 */
#define FS_VPATH_MAX	256

struct fs_vfs_map {
	char drive;
	const char * const *base;
	unsigned int nbase;
};

static const char * const fs_vfs_x[] = {
	"/mnt/vendor/protect_f/md", "/mnt/vendor/protect_s/md",
	"/newroot/mnt/vendor/protect_f/md", "/newroot/mnt/vendor/protect_s/md",
};
/* Y: is protect2.  The modem mirrors every X: LID onto Y: with FS_OP_MOVE
 * (0x100c); with Y: unmapped the mirror silently diverged (MTBT_000 differed
 * between the two partitions) and nvram_integrity_check asserted.
 */
static const char * const fs_vfs_y[] = {
	"/mnt/vendor/protect_s/md", "/newroot/mnt/vendor/protect_s/md",
};
static const char * const fs_vfs_z[] = {
	"/mnt/vendor/nvdata/md", "/newroot/mnt/vendor/nvdata/md",
};
static const char * const fs_vfs_t[] = {
	"/mnt/vendor/mdota", "/newroot/mnt/vendor/mdota",
};
static const char * const fs_vfs_s[] = {
	"/mnt/vendor/nvcfg", "/newroot/mnt/vendor/nvcfg",
};
static const char * const fs_vfs_o[] = {
	"/mnt/vendor/md_sec", "/newroot/mnt/vendor/md_sec",
};
static const char * const fs_vfs_v[] = {
	"/mnt/vendor/nvdata/md_cmn", "/newroot/mnt/vendor/nvdata/md_cmn",
};
static const char * const fs_vfs_w[] = {
	"/vendor/firmware", "/newroot/vendor/firmware", "/lib/firmware",
};
static const char * const fs_vfs_r[] = {
	"/vendor/etc/md", "/newroot/vendor/etc/md",
};
static const char * const fs_vfs_q[] = {
	"/data/vendor_de/md", "/newroot/data/vendor_de/md",
};
static const char * const fs_vfs_u[] = {
	"/data/vendor/mdlpm", "/newroot/data/vendor/mdlpm",
};
static const char * const fs_vfs_m[] = {
	"/data/vendor/olog", "/newroot/data/vendor/olog",
};

/*
 * The drive table, read out of stock ccci_mdinit itself: the letters are
 * matched at .text 0x25ed0..0x260d0 ("Z:".."M:" as a u16 prefix) and index a
 * 12-entry table of inline base paths (.data 0x38200, stride 0x24).
 *
 *   Z -> /mnt/vendor/nvdata/md      X -> /mnt/vendor/protect_f/md
 *   Y -> /mnt/vendor/protect_s/md   W -> /vendor/firmware
 *   V -> /mnt/vendor/nvdata/md_cmn  U -> /data/vendor/mdlpm
 *   T -> /vendor/etc/mdota          S -> /mnt/vendor/nvcfg
 *   R -> /vendor/etc/md             Q -> /data/vendor_de/md
 *   O -> /mnt/vendor/md_sec         M -> /data/vendor/olog
 *
 * (T: is served from /mnt/vendor/mdota here because that is the mount point
 * init-rootfs gives the mcf_ota_a partition; /vendor/etc/mdota is a symlink
 * to it on stock.)
 *
 * S: was the gap that mattered most: nvcfg is not mdota, it is the modem's own
 * NV item store.  /mnt/vendor/nvcfg/mdota/nv/<decimal-lid>_<idx> is written by
 * the MD on every Android boot and read back on the next one (captured
 * 2026-12-10 22:56: 149_0 22408 B, 159_0 6408 B, both freshly rewritten by
 * that boot).  The census showed the MD asking for S:\mdota\nv\{149,156}_0
 * 102 times per boot and always getting -9, because this table had no 'S'.
 */
static const struct fs_vfs_map fs_vfs_maps[] = {
	{ 'Z', fs_vfs_z, ARRAY_SIZE(fs_vfs_z) },
	{ 'X', fs_vfs_x, ARRAY_SIZE(fs_vfs_x) },
	{ 'Y', fs_vfs_y, ARRAY_SIZE(fs_vfs_y) },
	{ 'T', fs_vfs_t, ARRAY_SIZE(fs_vfs_t) },
	{ 'S', fs_vfs_s, ARRAY_SIZE(fs_vfs_s) },
	{ 'O', fs_vfs_o, ARRAY_SIZE(fs_vfs_o) },
	{ 'V', fs_vfs_v, ARRAY_SIZE(fs_vfs_v) },
	{ 'W', fs_vfs_w, ARRAY_SIZE(fs_vfs_w) },
	{ 'R', fs_vfs_r, ARRAY_SIZE(fs_vfs_r) },
	{ 'Q', fs_vfs_q, ARRAY_SIZE(fs_vfs_q) },
	{ 'U', fs_vfs_u, ARRAY_SIZE(fs_vfs_u) },
	{ 'M', fs_vfs_m, ARRAY_SIZE(fs_vfs_m) },
};

static bool fs_drive_known(char d);

static const struct fs_vfs_map *fs_vfs_map(const char *path)
{
	unsigned int i;

	if (path[1] != ':' || path[2] != '\\')
		return NULL;
	for (i = 0; i < ARRAY_SIZE(fs_vfs_maps); i++)
		if (fs_vfs_maps[i].drive == path[0])
			return &fs_vfs_maps[i];
	return NULL;
}

static bool fs_drive_known(char d)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(fs_vfs_maps); i++)
		if (fs_vfs_maps[i].drive == d)
			return true;
	return false;
}

static int fs_vfs_build(const char *path, const char *base, char *out,
			size_t outsz)
{
	const char *p = path + 3;
	size_t o;

	if (!*p)
		return -1;
	o = scnprintf(out, outsz, "%s/", base);
	if (o + 1 >= outsz)
		return -1;
	for (; *p; p++) {
		if (p[0] == '.' && p[1] == '.')
			return -1;
		if (o + 1 >= outsz)
			return -1;
		out[o++] = *p == '\\' ? '/' : *p;
	}
	out[o] = '\0';
	return 0;
}

static struct file *fs_vfs_open(const char *path, char *vp, size_t vpsz)
{
	const struct fs_vfs_map *map = fs_vfs_map(path);
	struct file *f;
	unsigned int i;

	if (!map)
		return NULL;
	for (i = 0; i < map->nbase; i++) {
		char vpath[FS_VPATH_MAX];

		if (fs_vfs_build(path, map->base[i], vpath,
				 sizeof(vpath)) != 0)
			return NULL;
		/*
		 * Kernel threads resolve absolute paths against nullfs since the
		 * 7.3 VFS rework (chroot_fs_refs() skips PF_KTHREAD and PID 1 is
		 * no longer created with CLONE_FS).  This reply runs in the CCIF
		 * rxq kworker, so switch to PID 1's root for the lookup: the
		 * initramfs before switch_root, the real rootfs afterwards.
		 * Otherwise every live file returns -ENOENT and the modem gets
		 * zero-filled NV data (HRID check fails, SST_secure.c:409).
		 */
		scoped_with_init_fs()
			f = filp_open(vpath, O_RDONLY | O_LARGEFILE, 0);
		if (!IS_ERR(f)) {
			if (vp && vpsz)
				strscpy(vp, vpath, vpsz);
			return f;
		}
	}
	return NULL;
}

static struct file *fs_vfs_open_flags(const char *path, char *vp, size_t vpsz,
				      int flags, umode_t mode)
{
	const struct fs_vfs_map *map = fs_vfs_map(path);
	struct file *f;
	unsigned int i;

	if (!map)
		return NULL;
	for (i = 0; i < map->nbase; i++) {
		char vpath[FS_VPATH_MAX];

		if (fs_vfs_build(path, map->base[i], vpath,
				 sizeof(vpath)) != 0)
			return NULL;
		scoped_with_init_fs()
			f = filp_open(vpath, flags, mode);
		if (!IS_ERR(f)) {
			if (vp && vpsz)
				strscpy(vp, vpath, vpsz);
			return f;
		}
	}
	return NULL;
}

/* FS_OP_DELETE: the modem resets a record by deleting it and then creating it
 * again.  Zeroing the file is the safe equivalent -- the following OPEN with
 * FS_CREATE then writes it from offset 0 and nothing of the old record can
 * survive as a stale tail -- and unlike unlink() it can never remove a factory
 * file.  A folder wipe ("Z:\\NVRAM\\NVD_IMEI\\.") just succeeds.
 */
static int fs_vfs_trunc(const char *path)
{
	struct file *f;

	if (path[0] == '\0' || path[strlen(path) - 1] == '.' ||
	    path[strlen(path) - 1] == '\\')
		return 0;	/* folder wipe: individual files are truncated */
	f = fs_vfs_open_flags(path, NULL, 0, O_WRONLY | O_TRUNC, 0);
	if (!f)
		return -ENOENT;
	fput(f);
	return 0;
}

/* fs/internal.h is not a public header; this driver is built into the Image,
 * so the internal helper can be called directly (as we already do with
 * filp_open above).  filename_mkdirat() does *not* consume the name. */
extern int filename_mkdirat(int dfd, struct filename *name, umode_t mode);

/*
 * 0x1007 CreateDir.  The MD creates S:\mdota and Q:\cacerts\{,crl\,tls\} in
 * its OTA pass; stock ccci_mdinit does the real mkdir.  Answering status 0
 * without creating anything leaves the MD's later opens of those directories
 * failing on a path it believes it just created.
 */
static int fs_vfs_mkdir(const char *path, char *vp, size_t vpsz)
{
	const struct fs_vfs_map *map = fs_vfs_map(path);
	unsigned int i;
	int ret = -ENOENT;

	if (!map)
		return -EINVAL;
	for (i = 0; i < map->nbase; i++) {
		struct filename *name;
		char vpath[FS_VPATH_MAX];

		if (fs_vfs_build(path, map->base[i], vpath,
				 sizeof(vpath)) != 0)
			return -EINVAL;
		name = getname_kernel(vpath);
		if (IS_ERR(name))
			return PTR_ERR(name);
		scoped_with_init_fs() {
			ret = filename_mkdirat(AT_FDCWD, name, 0770);
		}
		putname(name);
		if (ret == 0 || ret == -EEXIST) {
			if (vp && vpsz)
				strscpy(vp, vpath, vpsz);
			return 0;
		}
	}
	return ret;
}

/*
 * FS_OP_RESTORE (0x1021) -- "restore one file from the bin region".
 *
 * Stock ccci_mdinit's handler 0x1c134 calls FS_CCCI_Restore(), which is
 *     NVM_RestoreFromBinRegion_OneFile(path)      (libnvram.so 0x16830)
 * and answers its return value: 0 / -18 EXDEV / -19 ENODEV / -49.  libnvram
 * logs "File is not exist, try to restore from binregion!!!" and the bin
 * region is the raw NV image pair in the nvdata partition:
 *
 *   /mnt/vendor/nvdata/AllMap   144 x 140-byte entries after a 52-byte header
 *                               [u32 type=7][u32 off][u32 len][char name[128]]
 *   /mnt/vendor/nvdata/AllFile  the raw image those offsets index into
 *
 * The modem calls it for Z:\NVRAM\NVD_IMEI\NV01_000 on every boot before the
 * NV scan, i.e. exactly the "slave_raw restore one" step in its trace.  We
 * used to answer 0 without moving a byte, so the record the modem believed it
 * had restored was still the old one and it came back for it on the next boot
 * -- for ever, ~28 s apart.
 */
#define FS_BINREG_ALLMAP	"/mnt/vendor/nvdata/AllMap"
#define FS_BINREG_ALLFILE	"/mnt/vendor/nvdata/AllFile"
#define FS_BINREG_MAP_MAX	(64 * 1024)
#define FS_BINREG_MAP_FIRST	52
#define FS_BINREG_ENT_SIZE	140
#define FS_BINREG_NAME_OFF	12
#define FS_BINREG_NAME_MAX	128
#define FS_BINREG_MAX_LEN	(2 * 1024 * 1024)

static struct file *fs_open_abs(const char *path, int flags, umode_t mode)
{
	struct file *f;

	scoped_with_init_fs()
		f = filp_open(path, flags | O_LARGEFILE, mode);
	return IS_ERR(f) ? NULL : f;
}

/* spec path ("Z:\NVRAM\NVD_IMEI\NV01_000") -> relative "NVRAM/NVD_IMEI/NV01_000" */
static int fs_spec_rel(const char *path, char *out, size_t outsz)
{
	const char *p = path + 3;
	size_t o = 0;

	if (path[1] != ':' || path[2] != '\\' || !*p)
		return -1;
	for (; *p; p++) {
		if (o + 1 >= outsz)
			return -1;
		out[o++] = *p == '\\' ? '/' : *p;
	}
	out[o] = '\0';
	return 0;
}

static int fs_binregion_restore(const char *spec_path)
{
	static u8 *map;
	static u32 map_len;
	char rel[FS_PATH_MAX], suffix[FS_PATH_MAX + 16];
	char ap[FS_VPATH_MAX];
	struct file *mf, *af, *tf;
	loff_t mpos = 0, rpos = 0, wpos = 0;
	u32 off = 0, len = 0, i;
	ssize_t r;
	int ret = -19;

	if (fs_spec_rel(spec_path, rel, sizeof(rel)) != 0)
		return -19;
	scnprintf(suffix, sizeof(suffix), "/nvdata/md/%s", rel);

	if (!map) {
		mf = fs_open_abs(FS_BINREG_ALLMAP, O_RDONLY, 0);
		if (!mf)
			return -19;
		map = kvmalloc(FS_BINREG_MAP_MAX, GFP_KERNEL);
		if (!map) {
			fput(mf);
			return -19;
		}
		r = kernel_read(mf, map, FS_BINREG_MAP_MAX, &mpos);
		fput(mf);
		if (r < FS_BINREG_MAP_FIRST)
			return -19;
		map_len = (u32)r;
	}

	for (i = FS_BINREG_MAP_FIRST; i + FS_BINREG_ENT_SIZE <= map_len;
	     i += FS_BINREG_ENT_SIZE) {
		const u8 *e = map + i;
		const char *name = (const char *)e + FS_BINREG_NAME_OFF;
		size_t nl = strnlen(name, FS_BINREG_NAME_MAX);
		size_t sl = strlen(suffix);

		if (nl <= sl || nl >= FS_BINREG_NAME_MAX)
			continue;
		if (strcmp(name + nl - sl, suffix))
			continue;
		off = *(const u32 *)(e + 4);
		len = *(const u32 *)(e + 8);
		break;
	}
	if (!len || len > FS_BINREG_MAX_LEN)
		return -19;

	af = fs_open_abs(FS_BINREG_ALLFILE, O_RDONLY, 0);
	if (!af)
		return -19;
	tf = fs_vfs_open_flags(spec_path, ap, sizeof(ap),
			       O_WRONLY | O_CREAT | O_TRUNC | O_LARGEFILE,
			       0660);
	if (!tf) {
		fput(af);
		return -19;
	}
	rpos = off;
	{
		u32 done = 0;

		while (done < len) {
			u32 chunk = min_t(u32, len - done, FS_READ_MAX_DATA);
			ssize_t rd = kernel_read(af, fs_vfs_buf, chunk, &rpos);
			ssize_t wr;

			if (rd <= 0) {
				ret = -18;
				break;
			}
			wr = kernel_write(tf, fs_vfs_buf, rd, &wpos);
			if (wr != rd) {
				ret = -18;
				break;
			}
			done += (u32)rd;
		}
		if (done == len)
			ret = 0;
	}
	vfs_fsync(tf, 0);
	fput(tf);
	fput(af);
	CCCI_NORMAL_LOG(0, CHAR,
		"FS restore %s -> %s off=%u len=%u ret=%d\n",
		spec_path, ap, off, len, ret);
	return ret;
}

/* FS_OP_MOVE mirrors an LID from X: (protect1) onto Y: (protect2) with a
 * copy; with no mirror leg the A/B pair drifts apart and the modem's
 * nvram_integrity_check asserts. */
static int fs_vfs_copy(const char *src, const char *dst)
{
	struct file *in, *out;
	loff_t ipos = 0, opos = 0;
	int ret = 0;

	if (!fs_path_ok(src) || !fs_path_ok(dst))
		return -EINVAL;
	in = fs_vfs_open(src, NULL, 0);
	if (!in)
		return -ENOENT;
	out = fs_vfs_open_flags(dst, NULL, 0,
				O_WRONLY | O_CREAT | O_TRUNC | O_LARGEFILE,
				0660);
	if (!out) {
		fput(in);
		return -EIO;
	}
	for (;;) {
		ssize_t r, w;

		r = kernel_read(in, fs_vfs_buf, FS_READ_MAX_DATA, &ipos);
		if (r < 0) {
			ret = (int)r;
			break;
		}
		if (!r)
			break;
		w = kernel_write(out, fs_vfs_buf, r, &opos);
		if (w < 0) {
			ret = (int)w;
			break;
		}
		if (w != r) {
			ret = -EIO;
			break;
		}
	}
	if (!ret)
		vfs_fsync(out, 0);
	fput(out);
	fput(in);
	return ret;
}

/*
 * @create: the modem opened the path with FS_CREATE/FS_CREATE_ALWAYS, which
 * stock ccci_mdinit satisfies by creating the file (O_RDWR|O_CREAT, no
 * truncate).  X:\nv_config is exactly this case: it does not exist on either
 * protect partition, the modem opens it after init_index 11 and the whole NV
 * init aborts when the answer is -9 instead of a handle.
 */
static bool fs_vfs_bind(u32 h, const char *path, char *vp, size_t vpsz,
			bool create)
{
	struct file *f;

	if (!h || h > FS_HANDLE_MAX)
		return false;
	if (fs_handle_file[h])
		return true;
	if (create)
		f = fs_vfs_open_flags(path, vp, vpsz,
				      O_RDWR | O_CREAT | O_LARGEFILE, 0660);
	else
		f = fs_vfs_open(path, vp, vpsz);
	if (!f)
		return false;
	fs_handle_file[h] = f;
	fs_handle_size[h] = (u32)i_size_read(file_inode(f));
	return true;
}

static u8 fs_src_logged[128];

/* one line per drive per boot: which store actually serves the modem */
static void fs_vfs_note(const char *path, const char *vp, u32 len)
{
	u8 idx = (u8)path[0];

	if (idx >= ARRAY_SIZE(fs_src_logged) || fs_src_logged[idx])
		return;
	fs_src_logged[idx] = 1;
	CCCI_NORMAL_LOG(0, CHAR, "FS src %c: live file %s len=%u\n",
			path[0], vp, len);
}

/* ---- FindFirst / FindNext / FindClose --------------------------------
 *
 * Until now every enumeration answered -9.  The modem scans
 * Z:\NVRAM\{NVD_IMEI,CALIBRAT,NVD_DATA}\* at boot; NVD_DATA holds the D2
 * data-service records (D2A0_007, D210_004), and they are never loaded when
 * the scan fails (the FS read log only shows the firmware's fixed LID list).
 *
 * Reply contract from stock ccci_mdinit, reproduced in
 * mtk-ccci-userspace/mdinit.py (v865, read off the stock AP-side server):
 *   [u32 handle/status][52-byte dentry][UTF-16LE name + NUL]
 * status 0 = entry, -6 = no more entries, -9 = unmapped path.  FindFirst
 * input blocks are path, required attr, forbidden attr, name capacity.
 * The dentry fields (attr @11, fits @12, two DOS stamps @14/@22, size @28)
 * follow the same reference; the modem only ever uses the name.
 */
#define FS_ERR_FIND_MORE	((u32)-6)

/*
 * Request-op census.
 *
 * Stock AP dispatches 0x1001..0x1026 (38 ops); this responder implements a
 * subset and answers everything else with a bare "status 0", i.e. it silently
 * claims success for ops it does not understand.  The MD's own trace tells us
 * it issues ops we never see in the log (that log is gated behind
 * CCCI_LEGACY_DBG_LOG), so count every request and remember the first path
 * seen for each op.  Reading /sys/module/ccci_port/parameters/ops dumps the
 * whole census, which turns one boot into a definitive list of
 * "which ops does the MD use" and "which of those are we faking".
 */
#define FS_OP_CENSUS_FIRST	0x1001
#define FS_OP_CENSUS_N		0x40	/* 0x1001 .. 0x1040 */
static u32 fs_op_cnt[FS_OP_CENSUS_N];
static u32 fs_op_other;
static char fs_op_first[FS_OP_CENSUS_N][48];

static void fs_op_census(u32 op, const char *path)
{
	u32 i;

	if (op < FS_OP_CENSUS_FIRST || op - FS_OP_CENSUS_FIRST >= FS_OP_CENSUS_N) {
		fs_op_other++;
		return;
	}
	i = op - FS_OP_CENSUS_FIRST;
	if (!fs_op_cnt[i] && path && path[0])
		strscpy(fs_op_first[i], path, sizeof(fs_op_first[i]));
	fs_op_cnt[i]++;
}

static int fs_op_ops_set(const char *val, const struct kernel_param *kp)
{
	unsigned int i;

	for (i = 0; i < FS_OP_CENSUS_N; i++)
		if (fs_op_cnt[i])
			CCCI_NORMAL_LOG(0, CHAR,
				"FS census op=0x%04x cnt=%u first=%s\n",
				FS_OP_CENSUS_FIRST + i, fs_op_cnt[i],
				fs_op_first[i]);
	CCCI_NORMAL_LOG(0, CHAR, "FS census outside 0x1001..0x1040 cnt=%u\n",
		fs_op_other);
	return 0;
}

static int fs_op_ops_get(char *buf, const struct kernel_param *kp)
{
	unsigned int i;
	int n = 0;

	for (i = 0; i < FS_OP_CENSUS_N && n < PAGE_SIZE - 96; i++)
		if (fs_op_cnt[i])
			n += scnprintf(buf + n, PAGE_SIZE - n, "0x%04x %u %s\n",
				FS_OP_CENSUS_FIRST + i, fs_op_cnt[i],
				fs_op_first[i]);
	if (n < PAGE_SIZE - 32)
		n += scnprintf(buf + n, PAGE_SIZE - n, "other %u\n",
			fs_op_other);
	return n;
}

static const struct kernel_param_ops fs_op_ops_param = {
	.set = fs_op_ops_set,
	.get = fs_op_ops_get,
};
module_param_cb(ops, &fs_op_ops_param, NULL, 0644);

/* First carrier file transactions only. Avoid console I/O in the FS worker. */
static char fs_mcf_log[4096];
static size_t fs_mcf_len;

static void fs_mcf_note(const char *path, u32 op, u32 hd, u32 pos, u32 arg,
			s32 result)
{
	size_t len = fs_mcf_len;

	if (len > sizeof(fs_mcf_log) - 144 ||
	    (!strstr(path, ".mcfopota") && !strstr(path, ".mcfnwota")))
		return;

	len += scnprintf(fs_mcf_log + len, sizeof(fs_mcf_log) - len,
			 "%04x hd=%u pos=%u arg=%u ret=%d %s\n",
			 op, hd, pos, arg, result, path);
	/* The serialized dispatcher publishes complete lines to fs_mcf_get(). */
	smp_store_release(&fs_mcf_len, len);
}

static int fs_mcf_get(char *buf, const struct kernel_param *kp)
{
	/* Pair with fs_mcf_note(): the published prefix is immutable. */
	size_t len = smp_load_acquire(&fs_mcf_len);

	memcpy(buf, fs_mcf_log, len);
	return len;
}

static const struct kernel_param_ops fs_mcf_param = {
	.get = fs_mcf_get,
};
module_param_cb(mcf_io, &fs_mcf_param, NULL, 0400);

#define FS_FIND_SLOTS		4
#define FS_FIND_MAX_NAMES	64
#define FS_FIND_NAME_MAX	48

struct fs_find_slot {
	bool used;
	unsigned int idx;
	unsigned int count;
	unsigned int cap;
	char vdir[FS_VPATH_MAX];
	char names[FS_FIND_MAX_NAMES][FS_FIND_NAME_MAX];
};

static struct fs_find_slot fs_find_slots[FS_FIND_SLOTS];
static u8 fs_find_dentry[52];
static u8 fs_find_name[2 * FS_FIND_NAME_MAX + 2];
static u32 fs_find_namelen;

static u32 fs_dos_stamp(const struct timespec64 *ts)
{
	struct tm tm;
	u32 d;

	if (!ts || !ts->tv_sec)
		return 0;
	time64_to_tm(ts->tv_sec, 0, &tm);
	d = (tm.tm_sec & 0x1f) | ((tm.tm_min & 0x3f) << 5) |
	    ((tm.tm_hour & 0x1f) << 11);
	d = (d | 0x60000000) + ((tm.tm_year - 1900) << 25);
	return (d & ~0x01ff0000u) | ((tm.tm_mday & 0x1f) << 16) |
	       ((tm.tm_mday & 0x0f) << 21);
}

/* Fill fs_find_dentry[]/fs_find_name[] for one name inside vdir. */
static void fs_find_fill(const char *vdir, const char *name, u32 cap)
{
	struct file *f;
	struct inode *inode;
	char vfile[FS_VPATH_MAX];
	struct timespec64 ts = { 0 };
	u32 attr = 0, size = 0, stamp, chars, i, slen;

	memset(fs_find_dentry, 0, sizeof(fs_find_dentry));
	memset(fs_find_name, 0, sizeof(fs_find_name));

	if (scnprintf(vfile, sizeof(vfile), "%s/%s", vdir, name) <
	    (int)sizeof(vfile)) {
		scoped_with_init_fs()
			f = filp_open(vfile, O_RDONLY | O_LARGEFILE, 0);
		if (!IS_ERR(f)) {
			inode = file_inode(f);
			size = (u32)i_size_read(inode);
			ts = inode_get_mtime(inode);
			if (S_ISDIR(inode->i_mode))
				attr |= 0x10;
			if (!(inode->i_mode & 0222))
				attr |= 0x01;
			filp_close(f, NULL);
		}
	}
	stamp = fs_dos_stamp(&ts);
	fs_find_dentry[11] = (u8)attr;
	slen = strlen(name);
	chars = slen;
	if (cap && chars > cap - 1)
		chars = cap - 1;
	if (chars > FS_FIND_NAME_MAX - 1)
		chars = FS_FIND_NAME_MAX - 1;
	fs_find_dentry[12] = chars == slen;
	memcpy(fs_find_dentry + 14, &stamp, sizeof(stamp));
	memcpy(fs_find_dentry + 22, &stamp, sizeof(stamp));
	memcpy(fs_find_dentry + 28, &size, sizeof(size));
	for (i = 0; i < chars; i++)
		fs_find_name[i * 2] = (u8)name[i];
	fs_find_namelen = chars * 2 + 2;
}

struct fs_find_scan {
	struct dir_context ctx;
	const char *pat;
	u32 attr;
	u32 forbid;
	struct fs_find_slot *slot;
};

static bool fs_find_actor(struct dir_context *ctx, const char *name, int namelen,
			  loff_t off, u64 ino, unsigned d_type)
{
	struct fs_find_scan *s = container_of(ctx, struct fs_find_scan, ctx);
	char tmp[FS_FIND_NAME_MAX];
	u32 a;

	if (namelen <= 0 || namelen >= FS_FIND_NAME_MAX)
		return true;
	memcpy(tmp, name, namelen);
	tmp[namelen] = '\0';
	if (!glob_match(s->pat, tmp))
		return true;
	a = (d_type == DT_DIR) ? 0x10 : 0;
	if ((s->attr & ~a) || (s->forbid & a))
		return true;
	if (s->slot->count >= FS_FIND_MAX_NAMES)
		return false;
	memcpy(s->slot->names[s->slot->count], tmp, namelen + 1);
	s->slot->count++;
	return true;
}

/* Scan a wildcard path into slot; returns 0 and the resolved vdir. */
static u32 fs_find_scan_dir(const char *dir, const char *pat, u32 attr,
			    u32 forbid, struct fs_find_slot *slot)
{
	const struct fs_vfs_map *map = fs_vfs_map(dir);
	struct fs_find_scan scan;
	struct file *f;
	unsigned int i;
	u32 ret = FS_ERR_NOT_FOUND;

	if (!map)
		return FS_ERR_NOT_FOUND;
	slot->count = 0;
	slot->idx = 0;
	memset(&scan, 0, sizeof(scan));
	scan.ctx.actor = fs_find_actor;
	scan.ctx.count = INT_MAX;
	scan.pat = pat;
	scan.attr = attr;
	scan.forbid = forbid;
	scan.slot = slot;
	for (i = 0; i < map->nbase; i++) {
		char vdir[FS_VPATH_MAX];
		int r;

		if (fs_vfs_build(dir, map->base[i], vdir, sizeof(vdir)) != 0)
			return FS_ERR_NOT_FOUND;
		scoped_with_init_fs()
			f = filp_open(vdir, O_RDONLY | O_LARGEFILE | O_DIRECTORY,
				      0);
		if (IS_ERR(f))
			continue;
		scoped_with_init_fs()
			r = iterate_dir(f, &scan.ctx);
		filp_close(f, NULL);
		if (r >= 0) {
			strscpy(slot->vdir, vdir, sizeof(slot->vdir));
			ret = 0;
			break;
		}
	}
	return ret;
}

static u32 fs_find_first(const char *path, u32 attr, u32 forbid, u32 cap)
{
	char dir[FS_PATH_MAX], pat[FS_FIND_NAME_MAX];
	char *sep;
	struct fs_find_slot *slot = NULL;
	unsigned int i;

	memset(fs_find_dentry, 0, sizeof(fs_find_dentry));
	memset(fs_find_name, 0, sizeof(fs_find_name));
	fs_find_namelen = 0;
	if (strlen(path) >= sizeof(dir))
		return FS_ERR_NOT_FOUND;
	strscpy(dir, path, sizeof(dir));
	sep = strrchr(dir, '\\');
	if (!sep)
		sep = strrchr(dir, '/');
	if (!sep)
		return FS_ERR_NOT_FOUND;
	strscpy(pat, sep + 1, sizeof(pat));
	*sep = '\0';
	if (!pat[0])
		strscpy(pat, "*", sizeof(pat));
	if (strchr(dir, '{') || strchr(dir, '}'))
		return FS_ERR_NOT_FOUND;

	for (i = 0; i < FS_FIND_SLOTS; i++)
		if (!fs_find_slots[i].used) {
			slot = &fs_find_slots[i];
			break;
		}
	if (!slot)
		return FS_ERR_FIND_MORE;

	if (fs_find_scan_dir(dir, pat, attr, forbid, slot))
		return FS_ERR_NOT_FOUND;
	if (!slot->count)
		return FS_ERR_FIND_MORE;
	slot->used = true;
	slot->cap = cap;
	fs_find_fill(slot->vdir, slot->names[0], cap);
	slot->idx = 1;
	return i + 1;
}

static u32 fs_find_next(u32 handle, u32 cap)
{
	struct fs_find_slot *slot;

	if (handle < 1 || handle > FS_FIND_SLOTS)
		return FS_ERR_NOT_FOUND;
	slot = &fs_find_slots[handle - 1];
	if (!slot->used)
		return FS_ERR_NOT_FOUND;
	if (slot->idx >= slot->count) {
		memset(fs_find_dentry, 0, sizeof(fs_find_dentry));
		memset(fs_find_name, 0, sizeof(fs_find_name));
		fs_find_namelen = 0;
		return FS_ERR_FIND_MORE;
	}
	slot->cap = cap;
	fs_find_fill(slot->vdir, slot->names[slot->idx], cap);
	slot->idx++;
	return 0;
}

static void fs_find_close(u32 handle)
{
	if (handle >= 1 && handle <= FS_FIND_SLOTS)
		fs_find_slots[handle - 1].used = false;
}

static u32 fs_field(const u8 *data, u32 len, u32 off)
{
	if (off + sizeof(u32) > len)
		return 0;
	return *(const u32 *)(data + off);
}

static void fs_parse_req(const u8 *grp, u32 glen, const u8 **data, u32 *len,
			 u32 *nout)
{
	u32 off = 8;
	u32 n, i;

	for (i = 0; i < CCCI_FS_MAX_REQ_TLV; i++) {
		data[i] = NULL;
		len[i] = 0;
	}
	*nout = 0;
	if (glen < 8)
		return;
	n = *(const u32 *)(grp + 4);
	*nout = n;
	if (n > CCCI_FS_MAX_REQ_TLV)
		n = CCCI_FS_MAX_REQ_TLV;
	for (i = 0; i < n; i++) {
		u32 l;

		if (off + 4 > glen)
			break;
		l = *(const u32 *)(grp + off);
		off += 4;
		if (l > glen - off)
			l = glen - off;
		data[i] = grp + off;
		len[i] = l;
		off += ALIGN(l, 4);
	}
}

static u32 fs_text(const u8 *in, u32 len, char *out, u32 outsz)
{
	u32 i, n = 0;

	for (i = 0; i < len && n + 1 < outsz; i++) {
		u8 c = in[i];

		if (c == '\n' || c == '\r')
			c = '|';
		else if (c < 0x20 || c > 0x7e)
			break;
		out[n++] = c;
	}
	out[n] = '\0';
	return n;
}

static const char *fs_hex(const u8 *p, u32 len)
{
	static char hex[3 * 48 + 1];
	u32 n = len > 48 ? 48 : len;
	u32 i;

	for (i = 0; i < n; i++)
		sprintf(hex + i * 3, "%02x ", p[i]);
	hex[n * 3] = '\0';
	return hex;
}

static void fs_tlv_u32(struct fs_tlv *tlv, u32 *word, u32 val)
{
	*word = val;
	tlv->len = sizeof(u32);
	tlv->data = word;
}

static void fs_tlv_u64(struct fs_tlv *tlv, u32 *word, u32 lo, u32 hi)
{
	word[0] = lo;
	word[1] = hi;
	tlv->len = 8;
	tlv->data = word;
}

/*
 * MD's CCCI_FS_OP_Wrapper() rejects a reply whose [u32 n] field is not
 * exactly the nout the caller put in the request descriptor (ccci_fs.c
 * line 1136, returns -1001), and then asserts when any TLV is longer than
 * the out-descriptor slot it lands in (line 1230).  Both failures cost MD
 * an FS round trip that times out on the next step, which is what drove the
 * kal_adm_free double free.  nout is fixed per op and was read out of every
 * MD_FS_* call site in the modem firmware (service/hif/ncccisrv/ccci_fs).
 */
static u32 fs_nout(u32 op)
{
	switch (op) {
	case CCCI_FS_OP_GET_SIZE:
	case CCCI_FS_OP_GET_INFO:
		return 2;
	case CCCI_FS_OP_READ:
	case CCCI_FS_OP_FIND_FIRST:
	case CCCI_FS_OP_FIND_NEXT:
	case CCCI_FS_OP_CMPT_WRITE:
		return 3;
	case CCCI_FS_OP_CMPT_READ:
		return 5;
	default:
		return 1;
	}
}

/*
 * Answer the MD's FS requests the way ccci_mdinit would.  Reply framing and
 * per-op TLV layout mirror doc/CCCI_FS_RE_HANDOFF.md section 7:
 *
 *   [ccci header][u32 op | 0xffff0000][u32 n_entry][u32 len_i][u32 data_i]...
 *
 * 0x1001/0x1005/0x1021/0x1016/0x1017 -> one u32 (handle / status)
 * 0x1002 Seek                         -> {4 new position or error}
 * 0x1003 Read                         -> {4 ret, 4 nread, nread bytes}
 * 0x1009 GetFileSize                  -> {4 ret, 4 size}
 * 0x1012/0x1013 FindFirst/FindNext    -> {4 ret, 52 dentry, 0 name}
 * 0x1024 CMPT_Write                   -> {8 {mask, err}, 4 handle, 4 written}
 * 0x1025                              -> {4 ret, 24 info}
 * 0x1026 CMPT_Read                    -> {8 {mask, err}, 4 attr, 4 nread,
 *                                         nread data, 4 handle}
 *
 * The reply's [u32 n] must equal the request's nout exactly and every TLV
 * must fit its out-descriptor slot or the MD's wrapper returns -1001
 * (ccci_fs.c:1136/1230) -- see fs_nout().
 *
 * Paths that do not exist on the device answer with -9 the way mdinit's
 * ENOENT mapping does, and X:\DEV_INFO is served from its real 16 bytes so
 * SST_Verify_HRID sees the HRID the device actually carries.
 */
/*
 * The modem talks to the FS channel as a byte *stream*: one logical request
 * ([op][n_entry][len_i][data_i]...) is split over several 3460-byte CCIF
 * messages as soon as it carries more than ~3.3 KB of payload, which every
 * large NV record write does (MC04_012 is 38976 B, sent as 16384 + 16384 +
 * 6016 B chunks).  A continuation message repeats the 16-byte ccci header and
 * a 4-byte op and then continues the stream -- stock ccci_mdinit's
 * join_fs_fragment() splices it as
 *     pending[:8] + data[8:12] + pending[12:] + data[20:]
 * which is exactly "keep the new packet's seq_num, continue after its op".
 *
 * Without the splice only the first 3340 bytes of each chunk were ever seen,
 * every chunk was answered "written" through the no-reassembly path, the
 * modem's own record never reached the partition and the next read raised
 *     R fail as chksum error[rec_idx:1][sec_count:0]
 *     NV_ASSERT [ID:0xE943][result:0x228D]
 * so the MD restarted every ~28 s and never became READY.
 */
static int port_fs_dispatch(struct port_t *port,
			    const struct ccci_header *reqp,
			    const u8 *grp, u32 glen);

#define FS_RX_MAX	(48 * 1024)
#define FS_RX_TIMEOUT	(3 * HZ)

static u8 *fs_rx_buf;
static u32 fs_rx_len;
static u32 fs_rx_op;
static unsigned long fs_rx_jiffies;

/*
 * Length of the request starting at buf, 0 when more bytes are needed,
 * (u32)-1 when the header is malformed.
 */
static u32 fs_rx_frame_len(const u8 *buf, u32 len)
{
	u32 nb, off, i;

	if (len < 8)
		return 0;
	nb = *(const u32 *)(buf + 4);
	if (nb > CCCI_FS_MAX_REQ_TLV)
		return (u32)-1;
	off = 8;
	for (i = 0; i < nb; i++) {
		u32 l;

		if (off + 4 > len)
			return 0;
		l = *(const u32 *)(buf + off);
		off += 4;
		if (l > FS_RX_MAX || off + ALIGN(l, 4) < off)
			return (u32)-1;
		if (off + ALIGN(l, 4) > len)
			return 0;
		off += ALIGN(l, 4);
	}
	return off;
}

static void fs_rx_reset(const char *why, u32 op, u32 len)
{
	static u32 fs_rx_drop;

	if (fs_rx_len && fs_rx_drop++ < 8)
		CCCI_NORMAL_LOG(0, CHAR,
			"FS rx drop partial %s op=0x%x held=%u got=%u\n",
			why, op, fs_rx_len, len);
	fs_rx_len = 0;
}

/*
 * Splice the incoming CCIF message onto the pending request, then answer every
 * request the buffer holds in full.  Safe to call with several frames per
 * message, which is what the small ops (OPEN/GET_SIZE/CLOSE) do.
 */
static int port_fs_reply(struct port_t *port, struct sk_buff *skb)
{
	unsigned int hdr_len = sizeof(struct ccci_header);
	struct ccci_header req;
	const u8 *grp;
	u32 glen, op, total;
	int ret = 0;

	if (skb->len < hdr_len + 4)
		return -CCCI_ERR_DROP_PACKET;

	WRITE_ONCE(ccci_fs_rx_jiffies, jiffies);
	memcpy(&req, skb->data, hdr_len);
	grp = skb->data + hdr_len;
	glen = skb->len - hdr_len;
	op = *(const u32 *)grp;

	if (!fs_rx_buf) {
		fs_rx_buf = kvmalloc(FS_RX_MAX, GFP_KERNEL);
		if (!fs_rx_buf)
			return -ENOMEM;
	}

	/* a request that has been half-received for seconds is not coming */
	if (fs_rx_len && time_after(jiffies, fs_rx_jiffies + FS_RX_TIMEOUT))
		fs_rx_reset("timeout", fs_rx_op, glen);

	if (!fs_rx_len) {
		if (glen > FS_RX_MAX)
			return -CCCI_ERR_DROP_PACKET;
		memcpy(fs_rx_buf, grp, glen);
		fs_rx_len = glen;
		fs_rx_op = op;
	} else if (op == fs_rx_op && glen > 4 &&
		   fs_rx_frame_len(fs_rx_buf, fs_rx_len) == 0) {
		/* continuation of the request already in the buffer */
		if (fs_rx_len + glen - 4 > FS_RX_MAX) {
			fs_rx_reset("overflow", op, glen);
			return 0;
		}
		memcpy(fs_rx_buf + fs_rx_len, grp + 4, glen - 4);
		fs_rx_len += glen - 4;
	} else {
		/* out of step with the MD: throw the partial request away */
		fs_rx_reset("resync", fs_rx_op, glen);
		if (glen > FS_RX_MAX)
			return -CCCI_ERR_DROP_PACKET;
		memcpy(fs_rx_buf, grp, glen);
		fs_rx_len = glen;
		fs_rx_op = op;
	}
	fs_rx_jiffies = jiffies;

	while (fs_rx_len >= 8) {
		u32 z;

		/* trailing zero padding is not a request */
		for (z = 0; z < fs_rx_len && !fs_rx_buf[z]; z++)
			;
		if (z == fs_rx_len) {
			fs_rx_len = 0;
			break;
		}
		total = fs_rx_frame_len(fs_rx_buf, fs_rx_len);
		if (total == 0)
			break;			/* wait for the rest */
		if (total == (u32)-1) {
			fs_rx_reset("malformed", fs_rx_op, fs_rx_len);
			break;
		}
		ret = port_fs_dispatch(port, &req, fs_rx_buf, total);
		if (fs_rx_len > total)
			memmove(fs_rx_buf, fs_rx_buf + total, fs_rx_len - total);
		fs_rx_len -= min(fs_rx_len, total);
		if (ret)
			break;
	}
	return ret;
}

/* Ordinary Open/Seek/Read uses a cursor per handle. Unlike CMPT_READ,
 * two opens of the same path must not share the continuation position.
 */
static s32 fs_plain_seek(struct file *file, u32 pos, s32 delta, u32 whence)
{
	loff_t base;

	switch (whence) {
	case SEEK_SET:
		base = 0;
		break;
	case SEEK_CUR:
		base = pos;
		break;
	case SEEK_END:
		base = i_size_read(file_inode(file));
		break;
	default:
		return FS_ERR_BAD_HANDLE;
	}
	if (base < -(loff_t)delta || base > (loff_t)S32_MAX - delta)
		return FS_ERR_IO;
	return base + delta;
}

static s32 fs_plain_read(struct file *file, u32 pos, u32 want)
{
	loff_t offset = pos;
	ssize_t got;

	if (!want)
		return 0;
	/* MCF retries a positive short read. Keep every reply within one skb. */
	got = kernel_read(file, fs_vfs_buf, min_t(u32, want, FS_READ_MAX_DATA),
			  &offset);
	if (got < 0 || offset > U32_MAX)
		return FS_ERR_IO;
	return got;
}

static int port_fs_dispatch(struct port_t *port, const struct ccci_header *reqp,
			    const u8 *grp, u32 glen)
{
	unsigned int hdr_len = sizeof(struct ccci_header);
	struct ccci_header req = *reqp, *rsp;
	struct sk_buff *reply;
	struct fs_tlv tlvs[CCCI_FS_MAX_RSP_TLV];
	const u8 *rdata[CCCI_FS_MAX_REQ_TLV];
	u32 rlen[CCCI_FS_MAX_REQ_TLV];
	u32 words[8];
	unsigned char *payload;
	char path[FS_PATH_MAX];
	char vp[FS_VPATH_MAX];
	u32 op, n = 0, total, off;
	u32 nreq, i;
	u32 cursor_hd = 0, cursor_pos = 0;
	int ret;

	op = *(const u32 *)grp;
	fs_parse_req(grp, glen, rdata, rlen, &nreq);

	if (op == CCCI_FS_OP_READ || op == CCCI_FS_OP_SEEK) {
		u32 hd = fs_field(rdata[0], rlen[0], 0);

		if (hd && hd <= FS_HANDLE_MAX && fs_handle_used[hd] &&
		    fs_handle_file[hd])
			cursor_hd = hd;
		strscpy(path, cursor_hd ? fs_handle_path[hd] : "<invalid>",
			sizeof(path));
	} else {
		fs_path_ascii(rdata[0], rlen[0], path, sizeof(path));
		fs_path_clean(path);
	}
	fs_op_census(op, path);

	if (nreq > CCCI_FS_MAX_REQ_TLV ||
	    (op == CCCI_FS_OP_CMPT_WRITE && !fs_path_ok(path))) {
		if (fs_cont_cnt++ < 4 || (fs_cont_cnt & 63) == 0)
			CCCI_NORMAL_LOG(0, CHAR,
				"FS cont op=0x%x len=%u n=%u why=%u path=%s h=%s\n",
				op, glen, nreq,
				nreq > CCCI_FS_MAX_REQ_TLV ? 1 : 2, path,
				fs_hex(grp, glen));
		return 0;
	}

	words[0] = 0;
	words[1] = 0;
	words[2] = 0;
	words[3] = 0;
	words[4] = 0;

	switch (op) {
	case CCCI_FS_OP_OPEN: {
		u32 omode = fs_field(rdata[1], rlen[1], 0);
		bool create = (omode & 0x30000) != 0;
		u32 h;

		if ((fs_open_log > 0 && fs_open_log-- > 0) ||
		    strstr(path, "config") ||
		    strstr(path, "DEV_INFO"))
			CCCI_NORMAL_LOG(0, CHAR,
				"FS open %s mode=0x%x create=%u nreq=%u\n",
				path, omode, create, nreq);
		if (fs_is_absent(path) && !create) {
			fs_tlv_u32(&tlvs[0], &words[0], FS_ERR_NOT_FOUND);
			n = 1;
			break;
		}
		h = fs_handle_alloc(path);
		if (!fs_vfs_bind(h, path, vp, sizeof(vp), create)) {
			/* Stock ccci_fsd answers -ENOENT when the path is missing;
		 * handing back a handle for a file that is not there makes the
		 * MD believe the factory log / NV record exists, pick a
		 * different init branch and never reach init_index 12
		 * (X:\DEV_INFO -> SST_Verify_HRID), so it asserts in a
		 * ~28 s restart loop and never becomes READY.  Verified against
		 * a working MD trace, where the same open answered hd:-9.
		 */
			fs_handle_release(h);
			fs_tlv_u32(&tlvs[0], &words[0], FS_ERR_NOT_FOUND);
			n = 1;
			break;
		}
		fs_vfs_note(path, vp, fs_handle_size[h]);
		if (path[0] == 'T')
			CCCI_LEGACY_DBG_LOG(0, CHAR,
				"FS open OK %s len=%u\n",
				path, fs_handle_size[h]);
		fs_tlv_u32(&tlvs[0], &words[0], h);
		n = 1;
		break;
	}
	case CCCI_FS_OP_SEEK:
	case CCCI_FS_OP_READ: {
		bool seek = op == CCCI_FS_OP_SEEK;
		u32 hd = cursor_hd, pos = fs_pos[hd];
		u32 arg = fs_field(rdata[1], rlen[1], 0);
		s32 result = FS_ERR_BAD_HANDLE;

		if (hd && rlen[0] == 4 && rlen[1] == 4) {
			if (seek && nreq == 3 && rlen[2] == 4)
				result = fs_plain_seek(fs_handle_file[hd], pos, (s32)arg,
						       fs_field(rdata[2], rlen[2], 0));
			else if (!seek && nreq == 2)
				result = fs_plain_read(fs_handle_file[hd], pos, arg);
		}
		fs_mcf_note(path, op, hd, pos, arg, result);
		if (result < 0)
			cursor_hd = 0;
		else
			cursor_pos = seek ? (u32)result : pos + result;
		if (seek) {
			fs_tlv_u32(&tlvs[0], &words[0], result);
			n = 1;
		} else {
			u32 got = result < 0 ? 0 : result;

			fs_tlv_u32(&tlvs[0], &words[0], result < 0 ? result : 0);
			fs_tlv_u32(&tlvs[1], &words[1], got);
			tlvs[2].len = got;
			tlvs[2].data = fs_vfs_buf;
			n = 3;
		}
		break;
	}
	case CCCI_FS_OP_CLOSE:
		fs_handle_release(rlen[0] >= 4 ?
				  *(const u32 *)rdata[0] : 0);
		fs_tlv_u32(&tlvs[0], &words[0], 0);
		n = 1;
		break;
	case CCCI_FS_OP_GET_SIZE: {
		u32 hd = rlen[0] >= 4 ? *(const u32 *)rdata[0] : 0;
		u32 len;

		if (hd && hd <= FS_HANDLE_MAX && !fs_handle_file[hd] &&
		    fs_handle_path[hd][0])
			fs_vfs_bind(hd, fs_handle_path[hd], vp, sizeof(vp), false);
		if (hd && hd <= FS_HANDLE_MAX && fs_handle_file[hd]) {
			len = (u32)i_size_read(file_inode(fs_handle_file[hd]));
			len = max_t(u32, len, fs_handle_size[hd]);
		} else {
			len = hd <= FS_HANDLE_MAX ? fs_handle_size[hd] : 0;
		}

		fs_tlv_u32(&tlvs[0], &words[0], 0);
		fs_tlv_u32(&tlvs[1], &words[1], len);
		n = 2;
		if (hd <= FS_HANDLE_MAX && !fs_handle_file[hd])
			CCCI_NORMAL_LOG(0, CHAR, "FS size hd=%u len=%u path=%s\n",
					hd, len, fs_handle_path[hd]);
		break;
	}
	case CCCI_FS_OP_CMPT_WRITE: {
		u32 flags = fs_field(rdata[1], rlen[1], 0);
		u32 mode = fs_field(rdata[1], rlen[1], 12);
		u32 seek_off = fs_field(rdata[1], rlen[1], 16);
		u32 whence = fs_field(rdata[1], rlen[1], 20);
		u32 wlen = fs_field(rdata[1], rlen[1], 28);
		u32 handle = fs_field(rdata[1], rlen[1], 32);
		struct file *wf = NULL;
		umode_t cmode = (mode & 0777) ? (umode_t)(mode & 0777) : 0660;
		u32 written = 0, mask = 0, i;
		int status = 0;
		loff_t wr_start = -1, wr_end = -1;
		char vp[FS_VPATH_MAX];

		vp[0] = '\0';
		if (!ccci_fs_write && !fs_wr_log_path(path)) {
			/* legacy behaviour: only account the bytes */
			if ((flags & 1) || (handle & 0x80000000))
				handle = fs_handle_alloc(path);
			if (handle <= FS_HANDLE_MAX)
				fs_handle_size[handle] += wlen;
			written = wlen;
			mask = flags & 0x3F;
			goto wr_reply;
		}

		/*
		 * Never answer a modem data write with an error.  When the
		 * EL8W_004 create path still returned -9 the modem logged
		 * "Create file fail @5661" then NV_ASSERT [ID:0xECBB]
		 * [result:0x4029] and rebooted every ~15 s.  Persist best
		 * effort and always report success.
		 */
		if (fs_is_absent(path)) {
			status = -9;
			handle = 0;
			goto wr_reply;
		}

		if (!handle || handle > FS_HANDLE_MAX ||
		    !fs_handle_used[handle] || !fs_handle_file[handle]) {
			u32 k;

			/* creates may echo handle 0: recover the live slot by
			 * path before treating it as a fresh open */
			for (k = 1; path[0] && k <= FS_HANDLE_MAX; k++)
				if (fs_handle_used[k] && fs_handle_file[k] &&
				    !strcmp(fs_handle_path[k], path)) {
					handle = k;
					break;
				}
			if (handle > FS_HANDLE_MAX)
				handle = 0;
			wf = handle ? fs_handle_file[handle] : NULL;
		} else {
			wf = fs_handle_file[handle];
		}

		/* a handle opened for reading cannot take a write: reopen it */
		if (wf && !(wf->f_mode & FMODE_WRITE)) {
			fs_handle_file_close(handle);
			wf = NULL;
		}
		if (!wf) {
			if (!path[0] || !fs_path_ok(path)) {
				written = wlen;
				mask = flags & 0x3F;
				goto wr_reply;
			}
			if (!handle)
				handle = fs_handle_alloc(path);
			wf = fs_vfs_open_flags(path, vp, sizeof(vp),
					       O_RDWR | O_CREAT |
					       O_LARGEFILE, cmode);
			if (!wf) {
				fs_handle_release(handle);
				handle = 0;
				written = wlen;
				mask = flags & 0x3F;
				goto wr_reply;
			}
			fs_handle_file[handle] = wf;
			fs_handle_size[handle] =
				(u32)i_size_read(file_inode(wf));
			fs_wpos[handle] = 0;
			mask |= 1;
			CCCI_NORMAL_LOG(0, CHAR,
				"FS wr open %s -> %s\n", path, vp);
		}

		/*
		 * A fragmented write only carries a prefix of the record in
		 * this frame.  Writing that prefix would leave stale tail
		 * bytes and a bad NV checksum, so skip it until reassembly
		 * exists and just report success (stock AP joins the
		 * fragments before it touches the file).
		 */
		{
			u32 avail = 0;

			for (i = 2; i < nreq; i++)
				avail += rlen[i];
			if (wlen && avail < wlen) {
				static u32 fs_wr_frag;

				if (fs_wr_frag++ < 8)
					CCCI_NORMAL_LOG(0, CHAR,
						"FS wr frag %s len=%u avail=%u "
						"skip (no reassembly)\n",
						path, wlen, avail);
				written = wlen;
				mask |= (flags & 0x30);
				if (flags & 0x10) {
					vfs_fsync(wf, 0);
					fs_handle_release(handle);
					handle = 0;
				}
				goto wr_reply;
			}
		}

		if (!status && (flags & 4)) {
			loff_t base = 0, pos;

			if ((whence & 3) == 1)
				base = fs_wpos[handle];
			else if ((whence & 3) == 2 && wf)
				base = i_size_read(file_inode(wf));
			pos = base + (s32)seek_off;
			if (pos < 0)
				pos = 0;
			fs_wpos[handle] = pos;
			mask |= 4;
		}

		if (!status && (flags & 0x20) && wf) {
			loff_t pos = fs_wpos[handle];
			u32 want = 0;

			wr_start = pos;

			for (i = 2; i < nreq; i++) {
				u32 l = rlen[i];
				ssize_t ret;

				if (!l)
					continue;
				if (wlen && want + l > wlen)
					l = wlen - want;
				if (!l)
					break;
				loff_t back = pos;
				ssize_t rd;
				u32 cmp;

				ret = kernel_write(wf, rdata[i], l, &pos);
				if (ret < 0) {
					status = (int)ret;
					break;
				}
				want += (u32)ret;
				written += (u32)ret;
				if ((u32)ret != l)
					break;
				/* read the chunk straight back: a write that does
				 * not land verbatim is exactly what makes the MD
				 * raise "R fail as chksum error" and assert right
				 * after it repairs a record */
				rd = kernel_read(wf, fs_vfs_buf,
						 min_t(u32, (u32)ret,
						       (u32)FS_READ_MAX_DATA),
						 &back);
				cmp = 0;
				if (rd > 0)
					cmp = (u32)memcmp(fs_vfs_buf, rdata[i],
							  (u32)rd);
				if (rd != (ssize_t)ret || cmp)
					CCCI_ERROR_LOG(0, CHAR,
						"FS wr MISMATCH %s off=%lld "
						"len=%u w=%d r=%zd cmp=%u\n",
						path, (long long)(pos - ret),
						(u32)ret, (int)ret, rd, cmp);
			}
			fs_wpos[handle] = pos;
			wr_end = pos;
			if (!status) {
				fs_handle_size[handle] =
					max_t(u32, fs_handle_size[handle],
					      (u32)pos);
				mask |= 0x20;
			}
		}

		if (flags & 0x10) {
			if (wf)
				vfs_fsync(wf, 0);
			fs_handle_release(handle);
			mask |= 0x10;
		}

wr_reply:
		if ((mask & 0x20) && !fs_wr_log_path(path))
			CCCI_NORMAL_LOG(0, CHAR,
				"FS wr rec %s off=%lld..%lld len=%u wrote=%u "
				"hd=%u sz=%u flags=0x%x st=%d\n",
				path, wr_start, wr_end, wlen, written, handle,
				handle <= FS_HANDLE_MAX ? fs_handle_size[handle] : 0,
				flags, status);
		if (status) {
			static u32 fs_wr_err;

			if (fs_wr_err++ < 16)
				CCCI_NORMAL_LOG(0, CHAR,
					"FS wr err %s flags=0x%x mode=0x%x "
					"off=%d whence=%u len=%u hd=%u st=%d\n",
					path, flags, mode, (s32)seek_off,
					whence, wlen, handle, status);
			if (!written)
				written = wlen;
			if (!mask)
				mask = flags & 0x3F;
			status = 0;
		}
		fs_tlv_u64(&tlvs[0], &words[0], mask, 0);
		fs_tlv_u32(&tlvs[1], &words[2], handle);
		fs_tlv_u32(&tlvs[2], &words[3], written);
		n = 3;
		if (rlen[2] && rdata[2][0] >= 0x20 && rdata[2][0] <= 0x7e) {
			static u32 fs_wr_sample;
			char txt[256];

			if (fs_text(rdata[2], rlen[2], txt, sizeof(txt)) &&
			    (strstr(txt, "[E]") ||
			     (fs_wr_sample++ & 31) == 0))
				CCCI_NORMAL_LOG(0, CHAR, "FS wr %s: %s\n",
						path, txt);
		}
		break;
	}
	case CCCI_FS_OP_CMPT_READ: {
		u32 flags = fs_field(rdata[1], rlen[1], 0);
		u32 cap = fs_field(rdata[1], rlen[1], 12);
		u32 attr = fs_field(rdata[1], rlen[1], 16);
		u32 off = fs_field(rdata[1], rlen[1], 20);
		u32 whence = fs_field(rdata[1], rlen[1], 24);
		u32 rmax = fs_field(rdata[1], rlen[1], 32);
		u32 handle = fs_field(rdata[1], rlen[1], 40);
		loff_t rpos = 0;
		const u8 *data = fs_zero_data;
		struct file *vf = NULL;
		u32 nread;

		if (fs_is_absent(path)) {
			fs_tlv_u64(&tlvs[0], &words[0], flags & 0x3F,
				   FS_ERR_NOT_FOUND);
			fs_tlv_u32(&tlvs[1], &words[2], attr);
			fs_tlv_u32(&tlvs[2], &words[3], 0);
			tlvs[3].len = 0;
			tlvs[3].data = fs_zero_data;
			fs_tlv_u32(&tlvs[4], &words[4], (u32)-1);
			n = 5;
			break;
		}
		if (handle > FS_HANDLE_MAX)
			handle = 0;
		/*
		 * A read whose echoed handle is 0 (or not live for this
		 * path) used to answer all-zero bytes, which the MD reports
		 * as   R fail sec_factor/chksum error[rec_idx:1][sec_count:0]
		 *   -> NV_ASSERT [ID:...][result:0x228D].
		 * Bind by path in that case, but keep a live handle so the
		 * steps=0x8 continuation reads of a large record (16384 B in
		 * 3408 B chunks, off=0) keep advancing fs_pos[].
		 */
		if (!handle || !fs_handle_used[handle] ||
		    !fs_handle_file[handle] ||
		    strcmp(fs_handle_path[handle], path)) {
			handle = fs_handle_alloc(path);
			fs_vfs_bind(handle, path, vp, sizeof(vp), false);
		}
		vf = fs_handle_file[handle];
		if (vf) {
			loff_t fsz = i_size_read(file_inode(vf));
			loff_t fpos;
			ssize_t rd;

			if (flags & 4) {
				if (whence == 2)
					fpos = fsz - min((loff_t)off, fsz);
				else
					fpos = min((loff_t)off, fsz);
			} else if (flags & 1) {
				fpos = 0;
			} else {
				fpos = min((loff_t)fs_rpos_get(path), fsz);
			}
			if (fpos < 0)
				fpos = 0;
			rpos = fpos;
			rd = kernel_read(vf, fs_vfs_buf,
					 min(rmax, (u32)FS_READ_MAX_DATA),
					 &fpos);
			if (rd < 0)
				rd = 0;
			nread = min((u32)rd, (u32)FS_READ_MAX_DATA);
			fs_pos[handle] = (u32)fpos;
			fs_rpos_set(path, (u32)fpos);
			data = fs_vfs_buf;
		} else {
			/*
			 * The file is not there.  Answering zero bytes made the
			 * MD parse them as a record (sec_count:0) and raise
			 *   R fail sec_factor/chksum error[rec_idx:1]
			 *   -> NV_ASSERT [ID:...][result:0x228D] -> reboot.
			 * Stock ccci_fsd reports the open error instead, and
			 * the NV layer then sees "record absent" and moves on.
			 */
			fs_tlv_u64(&tlvs[0], &words[0], 0, FS_ERR_NOT_FOUND);
			fs_tlv_u32(&tlvs[1], &words[2], attr);
			fs_tlv_u32(&tlvs[2], &words[3], 0);
			tlvs[3].len = 0;
			tlvs[3].data = fs_zero_data;
			fs_tlv_u32(&tlvs[4], &words[4], (u32)-1);
			{
				static u32 fs_rd_gone;

				if (fs_rd_gone++ < 40)
					CCCI_NORMAL_LOG(0, CHAR,
						"FS rd absent %s steps=0x%x "
						"off=%u ln=%u hd=%u\n",
						path, flags, off, rmax, handle);
			}
			fs_handle_release(handle);
			n = 5;
			break;
		}
		nread = min(nread, (u32)FS_READ_MAX_DATA);
		{
			static u32 fs_rd_n, fs_rd_bad;
			u32 want = min(rmax, (u32)FS_READ_MAX_DATA);
			int bad = (nread < want) || !vf;

			if (fs_rd_n++ < 12 || (bad && fs_rd_bad++ < 80) ||
			    (!(flags & 4) && fs_rd_bad < 120))
				CCCI_NORMAL_LOG(0, CHAR,
					"FS rd%s %s steps=0x%x cap=%u d1=0x%x "
					"off=%u stride=%u ln=%u hd=%u pos=%d "
					"n=%u fsz=%lld\n",
					bad ? "!" : "", path, flags, cap, attr,
					off, whence, rmax, handle, (int)rpos,
					nread, vf ? (long long)i_size_read(
						file_inode(vf)) : -1LL);
		}
		fs_tlv_u64(&tlvs[0], &words[0], flags & 0x3F, 0);
		fs_tlv_u32(&tlvs[1], &words[2], attr);
		fs_tlv_u32(&tlvs[2], &words[3], nread);
		tlvs[3].len = nread;
		tlvs[3].data = data;
		fs_tlv_u32(&tlvs[4], &words[4], handle);
		n = 5;
		/* FS_CMPT_ReadEx_Wrap repeats CLOSE on each short read in
		 * the last 16 KiB. Keep the handle until completion or EOF.
		 */
		if ((flags & 0x10) && (!nread || nread == rmax))
			fs_handle_release(handle);
		break;
	}
	case CCCI_FS_OP_FIND_FIRST: {
		u32 st = fs_find_first(path,
				       fs_field(rdata[1], rlen[1], 0),
				       fs_field(rdata[2], rlen[2], 0),
				       fs_field(rdata[3], rlen[3], 0));

		fs_tlv_u32(&tlvs[0], &words[0], st);
		tlvs[1].len = sizeof(fs_find_dentry);
		tlvs[1].data = fs_find_dentry;
		tlvs[2].len = fs_find_namelen;
		tlvs[2].data = fs_find_name;
		n = 3;
		break;
	}
	case CCCI_FS_OP_FIND_NEXT: {
		u32 st = fs_find_next(rlen[0] >= 4 ?
				     *(const u32 *)rdata[0] : 0,
				     fs_field(rdata[1], rlen[1], 0));

		fs_tlv_u32(&tlvs[0], &words[0], st);
		tlvs[1].len = sizeof(fs_find_dentry);
		tlvs[1].data = fs_find_dentry;
		tlvs[2].len = fs_find_namelen;
		tlvs[2].data = fs_find_name;
		n = 3;
		break;
	}
	case CCCI_FS_OP_FIND_CLOSE:
		fs_find_close(rlen[0] >= 4 ? *(const u32 *)rdata[0] : 0);
		fs_tlv_u32(&tlvs[0], &words[0], 0);
		n = 1;
		break;
	case CCCI_FS_OP_RESTORE: {
		int rret = -19;

		if (path[0])
			rret = fs_binregion_restore(path);
		fs_tlv_u32(&tlvs[0], &words[0], rret ? (u32)rret : 0);
		n = 1;
		break;
	}
	case CCCI_FS_OP_MOVE: {
		char dst[FS_PATH_MAX];
		int mret;

		dst[0] = '\0';
		if (nreq >= 2)
			fs_path_ascii(rdata[1], rlen[1], dst, sizeof(dst));
		mret = fs_vfs_copy(path, dst);
		CCCI_NORMAL_LOG(0, CHAR, "FS move %s -> %s ret=%d\n",
				path, dst, mret);
		fs_tlv_u32(&tlvs[0], &words[0], mret ? (u32)mret : 0);
		n = 1;
		break;
	}
	case CCCI_FS_OP_DELETE: {
		size_t pl = strlen(path);
		bool rmdir_p = pl > 1 && (path[pl - 1] == '.' ||
					  path[pl - 1] == '\\');
		unsigned int k;
		int dret;

		dret = fs_vfs_trunc(path);
		CCCI_NORMAL_LOG(0, CHAR, "FS del %s dir=%u ret=%d\n",
				path, rmdir_p, dret);
		/* the record is gone: drop the cached handle so the next
		 * OPEN/CREATE starts from an empty file */
		for (k = 1; k <= FS_HANDLE_MAX; k++)
			if (fs_handle_used[k] &&
			    !strcmp(fs_handle_path[k], path))
				fs_handle_release(k);
		fs_tlv_u32(&tlvs[0], &words[0], 0);
		n = 1;
		break;
	}
	case CCCI_FS_OP_GET_ATTR: {
		/*
		 * 0x1010 GetAttributes: nout=1, out[0] = {4} status
		 * (CCCI_FS_RE_HANDOFF §7.31.4).  The size is a separate op
		 * (0x1009 GetFileSize); all this one asks is "does it exist".
		 * Answering 0 for a path that is not there is a lie the MD acts
		 * on -- it takes the "file present" branch instead of the
		 * absent one, which is what stock does: ccci_mdinit logs
		 * "GetAttributes: [error]file path not find" and returns an
		 * error.  The census showed 117..390 of these per boot, all
		 * answered 0.
		 */
		if (ccci_fs_attr_check) {
			struct file *af = fs_vfs_open(path, NULL, 0);

			if (af) {
				fput(af);
				fs_tlv_u32(&tlvs[0], &words[0], 0);
			} else {
				fs_tlv_u32(&tlvs[0], &words[0],
					   FS_ERR_NOT_FOUND);
			}
		} else {
			fs_tlv_u32(&tlvs[0], &words[0], 0);
		}
		n = 1;
		break;
	}
	case CCCI_FS_OP_CREATE_DIR: {
		char dpath[FS_VPATH_MAX];
		int mret;

		dpath[0] = '\0';
		mret = ccci_fs_create_dir ?
			fs_vfs_mkdir(path, dpath, sizeof(dpath)) : 0;
		if (ccci_fs_create_dir)
			CCCI_NORMAL_LOG(0, CHAR,
				"FS mkdir %s ret=%d vp=%s\n",
				path, mret, dpath);
		fs_tlv_u32(&tlvs[0], &words[0], mret ? (u32)mret : 0);
		n = 1;
		break;
	}
	case CCCI_FS_OP_GET_INFO:
		fs_tlv_u32(&tlvs[0], &words[0], FS_ERR_NOT_FOUND);
		tlvs[1].len = 24;
		tlvs[1].data = fs_zero_data;
		n = 2;
		break;
	default: {
		/*
		 * Do NOT log this per call: the console is 115200 baud and
		 * one line costs ~11 ms, which is most of a FS round trip.
		 * 0x1010 GetAttributes alone is issued >100 times per boot,
		 * and flushing that many lines during NV init makes the MD
		 * time out and assert.  Count instead; the census is read on
		 * demand from /sys/module/ccci_port/parameters/ops.
		 */
		fs_tlv_u32(&tlvs[0], &words[0], 0);
		n = fs_nout(op);
		for (i = 1; i < n; i++) {
			tlvs[i].len = 0;
			tlvs[i].data = fs_zero_data;
		}
		break;
	}
	}

	if (op == CCCI_FS_OP_OPEN) {
		u32 hd = words[0] <= FS_HANDLE_MAX ? words[0] : 0;

		fs_mcf_note(path, op, hd, 0, fs_handle_size[hd], (s32)words[0]);
	}

	total = hdr_len + 8;
	for (i = 0; i < n; i++)
		total += sizeof(u32) + ALIGN(tlvs[i].len, 4);

	reply = ccci_alloc_skb(total, 1, 1);
	if (!reply)
		return -ENOMEM;

	rsp = (struct ccci_header *)skb_put(reply, hdr_len);
	rsp->data[0] = req.data[0] & 0x7FFFFFFF;
	rsp->data[1] = total;
	rsp->channel = port->tx_ch;
	rsp->seq_num = req.seq_num;
	rsp->assert_bit = req.assert_bit;
	rsp->reserved = req.reserved;

	payload = skb_put(reply, total - hdr_len);
	*(u32 *)(payload + 0) = op | 0xFFFF0000;
	*(u32 *)(payload + 4) = n;
	off = 8;
	for (i = 0; i < n; i++) {
		u32 len = tlvs[i].len;

		*(u32 *)(payload + off) = len;
		off += sizeof(u32);
		memcpy(payload + off, tlvs[i].data, len);
		if (ALIGN(len, 4) != len)
			memset(payload + off + len, 0, ALIGN(len, 4) - len);
		off += ALIGN(len, 4);
	}

	/*
	 * 0x1024/0x1026 carry ~99% of the traffic and cost ~11 ms of console
	 * time each on the 115200 serial port, which is most of a round trip.
	 * Keep everything else, plus the BITMAP bookkeeping that immediately
	 * precedes every MD exception.  0x1005 is a constant {0} and 0x1009
	 * is already logged by "FS size", so neither needs its own line.
	 */
	if (op == CCCI_FS_OP_CMPT_WRITE || op == CCCI_FS_OP_CMPT_READ) {
		if (strstr(path, "BITMAP"))
			CCCI_NORMAL_LOG(0, CHAR,
				"FS reply op=0x%x n=%u len=%u rv=%u d0=0x%x d1=%u p0=%u a0=%u w=%u x2=%u path=%s\n",
				op, n, total, req.reserved, req.data[0],
				req.data[1], rlen[0], words[0], words[3],
				words[2], path);
	} else if (op != CCCI_FS_OP_GET_SIZE &&
		   op != CCCI_FS_OP_CLOSE) {
		if (op == CCCI_FS_OP_OPEN || op == CCCI_FS_OP_RESTORE)
			CCCI_LEGACY_DBG_LOG(0, CHAR,
				"FS reply op=0x%x n=%u len=%u rv=%u d0=0x%x d1=%u p0=%u a0=%u w=%u x2=%u path=%s\n",
				op, n, total, req.reserved, req.data[0],
				req.data[1], rlen[0], words[0], words[3],
				words[2], path);
		else
			CCCI_LEGACY_DBG_LOG(0, CHAR,
				"FS reply op=0x%x n=%u len=%u rv=%u d0=0x%x d1=%u v0=%u r0=%u\n",
				op, n, total, req.reserved, req.data[0],
				req.data[1],
				rlen[0] >= 4 ? *(const u32 *)rdata[0] : 0,
				n >= 1 && tlvs[0].len >= 4 ?
					*(const u32 *)tlvs[0].data : 0);
	}

	ret = port_send_skb_to_md(port, reply, 1);
	if (ret) {
		CCCI_ERROR_LOG(0, CHAR, "FS reply send fail op=0x%x ret=%d\n",
			op, ret);
		ccci_free_skb(reply);
		return ret;
	}
	if (cursor_hd)
		fs_pos[cursor_hd] = cursor_pos;
	return 0;
}

static int port_char_recv_skb(struct port_t *port, struct sk_buff *skb)
{
	/* /dev/ttyCCCI0 has priority while it is open: the payload goes to
	 * the tty flip buffer instead of the char device Rx queue.  When the
	 * tty is closed this is a no-op and the legacy path is unchanged.
	 */
	if (port->rx_ch == CCCI_UART2_RX && ccci_tty_is_open()) {
		ccci_tty_rx_skb(port, skb);
		return 0;
	}

	if (port->rx_ch == CCCI_FS_RX) {
		if (port_fs_reply(port, skb) == 0) {
			ccci_free_skb(skb);
			return 0;
		}
	}
	if (!atomic_read(&port->usage_cnt) &&
		(port->flags&PORT_F_CLOSE_NO_DROP_PKT) == 0)
		return -CCCI_ERR_DROP_PACKET;

#if IS_ENABLED(CONFIG_MTK_ECCCI_C2K_USB)
	if (port->interception) {
		c2k_req_push_to_usb(port, skb);
		return 0;
	}
#endif
	CCCI_DEBUG_LOG(0, CHAR, "recv on %s, len=%d\n",
		port->name, port->rx_skb_list.qlen);
	return port_recv_skb(port, skb);
}

void port_char_dump_info(struct port_t *port, unsigned int flag)
{
	if (port == NULL) {
		CCCI_ERROR_LOG(0, CHAR, "%s: port==NULL\n", __func__);
		return;
	}
	if (atomic_read(&port->usage_cnt) == 0)
		return;
	if (port->flags & PORT_F_CH_TRAFFIC)
		CCCI_REPEAT_LOG(0, CHAR,
			"CHR:(%d):%dR(%d,%d,%d):%dT(%d)\n",
			port->flags, port->rx_ch,
			port->rx_skb_list.qlen,
			atomic_read(&port->rx_pkg_cnt), port->rx_drop_cnt,
			port->tx_ch, port->tx_pkg_cnt);
}
struct port_ops char_port_ops = {
	.init = &port_char_init,
	.recv_skb = &port_char_recv_skb,
	.dump_info = &port_char_dump_info,
	.md_state_notify = port_char_md_state_notify,
};

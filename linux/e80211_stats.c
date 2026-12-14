// SPDX-License-Identifier: GPL-2.0
/*
 * embedded80211 M6 diagnostics — counter storage + debugfs node.
 * See e80211_stats.h. Storage is module-static and the node is removed at
 * module exit, so a reader never outlives the data it reads.
 */
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/module.h>

#include "e80211_stats.h"

struct e80211_stats e80211_stats;

static struct dentry *stats_dentry;

static int stats_show(struct seq_file *s, void *v)
{
	struct e80211_stats *st = s->private;

	seq_printf(s, "link: %s", st->link_up ? "up" : "down");
	if (st->link_up)
		seq_printf(s, " (proto v%u, mask 0x%04x, next_seq %u)",
			   st->proto_ver, st->supported_mask, st->next_seq);
	seq_puts(s, "\n");
	seq_printf(s, "rx_frames %u\n", atomic_read(&st->rx_frames));
	seq_printf(s, "rx_acks %u\n", atomic_read(&st->rx_acks));
	seq_printf(s, "rx_drops %u\n", atomic_read(&st->rx_drops));
	seq_printf(s, "tx_frames %u\n", atomic_read(&st->tx_frames));
	seq_printf(s, "tx_retries %u\n", atomic_read(&st->tx_retries));
	seq_printf(s, "resyncs %u\n", atomic_read(&st->resyncs));
	seq_printf(s, "req_ok %u\n", atomic_read(&st->req_ok));
	seq_printf(s, "req_timeout %u\n", atomic_read(&st->req_timeout));
	seq_printf(s, "req_ebusy %u\n", atomic_read(&st->req_ebusy));
	seq_printf(s, "req_clobber %u\n", atomic_read(&st->req_clobber));
	seq_printf(s, "req_seq_err %u\n", atomic_read(&st->req_seq_err));
	seq_printf(s, "link_events %u\n", atomic_read(&st->link_events));
	return 0;
}

static int stats_open(struct inode *inode, struct file *file)
{
	(void)inode;
	return single_open(file, stats_show, &e80211_stats);
}

static const struct file_operations stats_fops = {
	.owner		= THIS_MODULE,
	.open		= stats_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= single_release,
};

void e80211_stats_init(void)
{
	stats_dentry = debugfs_create_file("e80211_stats", 0444, NULL,
					   &e80211_stats, &stats_fops);
}

void e80211_stats_exit(void)
{
	debugfs_remove(stats_dentry);
}
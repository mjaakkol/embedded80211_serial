// SPDX-License-Identifier: GPL-2.0
/*
 * HCI port: link traffic type E80211_HCI (3) <-> exclusive virtual H4 tty.
 *
 * The tty is the BlueZ-facing surface (ADR 0005 D3/D5, option A): hciattach
 * or the kernel N_HCI line discipline binds to it; the firmware's bt_proxy
 * bridges raw H4 to the nRF5340 net-core SoftDevice Controller over the IPC
 * raw HCI channel. Host->device carries CMD (0x01) and ACL (0x02) packets
 * only, each in one link frame, capped at 512 bytes by the firmware
 * (over-long frames are answered OUT_OF_BUFFERS). Device->host events and
 * ACL data arrive as type-3 link frames and are delivered to the tty flip
 * buffer.
 *
 * Port lifecycle: the type is claimed exclusively at register and released
 * at unregister. With no tty open, inbound frames are counted and dropped
 * (the controller only emits unsolicited traffic outside a host command
 * window; hciattach/N_HCI reads promptly while attached).
 *
 * MVP: one instance (single board); a second register fails -EBUSY.
 */
#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/tty_flip.h>
#include <linux/tty_port.h>
#include <linux/slab.h>
#include <linux/tty.h>
#include <linux/tty_driver.h>

#include "e80211_bus.h"
#include "e80211_h4.h"
#include "e80211_h4_asm.h"
#include "e80211_link.h"

struct e80211_h4 {
	struct e80211_bus	*bus;
	struct tty_driver	*tty;
	struct tty_port	port;	/* driver-managed; tty_init_dev requires it */
	struct mutex		lock;	/* guards asm_/tty_live/tty_open */
	struct tty_struct	*tty_live;
	bool			tty_open;
	struct e80211_h4_asm	asm_;
	int			tx_err;	/* sticky send failure of latest feed */
	u64			rx_dropped;
};

/* Single-instance MVP (file comment). */
static struct e80211_h4 *h4_self;

/* Bus port handler (RX worker context): deliver one H4 packet to the tty.
 * The mutex orders against .close: once close clears tty_open the handler
 * never touches the tty_struct again. */
static void e80211_h4_rx(const u8 *payload, size_t len, void *user)
{
	struct e80211_h4 *h4 = user;

	mutex_lock(&h4->lock);
	if (h4->tty_open) {
		tty_insert_flip_string(&h4->port, payload, len);
		tty_flip_buffer_push(&h4->port);
	} else {
		h4->rx_dropped++;
		pr_debug("e80211-h4: dropped HCI frame (tty closed), total %llu\n",
			 h4->rx_dropped);
	}
	mutex_unlock(&h4->lock);
}

/* One assembled H4 packet -> one type-3 link frame (fire-and-forget). */
static void e80211_h4_pkt_cb(const u8 *pkt, size_t pkt_len, void *user)
{
	struct e80211_h4 *h4 = user;
	int rc;

	rc = e80211_bus_send(h4->bus, E80211_HCI, pkt, pkt_len);
	if (rc && !h4->tx_err)
		h4->tx_err = rc;
}

static ssize_t e80211_h4_tty_write(struct tty_struct *tty, const u8 *buf,
				   size_t count)
{
	struct e80211_h4 *h4 = h4_self;
	ssize_t rc;

	(void)tty;
	if (!h4)
		return -ENODEV;

	mutex_lock(&h4->lock);
	h4->tx_err = 0;
	rc = e80211_h4_asm_feed(&h4->asm_, buf, count, e80211_h4_pkt_cb, h4);
	if (rc == 0)
		rc = h4->tx_err ? h4->tx_err : (ssize_t)count;
	mutex_unlock(&h4->lock);
	return rc;
}

static int e80211_h4_tty_open(struct tty_struct *tty, struct file *filp)
{
	struct e80211_h4 *h4 = h4_self;

	(void)filp;
	if (!h4)
		return -ENODEV;

	mutex_lock(&h4->lock);
	e80211_h4_asm_reset(&h4->asm_);
	h4->tty_live = tty;
	h4->tty_open = true;
	mutex_unlock(&h4->lock);
	return 0;
}

static void e80211_h4_tty_close(struct tty_struct *tty, struct file *filp)
{
	struct e80211_h4 *h4 = h4_self;

	(void)tty;
	(void)filp;
	if (!h4)
		return;

	mutex_lock(&h4->lock);
	h4->tty_open = false;
	h4->tty_live = NULL;
	mutex_unlock(&h4->lock);
}

/* The tty core documents write_room as required when write is provided
 * and 6.18 logs "missing write_room method" on every write otherwise.
 * .write is synchronous and queue-less: complete H4 packets are handed
 * to the link layer immediately and the assembler holds at most one
 * partial packet (E80211_H4_MAX_PKT), so always report room. 2048
 * matches the tty core's default for drivers without the method. */
static unsigned int e80211_h4_tty_write_room(struct tty_struct *tty)
{
	(void)tty;
	return 2048;
}

static const struct tty_operations e80211_h4_tty_ops = {
	.open		= e80211_h4_tty_open,
	.close		= e80211_h4_tty_close,
	.write		= e80211_h4_tty_write,
	.write_room	= e80211_h4_tty_write_room,
};

struct e80211_h4 *e80211_h4_register(struct e80211_bus *bus,
				     struct device *parent)
{
	struct e80211_h4 *h4;
	int rc;

	(void)parent;
	if (h4_self)
		return ERR_PTR(-EBUSY);
	if (!(e80211_bus_supported_types(bus) & BIT(E80211_HCI))) {
		pr_info("e80211-h4: peer mask lacks HCI type %d; port not exposed\n",
			E80211_HCI);
		return ERR_PTR(-ENOENT);
	}

	h4 = kzalloc(sizeof(*h4), GFP_KERNEL);
	if (!h4)
		return ERR_PTR(-ENOMEM);
	h4->bus = bus;
	mutex_init(&h4->lock);
	e80211_h4_asm_reset(&h4->asm_);

	rc = e80211_bus_register_handler(bus, E80211_HCI, e80211_h4_rx, h4);
	if (rc) {
		pr_err("e80211-h4: cannot claim HCI port: %d\n", rc);
		goto err_free;
	}

	h4->tty = tty_alloc_driver(1, TTY_DRIVER_REAL_RAW);
	if (IS_ERR(h4->tty)) {
		rc = PTR_ERR(h4->tty);
		pr_err("e80211-h4: tty_alloc_driver failed: %d\n", rc);
		goto err_port;
	}
	h4->tty->driver_name = "e80211h4";
	h4->tty->name = "e80211h4";
	h4->tty->name_base = 0;	/* node: /dev/e80211h4<index> */
	h4->tty->major = 0;	/* dynamic */
	h4->tty->minor_start = 0;
	h4->tty->type = TTY_DRIVER_TYPE_SERIAL;
	h4->tty->subtype = SERIAL_TYPE_NORMAL;
	h4->tty->init_termios = tty_std_termios;
	h4->tty->init_termios.c_cflag = B115200 | CS8 | CREAD | CLOCAL;
	h4->tty->init_termios.c_ispeed = 115200;
	h4->tty->init_termios.c_ospeed = 115200;
	tty_set_operations(h4->tty, &e80211_h4_tty_ops);

	/* The tty core requires a driver-linked port: tty_init_dev WARNs
	 * and refuses open ("driver does not set tty->port") otherwise.
	 * Init and link before registration. */
	tty_port_init(&h4->port);
	tty_port_link_device(&h4->port, h4->tty, 0);

	rc = tty_register_driver(h4->tty);
	if (rc) {
		pr_err("e80211-h4: tty_register_driver failed: %d\n", rc);
		goto err_tty;
	}

	h4_self = h4;
	pr_info("e80211-h4: HCI port claimed; virtual H4 tty registered\n");
	return h4;

err_tty:
	tty_driver_kref_put(h4->tty);
err_port:
	e80211_bus_release_handler(bus, E80211_HCI);
err_free:
	kfree(h4);
	return ERR_PTR(rc);
}

void e80211_h4_unregister(struct e80211_h4 *h4)
{
	if (!h4)
		return;
	if (h4_self == h4)
		h4_self = NULL;
	/* Stop inbound delivery before the tty goes away. */
	e80211_bus_release_handler(h4->bus, E80211_HCI);
	if (h4->tty) {
		tty_unregister_driver(h4->tty);
		tty_port_destroy(&h4->port);
		tty_driver_kref_put(h4->tty);
	}
	pr_info("e80211-h4: HCI port released (%llu frame(s) dropped with tty closed)\n",
		h4->rx_dropped);
	kfree(h4);
}

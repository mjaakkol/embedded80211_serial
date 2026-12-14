// SPDX-License-Identifier: GPL-2.0
/*
 * Native USB CDC-ACM transport for the embedded80211 link (M2).
 * See e80211_usb.h for the design notes.
 *
 * RX: bulk-IN URB completions run in IRQ context, so they only schedule a
 * work item; the work feeds the bytes to the stream assembler and delivers
 * whole frames to the link engine (which may sleep). TX: send_frame copies
 * the frame into a staging buffer, submits a bulk-OUT URB and waits for its
 * completion. The link engine serialises TX under its own tx_lock, so the
 * staging buffer and completion are safe without an extra lock here.
 */
#include <linux/usb.h>
#include <linux/usb/cdc.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/completion.h>
#include <linux/workqueue.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/module.h>

#include "e80211_usb.h"
#include "e80211_bus.h"
#include "e80211_stream.h"
#include "e80211_link.h"
#include "e80211_transport.h"
#include "e80211_proto.h"
#include "e80211_cfg80211.h"
#include "e80211_h4.h"

#define E80211_USB_VID		0x2fe3	/* NordicSemiconductor */
#define E80211_USB_PID		0x0001	/* acm-nrf7002dk */
/* CDC-ACM: interface class Communications(2), subclass ACM(2). */
#define E80211_USB_CDC_COMM	2
#define E80211_USB_CDC_ACM	2
#define E80211_USB_CDC_DATA	10	/* interface class CDC-Data */

#define E80211_USB_RX_BUF_SIZE	4096
#define E80211_USB_TX_TIMEOUT_MS	1000U
#define E80211_USB_GATE_TIMEOUT_MS	2000U
#define E80211_CDC_SET_LINE_CODING	0x20
#define E80211_CDC_SET_CTRL_LINE_STATE	0x22
#define E80211_CDC_REQTYPE_OUT		0x21	/* HOST->DEVICE | CLASS | INTERFACE */
#define E80211_CDC_LINE_DTR		0x01
#define E80211_CDC_LINE_RTT		0x02

struct e80211_usb {
	struct usb_device	*udev;
	struct usb_interface	*ctrl_intf;
	struct usb_interface	*data_intf;
	u8			ep_in;	/* bulk IN endpoint address */
	u8			ep_out;	/* bulk OUT endpoint address */
	bool			has_in;
	bool			has_out;

	struct e80211_transport t;
	struct e80211_bus	*bus;
	const struct e80211_sink *sink;
	struct e80211_cfg80211	*cfg80211;	/* M3 cfg80211 station */
	struct e80211_h4	*h4;		/* HCI port + virtual H4 tty (optional) */

	struct e80211_stream	stream;	/* RX reassembly */
	u8			*frame_buf;	/* E80211_MAX_FRAME */

	struct urb		*rx_urb;
	u8			*rx_buf;
	struct work_struct	rx_work;

	struct urb		*tx_urb;
	u8			*tx_buf;
	struct completion	tx_done;
	int			tx_status;

	bool			disconnected;
	bool			linked;
};

static struct usb_driver e80211_usb_driver;

/* ---- RX path ---- */

/* Stream-assembler frame callback: hand a whole frame to the link engine.
 * Runs in work (process) context, so the engine's mutexes are safe here. */
static int usb_stream_cb(const struct e80211_header *hdr, const u8 *frame,
			 size_t len, void *user)
{
	struct e80211_usb *usb = user;

	(void)hdr;
	if (!usb->sink || !usb->bus)
		return 0;
	return usb->sink->rx_frame(usb->bus, frame, len);
}

static void usb_rx_complete(struct urb *urb)
{
	struct e80211_usb *usb = urb->context;

	if (usb->disconnected)
		return;
	schedule_work(&usb->rx_work);
}

static void usb_rx_work_fn(struct work_struct *work)
{
	struct e80211_usb *usb = container_of(work, struct e80211_usb, rx_work);
	size_t len = usb->rx_urb->actual_length;
	int rc;

	if (usb->disconnected)
		return;

	if (len > 0)
		e80211_stream_feed(&usb->stream, usb->rx_buf, len,
				   usb_stream_cb, usb, usb->frame_buf,
				   E80211_MAX_FRAME);

	if (usb->disconnected)
		return;

	usb_fill_bulk_urb(usb->rx_urb, usb->udev,
			  usb_rcvbulkpipe(usb->udev, usb->ep_in),
			  usb->rx_buf, E80211_USB_RX_BUF_SIZE,
			  usb_rx_complete, usb);
	rc = usb_submit_urb(usb->rx_urb, GFP_KERNEL);
	if (rc)
		pr_err("e80211-usb: RX resubmit failed %d\n", rc);
}

/* ---- TX path ---- */

static void usb_tx_complete(struct urb *urb)
{
	struct e80211_usb *usb = urb->context;

	usb->tx_status = urb->status;
	complete(&usb->tx_done);
}

/* ---- Transport ops ---- */

/* Assert DTR+RTT and set line coding. The Zephyr CDC-ACM device expects
 * standard serial init before the protocol bus flows; the tty layer does
 * this for cdc_acm, so a raw USB driver must do it explicitly. Best
 * effort — the PROTOCOL_INFO handshake is the real test. */
static int usb_cdc_line_init(struct e80211_usb *usb)
{
	struct usb_cdc_line_coding coding;
	u16	iface = usb->ctrl_intf->cur_altsetting->desc.bInterfaceNumber;
	int	rc;

	coding.dwDTERate = cpu_to_le32(115200);
	coding.bCharFormat = 0;		/* 1 stop bit */
	coding.bParityType = 0;		/* none */
	coding.bDataBits = 8;

	rc = usb_control_msg(usb->udev, usb_sndctrlpipe(usb->udev, 0),
			     E80211_CDC_SET_LINE_CODING,
			     E80211_CDC_REQTYPE_OUT, 0, iface, &coding,
			     sizeof(coding), 1000);
	if (rc < 0)
		return rc;

	rc = usb_control_msg(usb->udev, usb_sndctrlpipe(usb->udev, 0),
			     E80211_CDC_SET_CTRL_LINE_STATE,
			     E80211_CDC_REQTYPE_OUT,
			     E80211_CDC_LINE_DTR | E80211_CDC_LINE_RTT,
			     iface, NULL, 0, 1000);
	return rc < 0 ? rc : 0;
}

static int usb_start(struct e80211_transport *t, struct e80211_bus *bus,
		     const struct e80211_sink *sink)
{
	struct e80211_usb *usb = t->priv;
	int rc;

	usb->bus = bus;
	usb->sink = sink;
	e80211_stream_init(&usb->stream);

	rc = usb_cdc_line_init(usb);
	if (rc)
		pr_warn("e80211-usb: CDC line init failed %d (continuing)\n",
			rc);

	usb_fill_bulk_urb(usb->rx_urb, usb->udev,
			  usb_rcvbulkpipe(usb->udev, usb->ep_in),
			  usb->rx_buf, E80211_USB_RX_BUF_SIZE,
			  usb_rx_complete, usb);
	rc = usb_submit_urb(usb->rx_urb, GFP_KERNEL);
	if (rc) {
		pr_err("e80211-usb: RX submit failed %d\n", rc);
		return rc;
	}
	return 0;
}

static int usb_stop(struct e80211_transport *t)
{
	struct e80211_usb *usb = t->priv;

	/* Cancel the RX work before retiring the URBs. usb_rx_work_fn()
	 * re-submits rx_urb on every completion, so killing the URB first can
	 * leave a freshly re-submitted URB in flight that usb_free_urb() in
	 * disconnect() then frees underneath the HCD (refcount UAF /
	 * "RX resubmit failed" under rebind storms). Cancelling the work
	 * first guarantees no further submission, so the usb_kill_urb() below
	 * retires any in-flight URB before it is freed. */
	cancel_work_sync(&usb->rx_work);
	usb_kill_urb(usb->rx_urb);
	usb_kill_urb(usb->tx_urb);
	usb->sink = NULL;
	usb->bus = NULL;
	return 0;
}

static int usb_send_frame(struct e80211_transport *t, const u8 *buf,
			  size_t len, u64 deadline_ms)
{
	struct e80211_usb *usb = t->priv;
	unsigned long wait;
	int rc;

	(void)deadline_ms;
	if (usb->disconnected)
		return -ENODEV;
	if (len > E80211_MAX_FRAME)
		return -EINVAL;

	memcpy(usb->tx_buf, buf, len);
	reinit_completion(&usb->tx_done);
	usb_fill_bulk_urb(usb->tx_urb, usb->udev,
			  usb_sndbulkpipe(usb->udev, usb->ep_out),
			  usb->tx_buf, len, usb_tx_complete, usb);
	rc = usb_submit_urb(usb->tx_urb, GFP_KERNEL);
	if (rc) {
		pr_err("e80211-usb: TX submit failed %d\n", rc);
		return rc;
	}

	wait = wait_for_completion_timeout(&usb->tx_done,
					   msecs_to_jiffies(E80211_USB_TX_TIMEOUT_MS));
	if (!wait) {
		pr_err("e80211-usb: TX timeout\n");
		usb_kill_urb(usb->tx_urb);
		return -ETIMEDOUT;
	}
	return usb->tx_status ? usb->tx_status : 0;
}

static const struct e80211_transport_ops e80211_usb_ops = {
	.name		= "usb-cdc-acm",
	.start		= usb_start,
	.stop		= usb_stop,
	.send_frame	= usb_send_frame,
};

/* ---- Interface / endpoint discovery ---- */

/* The data interface is the CDC-Data (class 10) sibling of the control
 * interface in the same configuration. */
static int usb_find_data_intf(struct e80211_usb *usb)
{
	struct usb_host_config *config = usb->udev->config;
	int i;

	if (!config)
		return -ENODEV;
	for (i = 0; i < config->desc.bNumInterfaces; i++) {
		struct usb_interface *intf = config->interface[i];

		if (!intf || !intf->cur_altsetting)
			continue;
		if (intf->cur_altsetting->desc.bInterfaceClass ==
				E80211_USB_CDC_DATA) {
			usb->data_intf = intf;
			return 0;
		}
	}
	return -ENODEV;
}

static int usb_find_endpoints(struct e80211_usb *usb)
{
	struct usb_host_interface *alt = usb->data_intf->cur_altsetting;
	int i;

	for (i = 0; i < alt->desc.bNumEndpoints; i++) {
		struct usb_host_endpoint *ep = &alt->endpoint[i];
		u8 type = ep->desc.bmAttributes & USB_ENDPOINT_XFERTYPE_MASK;

		if (type != USB_ENDPOINT_XFER_BULK)
			continue;
		if (ep->desc.bEndpointAddress & USB_DIR_IN) {
			usb->ep_in = ep->desc.bEndpointAddress;
			usb->has_in = true;
		} else {
			usb->ep_out = ep->desc.bEndpointAddress;
			usb->has_out = true;
		}
	}
	return (usb->has_in && usb->has_out) ? 0 : -ENODEV;
}

/* ---- M2 gates over the native transport ---- */

static void usb_run_gates(struct e80211_usb *usb)
{
	struct e80211_bus *bus = usb->bus;
	u8 req[64], resp[512];
	size_t req_len, resp_len;
	struct e80211_wifi_response wr;
	struct e80211_netif_response nr;
	int rc, i;

	/* Gate 1: GET_PROTOCOL_VERSION (request type 13) — expect 1.2. */
	resp_len = sizeof(resp);
	if (e80211_req_get_protocol_version(req, sizeof(req), &req_len) == 0) {
		rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, req_len,
					resp, &resp_len,
					E80211_USB_GATE_TIMEOUT_MS, NULL, NULL);
		if (rc == 0 &&
		    e80211_decode_wifi_response(resp, resp_len, &wr) == 0 &&
		    wr.proto_version_present)
			pr_info("e80211-usb gate proto-version: v%u.%u\n",
				wr.proto_major, wr.proto_minor);
		else
			pr_err("e80211-usb gate proto-version: rc=%d\n", rc);
	}

	/* Gate 2: NET_IF enumeration (Wi-Fi, index 0) — expect wlan0. */
	resp_len = sizeof(resp);
	if (e80211_req_netif_get_interfaces(req, sizeof(req), &req_len,
					    E80211_NETIF_WIFI, 0) == 0) {
		rc = e80211_bus_request(bus, E80211_NET_IF_MGMT, req, req_len,
					resp, &resp_len,
					E80211_USB_GATE_TIMEOUT_MS, NULL, NULL);
		if (rc == 0 &&
		    e80211_decode_netif_response(resp, resp_len, &nr) == 0) {
			pr_info("e80211-usb gate enum: %d iface(s)\n",
				nr.n_ifaces);
			for (i = 0; i < nr.n_ifaces; i++)
				pr_info("  idx=%u type=%u mtu=%u name=%.*s mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
					nr.ifaces[i].index,
					nr.ifaces[i].net_if_type,
					nr.ifaces[i].mtu,
					(int)nr.ifaces[i].name_len,
					nr.ifaces[i].name,
					nr.ifaces[i].mac_address[0],
					nr.ifaces[i].mac_address[1],
					nr.ifaces[i].mac_address[2],
					nr.ifaces[i].mac_address[3],
					nr.ifaces[i].mac_address[4],
					nr.ifaces[i].mac_address[5]);
			/* M3: bring up the cfg80211 station for the first
			 * Wi-Fi interface the peer enumerated. */
			if (nr.n_ifaces > 0) {
				usb->cfg80211 = e80211_cfg80211_register(
					bus, nr.ifaces[0].mac_address,
					nr.ifaces[0].index);
				if (IS_ERR(usb->cfg80211)) {
					pr_err("e80211-usb: cfg80211 register failed %ld\n",
					       PTR_ERR(usb->cfg80211));
					usb->cfg80211 = NULL;
				}
			} else {
				pr_warn("e80211-usb: no Wi-Fi iface on peer\n");
			}
		} else {
			pr_err("e80211-usb gate enum: rc=%d\n", rc);
		}
	}

	/* Gate 3: GET_WIFI_VERSION (request type 7) — firmware primitive is
	 * known-missing; report whatever the peer returns. */
	resp_len = sizeof(resp);
	if (e80211_req_get_wifi_version(req, sizeof(req), &req_len) == 0) {
		rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, req_len,
					resp, &resp_len,
					E80211_USB_GATE_TIMEOUT_MS, NULL, NULL);
		if (rc == 0 &&
		    e80211_decode_wifi_response(resp, resp_len, &wr) == 0)
			pr_info("e80211-usb gate wifi-version: present=%d %u.%u.%u\n",
				wr.version_present, wr.version.driver_major,
				wr.version.driver_minor, wr.version.driver_patch);
		else
			pr_info("e80211-usb gate wifi-version: rc=%d (firmware primitive may be missing)\n",
				rc);
	}
}

/* ---- USB driver ---- */

static int e80211_usb_probe(struct usb_interface *intf,
			    const struct usb_device_id *id)
{
	struct usb_device *udev = interface_to_usbdev(intf);
	struct e80211_usb *usb;
	int rc;

	(void)id;
	usb = kzalloc(sizeof(*usb), GFP_KERNEL);
	if (!usb)
		return -ENOMEM;

	usb->udev = udev;
	usb->ctrl_intf = intf;

	rc = usb_find_data_intf(usb);
	if (rc) {
		pr_err("e80211-usb: no CDC-Data interface found\n");
		rc = -ENODEV;
		goto err_free;
	}
	rc = usb_driver_claim_interface(&e80211_usb_driver, usb->data_intf,
					usb);
	if (rc) {
		pr_err("e80211-usb: cannot claim data interface %d\n", rc);
		goto err_free;
	}
	rc = usb_find_endpoints(usb);
	if (rc) {
		pr_err("e80211-usb: bulk endpoints not found\n");
		goto err_release;
	}

	usb->rx_buf = kmalloc(E80211_USB_RX_BUF_SIZE, GFP_KERNEL);
	usb->frame_buf = kmalloc(E80211_MAX_FRAME, GFP_KERNEL);
	usb->tx_buf = kmalloc(E80211_MAX_FRAME, GFP_KERNEL);
	usb->rx_urb = usb_alloc_urb(0, GFP_KERNEL);
	usb->tx_urb = usb_alloc_urb(0, GFP_KERNEL);
	if (!usb->rx_buf || !usb->frame_buf || !usb->tx_buf ||
	    !usb->rx_urb || !usb->tx_urb) {
		rc = -ENOMEM;
		goto err_release;
	}

	init_completion(&usb->tx_done);
	INIT_WORK(&usb->rx_work, usb_rx_work_fn);

	usb->t.ops = &e80211_usb_ops;
	usb->t.priv = usb;
	usb->t.max_frame = E80211_MAX_FRAME;
	usb->t.max_transaction = E80211_MAX_FRAME;

	usb->bus = e80211_bus_create(&usb->t);
	if (IS_ERR(usb->bus)) {
		rc = PTR_ERR(usb->bus);
		goto err_free_urbs;
	}

	rc = e80211_bus_open(usb->bus);
	if (rc) {
		pr_err("e80211-usb: handshake failed %d\n", rc);
		goto err_destroy_bus;
	}

	usb->linked = true;
	usb_set_intfdata(intf, usb);
	pr_info("e80211-usb: bound to %s; link up (proto v%u mask 0x%04x)\n",
		udev->devpath, e80211_bus_protocol_version(usb->bus),
		e80211_bus_supported_types(usb->bus));

	usb_run_gates(usb);

	/* HCI port (type 3): optional auxiliary port. A failure here (mask
	 * lacks HCI, tty registration) must not fail the Wi-Fi probe. */
	usb->h4 = e80211_h4_register(usb->bus, &intf->dev);
	if (IS_ERR(usb->h4))
		usb->h4 = NULL;	/* register already logged */
	return 0;

err_destroy_bus:
	e80211_bus_destroy(usb->bus);
err_free_urbs:
	usb_free_urb(usb->rx_urb);
	usb_free_urb(usb->tx_urb);
	kfree(usb->rx_buf);
	kfree(usb->frame_buf);
	kfree(usb->tx_buf);
err_release:
	usb_driver_release_interface(&e80211_usb_driver, usb->data_intf);
err_free:
	kfree(usb);
	return rc;
}

static void e80211_usb_disconnect(struct usb_interface *intf)
{
	struct e80211_usb *usb = usb_get_intfdata(intf);

	/* The data interface is claimed and shares this context; only the
	 * control interface (the probed owner) may tear it down. Without
	 * this guard, disconnect() re-entered for the claimed data interface
	 * (via release_interface below, or the core during deregistration)
	 * would free the shared context and URBs a second time. */
	if (!usb || intf != usb->ctrl_intf)
		return;
	usb_set_intfdata(intf, NULL);
	usb->disconnected = true;
	/* Tear down the cfg80211 station before the bus: releases the
	 * WIFI_MGMT handler and unregisters the netdev/wiphy. */
	e80211_cfg80211_unregister(usb->cfg80211);

	/* HCI port before the bus: releases the type-3 handler and the
	 * virtual tty while the bus can still deliver. */
	e80211_h4_unregister(usb->h4);
	/* bus_destroy -> bus_close -> transport stop: kills URBs, cancels
	 * the RX work, drains callbacks. */
	e80211_bus_destroy(usb->bus);
	usb_driver_release_interface(&e80211_usb_driver, usb->data_intf);
	usb_free_urb(usb->rx_urb);
	usb_free_urb(usb->tx_urb);
	kfree(usb->rx_buf);
	kfree(usb->frame_buf);
	kfree(usb->tx_buf);
	kfree(usb);
}

static const struct usb_device_id e80211_usb_id_table[] = {
	{ USB_DEVICE_AND_INTERFACE_INFO(E80211_USB_VID, E80211_USB_PID,
					E80211_USB_CDC_COMM,
					E80211_USB_CDC_ACM, 0) },
	{ }
};
MODULE_DEVICE_TABLE(usb, e80211_usb_id_table);

static struct usb_driver e80211_usb_driver = {
	.name		= "e80211_usb",
	.probe		= e80211_usb_probe,
	.disconnect	= e80211_usb_disconnect,
	.id_table	= e80211_usb_id_table,
};

int e80211_usb_init(void)
{
	return usb_register(&e80211_usb_driver);
}

void e80211_usb_exit(void)
{
	usb_deregister(&e80211_usb_driver);
}
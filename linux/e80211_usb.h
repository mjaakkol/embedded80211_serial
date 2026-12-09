/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Native USB CDC-ACM transport for the embedded80211 link (M2).
 *
 * Binds to the nRF7002 DK's CDC-ACM control interface (VID 0x2FE3), claims
 * the paired data interface (CDC Union slave) as a unit — ftdi_sio-style
 * device claim per ADR 0005 D4, not per-interface cdc_acm — and moves whole
 * v1 frames over the bulk endpoints. RX bulk-IN bytes are reassembled by the
 * shared stream assembler and delivered to the link engine; the link engine
 * (e80211_bus) is created and opened here so the M2 gates (PROTOCOL_INFO
 * handshake, GET_PROTOCOL_VERSION, NET_IF enumeration, GET_WIFI_VERSION) run
 * over the native transport at probe.
 */
#ifndef E80211_USB_H
#define E80211_USB_H

/* Register / unregister the USB driver. Called from the module init/exit. */
int  e80211_usb_init(void);
void e80211_usb_exit(void);

#endif /* E80211_USB_H */
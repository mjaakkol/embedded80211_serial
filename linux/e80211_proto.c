// SPDX-License-Identifier: GPL-2.0
#include "e80211_proto.h"

#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

/* ------------------------------------------------------------------ */
/* Request builders                                                    */
/* ------------------------------------------------------------------ */

int e80211_req_get_wifi_version(u8 *buf, size_t cap, size_t *out_len)
{
	struct pb_writer w;
	int rc;

	pb_winit(&w, buf, cap);
	/* WifiMgmtRequest{ request_id = GET_WIFI_VERSION(7),
	 *             get_version_req = {} }  ->  08 07 3a 00 */
	rc = pb_wfield_varint(&w, 1, E80211_REQ_GET_WIFI_VERSION);
	if (rc)
		return rc;
	rc = pb_wfield_empty(&w, E80211_WREQ_GET_VERSION);
	if (rc)
		return rc;
	*out_len = w.len;
	return w.overflow ? -1 : 0;
}

int e80211_req_get_protocol_version(u8 *buf, size_t cap, size_t *out_len)
{
	struct pb_writer w;
	int rc;

	pb_winit(&w, buf, cap);
	/* ID-only request: WifiMgmtRequest{ request_id = 13 } -> 08 0d */
	rc = pb_wfield_varint(&w, 1, E80211_REQ_GET_PROTOCOL_VERSION);
	if (rc)
		return rc;
	*out_len = w.len;
	return w.overflow ? -1 : 0;
}

int e80211_req_netif_get_interfaces(u8 *buf, size_t cap, size_t *out_len,
				    u32 net_if_type, u32 index)
{
	u8 subbuf[16];
	struct pb_writer sub, w;
	size_t sublen;
	int rc;

	/* RequestInterfaces{ net_if_type=1, index=2 }; proto3 elides 0s, so an
	 * all-types / all-index query (0,0) encodes to an empty submessage. */
	pb_winit(&sub, subbuf, sizeof(subbuf));
	rc = pb_wfield_u32(&sub, 1, net_if_type);
	if (rc)
		return rc;
	rc = pb_wfield_u32(&sub, 2, index);
	if (rc)
		return rc;
	sublen = sub.len;

	pb_winit(&w, buf, cap);
	rc = pb_wfield_varint(&w, 1, E80211_NETIF_REQ_GET_INTERFACES_ID);
	if (rc)
		return rc;
	rc = pb_wfield_len(&w, 2, subbuf, sublen);	/* get_interfaces */
	if (rc)
		return rc;
	*out_len = w.len;
	return w.overflow ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* Response decoders                                                   */
/* ------------------------------------------------------------------ */

static int decode_wifi_version(const u8 *d, size_t n,
			       struct e80211_wifi_version *v)
{
	struct pb_reader r;
	u32 field, wire;
	u64 vv;
	const u8 *bd;
	size_t bn;

	memset(v, 0, sizeof(*v));
	pb_rinit(&r, d, n);
	while (!pb_reof(&r)) {
		if (pb_rtag(&r, &field, &wire))
			return -1;
		switch (field) {
		case 1:
			if (pb_rvarint(&r, &vv))
				return -1;
			v->driver_major = (u32)vv;
			break;
		case 2:
			if (pb_rvarint(&r, &vv))
				return -1;
			v->driver_minor = (u32)vv;
			break;
		case 3:
			if (pb_rvarint(&r, &vv))
				return -1;
			v->driver_patch = (u32)vv;
			break;
		case 4:
			if (pb_rbytes(&r, &bd, &bn))
				return -1;
			if (bn > E80211_WIFI_FW_VERSION_MAX)
				bn = E80211_WIFI_FW_VERSION_MAX;
			memcpy(v->firmware_version, bd, bn);
			v->firmware_version[bn] = '\0';
			v->firmware_len = bn;
			break;
		default:
			if (pb_rskip(&r, wire))
				return -1;
			break;
		}
	}
	return 0;
}

int e80211_decode_wifi_response(const u8 *data, size_t len,
				struct e80211_wifi_response *out)
{
	struct pb_reader r;
	u32 field, wire;
	u64 vv;
	const u8 *d;
	size_t n;

	memset(out, 0, sizeof(*out));
	pb_rinit(&r, data, len);
	while (!pb_reof(&r)) {
		if (pb_rtag(&r, &field, &wire))
			return -1;
		switch (field) {
		case 1:				/* request_id */
			if (pb_rvarint(&r, &vv))
				return -1;
			out->request_id = (u32)vv;
			break;
		case E80211_WRESP_STATUS: {		/* WifiStatusResponse */
			struct pb_reader s;
			u32 sf, sw;

			if (pb_rbytes(&r, &d, &n))
				return -1;
			out->payload_field = field;
			out->status_present = 1;
			pb_rinit(&s, d, n);
			while (!pb_reof(&s)) {
				if (pb_rtag(&s, &sf, &sw))
					return -1;
				if (sf == 1) {
					if (pb_rvarint(&s, &vv))
						return -1;
					out->status_success = (vv != 0);
				} else if (sf == 2) {
					if (pb_rvarint(&s, &vv))
						return -1;
					out->status_error_code = (s32)vv;
				} else if (pb_rskip(&s, sw)) {
					return -1;
				}
			}
			break;
		}
		case E80211_WRESP_GET_VERSION: {	/* GetWifiVersionResponse */
			struct pb_reader s;
			u32 sf, sw;

			if (pb_rbytes(&r, &d, &n))
				return -1;
			out->payload_field = field;
			out->version_present = 1;
			pb_rinit(&s, d, n);
			while (!pb_reof(&s)) {
				if (pb_rtag(&s, &sf, &sw))
					return -1;
				if (sf == 1) {		/* version */
					const u8 *vd;
					size_t vn;

					if (pb_rbytes(&s, &vd, &vn))
						return -1;
					if (decode_wifi_version(vd, vn,
								&out->version))
						return -1;
				} else if (pb_rskip(&s, sw)) {
					return -1;
				}
			}
			break;
		}
		case E80211_WRESP_GET_PROTOCOL_VERSION: { /* ProtocolVersionResponse */
			struct pb_reader s;
			u32 sf, sw;

			if (pb_rbytes(&r, &d, &n))
				return -1;
			out->payload_field = field;
			out->proto_version_present = 1;
			pb_rinit(&s, d, n);
			while (!pb_reof(&s)) {
				if (pb_rtag(&s, &sf, &sw))
					return -1;
				if (sf == 1) {
					if (pb_rvarint(&s, &vv))
						return -1;
					out->proto_major = (u32)vv;
				} else if (sf == 2) {
					if (pb_rvarint(&s, &vv))
						return -1;
					out->proto_minor = (u32)vv;
				} else if (pb_rskip(&s, sw)) {
					return -1;
				}
			}
			break;
		}
		default:
			if (pb_rskip(&r, wire))
				return -1;
			break;
		}
	}
	return 0;
}

static int decode_netif(const u8 *d, size_t n, struct e80211_netif *ni)
{
	struct pb_reader r;
	u32 field, wire;
	u64 vv;
	const u8 *bd;
	size_t bn;

	memset(ni, 0, sizeof(*ni));
	pb_rinit(&r, d, n);
	while (!pb_reof(&r)) {
		if (pb_rtag(&r, &field, &wire))
			return -1;
		switch (field) {
		case 1:
			if (pb_rvarint(&r, &vv))
				return -1;
			ni->index = (u32)vv;
			break;
		case 2:
			if (pb_rvarint(&r, &vv))
				return -1;
			ni->net_if_type = (u32)vv;
			break;
		case 3:
			if (pb_rbytes(&r, &bd, &bn))
				return -1;
			if (bn > sizeof(ni->mac_address))
				bn = sizeof(ni->mac_address);
			memcpy(ni->mac_address, bd, bn);
			ni->mac_len = (int)bn;
			break;
		case 5:
			if (pb_rvarint(&r, &vv))
				return -1;
			ni->mtu = (u32)vv;
			break;
		case 6:
			if (pb_rbytes(&r, &bd, &bn))
				return -1;
			if (bn > E80211_NETIF_NAME_MAX - 1)
				bn = E80211_NETIF_NAME_MAX - 1;
			memcpy(ni->name, bd, bn);
			ni->name[bn] = '\0';
			ni->name_len = bn;
			break;
		case 7:
			if (pb_rvarint(&r, &vv))
				return -1;
			ni->oper_state = (u32)vv;
			break;
		case 8:
			if (pb_rvarint(&r, &vv))
				return -1;
			ni->admin_up = (vv != 0);
			break;
		case 9:
			if (pb_rvarint(&r, &vv))
				return -1;
			ni->carrier_ok = (vv != 0);
			break;
		case 10:
			if (pb_rvarint(&r, &vv))
				return -1;
			ni->dormant = (vv != 0);
			break;
		case 12:
			if (pb_rvarint(&r, &vv))
				return -1;
			ni->flags = (u32)vv;
			break;
		default:
			if (pb_rskip(&r, wire))
				return -1;
			break;
		}
	}
	return 0;
}

int e80211_decode_netif_response(const u8 *data, size_t len,
				 struct e80211_netif_response *out)
{
	struct pb_reader r;
	u32 field, wire;
	u64 vv;
	const u8 *d;
	size_t n;

	memset(out, 0, sizeof(*out));
	pb_rinit(&r, data, len);
	while (!pb_reof(&r)) {
		if (pb_rtag(&r, &field, &wire))
			return -1;
		switch (field) {
		case 1:				/* request_id */
			if (pb_rvarint(&r, &vv))
				return -1;
			out->request_id = (u32)vv;
			break;
		case 2:				/* status (int32) */
			if (pb_rvarint(&r, &vv))
				return -1;
			out->status = (s32)vv;
			break;
		case E80211_NRESP_INTERFACES: {		/* RequestInterfacesResponse */
			struct pb_reader s;
			u32 sf, sw;

			if (pb_rbytes(&r, &d, &n))
				return -1;
			pb_rinit(&s, d, n);
			while (!pb_reof(&s)) {
				if (pb_rtag(&s, &sf, &sw))
					return -1;
				if (sf == 1) {		/* net_ifs (repeated) */
					const u8 *nd;
					size_t nn;

					if (pb_rbytes(&s, &nd, &nn))
						return -1;
					if (out->n_ifaces < E80211_NETIF_MAX) {
						if (decode_netif(nd, nn,
								&out->ifaces[out->n_ifaces]))
							return -1;
						out->n_ifaces++;
					}
				} else if (pb_rskip(&s, sw)) {
					return -1;
				}
			}
			break;
		}
		default:
			if (pb_rskip(&r, wire))
				return -1;
			break;
		}
	}
	return 0;
}
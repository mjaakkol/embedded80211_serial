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
		case E80211_WRESP_GET_REG: {	/* GetRegulatoryDomainResponse */
			if (pb_rbytes(&r, &d, &n))
				return -1;
			out->payload_field = field;
			out->reg_domain_payload = d;
			out->reg_domain_payload_len = n;
			break;
		}
		case E80211_WRESP_GET_IFACE_STATUS: { /* GetInterfaceStatusResponse */
			if (pb_rbytes(&r, &d, &n))
				return -1;
			out->payload_field = field;
			out->iface_status_payload = d;
			out->iface_status_payload_len = n;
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

/* ------------------------------------------------------------------ */
/* Scan (M3): wildcard SCAN request + ScanDoneEvent decode             */
/* ------------------------------------------------------------------ */

int e80211_req_scan(u8 *buf, size_t cap, size_t *out_len, u32 iface_index)
{
	u8 subbuf[8];
	struct pb_writer sub, w;
	int rc;

	/* WifiScanRequest{ iface_index=1 }; params (2) absent => wildcard. */
	pb_winit(&sub, subbuf, sizeof(subbuf));
	rc = pb_wfield_u32(&sub, 1, iface_index);
	if (rc)
		return rc;

	pb_winit(&w, buf, cap);
	rc = pb_wfield_varint(&w, 1, E80211_REQ_SCAN);	/* request_id */
	if (rc)
		return rc;
	rc = pb_wfield_len(&w, E80211_WREQ_SCAN, subbuf, sub.len);
	if (rc)
		return rc;
	*out_len = w.len;
	return w.overflow ? -1 : 0;
}

static int decode_scan_result(const u8 *d, size_t n,
			      struct e80211_scan_result *r)
{
	struct pb_reader rd;
	u32 field, wire;
	u64 vv;
	const u8 *bd;
	size_t bn;

	memset(r, 0, sizeof(*r));
	pb_rinit(&rd, d, n);
	while (!pb_reof(&rd)) {
		if (pb_rtag(&rd, &field, &wire))
			return -1;
		switch (field) {
		case 1:				/* ssid */
			if (pb_rbytes(&rd, &bd, &bn))
				return -1;
			if (bn > sizeof(r->ssid))
				bn = sizeof(r->ssid);
			memcpy(r->ssid, bd, bn);
			r->ssid_len = bn;
			break;
		case 2:				/* bssid */
			if (pb_rbytes(&rd, &bd, &bn))
				return -1;
			if (bn > sizeof(r->bssid))
				bn = sizeof(r->bssid);
			memcpy(r->bssid, bd, bn);
			r->bssid_len = (int)bn;
			break;
		case 3:				/* channel */
			if (pb_rvarint(&rd, &vv))
				return -1;
			r->channel = (u32)vv;
			break;
		case 4:				/* rssi (int32) */
			if (pb_rvarint(&rd, &vv))
				return -1;
			r->rssi = (s32)vv;
			break;
		case 5:				/* security */
			if (pb_rvarint(&rd, &vv))
				return -1;
			r->security = (u32)vv;
			break;
		case 8:				/* band */
			if (pb_rvarint(&rd, &vv))
				return -1;
			r->band = (u32)vv;
			break;
		default:
			if (pb_rskip(&rd, wire))
				return -1;
			break;
		}
	}
	return 0;
}

int e80211_decode_scan_done(const u8 *data, size_t len,
			    struct e80211_scan_done *out)
{
	struct pb_reader r, ev, s;
	u32 field, wire;
	u64 vv;
	const u8 *d;
	size_t n;

	memset(out, 0, sizeof(*out));
	/* The WIFI_MGMT notification payload is a WifiMgmtNotification:
	 *   WifiMgmtNotification { WifiEvent event = 1; }
	 *   WifiEvent { uint32 iface_index = 1;
	 *               oneof event_data { ScanDoneEvent scan_done_event = 2; ... } }
	 *   ScanDoneEvent { int32 status = 1;   // proto3 omits it when 0
	 *                   repeated WifiScanResult all_results = 2; }
	 * status_present marks a ScanDoneEvent as present, so a successful
	 * scan (status elided == 0) still completes rather than timing out.
	 */
	pb_rinit(&r, data, len);
	while (!pb_reof(&r)) {
		if (pb_rtag(&r, &field, &wire))
			return -1;
		if (field != 1 || wire != 2) {	/* only event (WifiEvent) */
			if (pb_rskip(&r, wire))
				return -1;
			continue;
		}
		if (pb_rbytes(&r, &d, &n))
			return -1;
		pb_rinit(&ev, d, n);
		while (!pb_reof(&ev)) {
			u32 ef, ew;

			if (pb_rtag(&ev, &ef, &ew))
				return -1;
			if (ef != 2) {		/* iface_index / other oneof arms */
				if (pb_rskip(&ev, ew))
					return -1;
				continue;
			}
			if (pb_rbytes(&ev, &d, &n))
				return -1;
			out->status_present = 1;	/* ScanDoneEvent present */
			pb_rinit(&s, d, n);
			while (!pb_reof(&s)) {
				u32 sf, sw;

				if (pb_rtag(&s, &sf, &sw))
					return -1;
				if (sf == 1) {		/* status (optional) */
					if (pb_rvarint(&s, &vv))
						return -1;
					out->status = (s32)vv;
				} else if (sf == 2) {	/* all_results (repeated) */
					const u8 *nd;
					size_t nn;

					if (pb_rbytes(&s, &nd, &nn))
						return -1;
					if (out->n_results < E80211_SCAN_MAX) {
						if (decode_scan_result(nd, nn,
								&out->results[out->n_results]))
							return -1;
						out->n_results++;
					}
				} else if (pb_rskip(&s, sw)) {
					return -1;
				}
			}
		}
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Join (M4): CONNECT / DISCONNECT requests + result event decode      */
/* ------------------------------------------------------------------ */

int e80211_req_connect(u8 *buf, size_t cap, size_t *out_len,
		       const struct e80211_connect_params *p)
{
	u8 subbuf[256];
	struct pb_writer sub, w;
	int rc;

	/* WifiConnectRequest{iface_index=1, ssid=2, security_type=3,
	 * psk=4, sae_password=6, channel=8, bssid=9, timeout_ms=11,
	 * mfp=12, band=13}; optional fields omitted when empty. */
	pb_winit(&sub, subbuf, sizeof(subbuf));
	rc = pb_wfield_u32(&sub, 1, p->iface_index);
	if (rc)
		return rc;
	rc = pb_wfield_len(&sub, 2, p->ssid, p->ssid_len);
	if (rc)
		return rc;
	rc = pb_wfield_u32(&sub, 3, p->security_type);
	if (rc)
		return rc;
	if (p->psk_len) {
		rc = pb_wfield_len(&sub, 4, p->psk, p->psk_len);
		if (rc)
			return rc;
	}
	if (p->sae_password_len) {
		rc = pb_wfield_len(&sub, 6, p->sae_password,
				   p->sae_password_len);
		if (rc)
			return rc;
	}
	if (p->channel) {
		rc = pb_wfield_u32(&sub, 8, p->channel);
		if (rc)
			return rc;
	}
	if (p->bssid_len) {
		rc = pb_wfield_len(&sub, 9, p->bssid, p->bssid_len);
		if (rc)
			return rc;
	}
	if (p->timeout_ms) {
		rc = pb_wfield_u32(&sub, 11, p->timeout_ms);
		if (rc)
			return rc;
	}
	if (p->mfp) {
		rc = pb_wfield_u32(&sub, 12, p->mfp);
		if (rc)
			return rc;
	}
	if (p->band) {
		rc = pb_wfield_u32(&sub, 13, p->band);
		if (rc)
			return rc;
	}

	pb_winit(&w, buf, cap);
	rc = pb_wfield_varint(&w, 1, E80211_REQ_CONNECT);	/* request_id */
	if (rc)
		return rc;
	rc = pb_wfield_len(&w, E80211_WREQ_CONNECT, subbuf, sub.len);
	if (rc)
		return rc;
	*out_len = w.len;
	return w.overflow ? -1 : 0;
}

int e80211_req_disconnect(u8 *buf, size_t cap, size_t *out_len,
			  u32 iface_index)
{
	u8 subbuf[8];
	struct pb_writer sub, w;
	int rc;

	/* WifiDisconnectRequest{iface_index=1}. */
	pb_winit(&sub, subbuf, sizeof(subbuf));
	rc = pb_wfield_u32(&sub, 1, iface_index);
	if (rc)
		return rc;

	pb_winit(&w, buf, cap);
	rc = pb_wfield_varint(&w, 1, E80211_REQ_DISCONNECT);	/* request_id */
	if (rc)
		return rc;
	rc = pb_wfield_len(&w, E80211_WREQ_DISCONNECT, subbuf, sub.len);
	if (rc)
		return rc;
	*out_len = w.len;
	return w.overflow ? -1 : 0;
}

/* Parse WifiMgmtNotification{event=1 -> WifiEvent{oneof arm}} and return the
 * submessage of the requested oneof arm. *present is 0 when the arm is absent
 * (a well-formed notification carrying a different event). Returns 0 on
 * success (arm found or absent), -1 on malformed input. */
static int parse_wifi_event_arm(const u8 *data, size_t len, u32 arm,
				const u8 **arm_d, size_t *arm_n, int *present)
{
	struct pb_reader r, ev;
	u32 field, wire;
	const u8 *d;
	size_t n;

	*present = 0;
	pb_rinit(&r, data, len);
	while (!pb_reof(&r)) {
		if (pb_rtag(&r, &field, &wire))
			return -1;
		if (field != 1 || wire != 2) {	/* WifiMgmtNotification.event */
			if (pb_rskip(&r, wire))
				return -1;
			continue;
		}
		if (pb_rbytes(&r, &d, &n))
			return -1;
		pb_rinit(&ev, d, n);		/* WifiEvent */
		while (!pb_reof(&ev)) {
			u32 ef, ew;

			if (pb_rtag(&ev, &ef, &ew))
				return -1;
			if (ef == arm && ew == 2) {
				if (pb_rbytes(&ev, arm_d, arm_n))
					return -1;
				*present = 1;
				return 0;
			}
			if (pb_rskip(&ev, ew))
				return -1;
		}
	}
	return 0;
}

int e80211_decode_connect_result(const u8 *data, size_t len,
				 struct e80211_connect_result *out)
{
	struct pb_reader s;
	u32 field, wire;
	u64 vv;
	const u8 *d;
	size_t n;
	int present;

	memset(out, 0, sizeof(*out));
	if (parse_wifi_event_arm(data, len, 3, &d, &n, &present))
		return -1;
	out->present = present;
	if (!present)
		return 0;
	/* ConnectResultEvent{int32 status=1}; proto3 elides status==0. */
	pb_rinit(&s, d, n);
	while (!pb_reof(&s)) {
		if (pb_rtag(&s, &field, &wire))
			return -1;
		if (field == 1) {
			if (pb_rvarint(&s, &vv))
				return -1;
			out->status = (s32)vv;
		} else if (pb_rskip(&s, wire)) {
			return -1;
		}
	}
	return 0;
}

int e80211_decode_disconnect_result(const u8 *data, size_t len,
				    struct e80211_disconnect_result *out)
{
	struct pb_reader s;
	u32 field, wire;
	u64 vv;
	const u8 *d;
	size_t n;
	int present;

	memset(out, 0, sizeof(*out));
	if (parse_wifi_event_arm(data, len, 4, &d, &n, &present))
		return -1;
	out->present = present;
	if (!present)
		return 0;
	/* DisconnectResultEvent{initiated_by_user=1, reason_code=2}. */
	pb_rinit(&s, d, n);
	while (!pb_reof(&s)) {
		if (pb_rtag(&s, &field, &wire))
			return -1;
		switch (field) {
		case 1:
			if (pb_rvarint(&s, &vv))
				return -1;
			out->initiated_by_user = vv ? 1 : 0;
			break;
		case 2:
			if (pb_rvarint(&s, &vv))
				return -1;
			out->reason_code_present = 1;
			out->reason_code = (u32)vv;
			break;
		default:
			if (pb_rskip(&s, wire))
				return -1;
			break;
		}
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Power save (M4 settings): SET_PS_CONFIG request                      */
/* ------------------------------------------------------------------ */

int e80211_req_set_ps_config(u8 *buf, size_t cap, size_t *out_len,
			     u32 iface_index, int enabled, u32 timeout_ms)
{
	u8 ps[16], cfg[24], req[40];
	struct pb_writer pw, cw, rw, w;
	int rc;

	/* WifiPsSettings{enabled=1, timeout_ms=4 (when set)}. */
	pb_winit(&pw, ps, sizeof(ps));
	rc = pb_wfield_varint(&pw, 1, enabled ? 1 : 0);
	if (rc)
		return rc;
	if (timeout_ms) {
		rc = pb_wfield_u32(&pw, 4, timeout_ms);
		if (rc)
			return rc;
	}

	/* WifiPowerSaveConfig{ps_settings=1, type=2:MODEM}. */
	pb_winit(&cw, cfg, sizeof(cfg));
	rc = pb_wfield_len(&cw, 1, ps, pw.len);
	if (rc)
		return rc;
	rc = pb_wfield_u32(&cw, 2, E80211_PS_MODEM);
	if (rc)
		return rc;

	/* SetPowerSaveConfigRequest{iface_index=1, config=2}. */
	pb_winit(&rw, req, sizeof(req));
	rc = pb_wfield_u32(&rw, 1, iface_index);
	if (rc)
		return rc;
	rc = pb_wfield_len(&rw, 2, cfg, cw.len);
	if (rc)
		return rc;

	/* WifiMgmtRequest{request_id=SET_PS_CONFIG(8), set_ps_config_req=8}. */
	pb_winit(&w, buf, cap);
	rc = pb_wfield_varint(&w, 1, E80211_REQ_SET_PS_CONFIG);
	if (rc)
		return rc;
	rc = pb_wfield_len(&w, E80211_WREQ_SET_PS, req, rw.len);
	if (rc)
		return rc;
	*out_len = w.len;
	return w.overflow ? -1 : 0;
}

/* ---- Regulatory domain (M4 settings) ------------------------------- */

int e80211_req_get_reg_domain(u8 *buf, size_t cap, size_t *out_len,
			      u32 iface_index)
{
	u8 req[8];
	struct pb_writer rw, w;
	int rc;

	/* GetRegulatoryDomainRequest{iface_index=1}. */
	pb_winit(&rw, req, sizeof(req));
	rc = pb_wfield_u32(&rw, 1, iface_index);
	if (rc)
		return rc;

	/* WifiMgmtRequest{request_id=GET_REG_DOMAIN(11),
	 * get_reg_domain_req=11}. */
	pb_winit(&w, buf, cap);
	rc = pb_wfield_varint(&w, 1, E80211_REQ_GET_REG_DOMAIN);
	if (rc)
		return rc;
	rc = pb_wfield_len(&w, E80211_WREQ_GET_REG, req, rw.len);
	if (rc)
		return rc;
	*out_len = w.len;
	return w.overflow ? -1 : 0;
}

int e80211_req_set_reg_domain(u8 *buf, size_t cap, size_t *out_len,
			      u32 iface_index,
			      const u8 alpha2[E80211_REG_COUNTRY_LEN],
			      int force)
{
	u8 rd[8], req[24];
	struct pb_writer dw, rw, w;
	int rc;

	/* WifiRegDomain{country_code=1 (fixed 2 bytes), force_update=2};
	 * proto3 elides the false bool. */
	pb_winit(&dw, rd, sizeof(rd));
	rc = pb_wfield_len(&dw, 1, alpha2, E80211_REG_COUNTRY_LEN);
	if (rc)
		return rc;
	if (force) {
		rc = pb_wfield_varint(&dw, 2, 1);
		if (rc)
			return rc;
	}

	/* SetRegulatoryDomainRequest{iface_index=1, reg_domain=2}. */
	pb_winit(&rw, req, sizeof(req));
	rc = pb_wfield_u32(&rw, 1, iface_index);
	if (rc)
		return rc;
	rc = pb_wfield_len(&rw, 2, rd, dw.len);
	if (rc)
		return rc;

	/* WifiMgmtRequest{request_id=SET_REG_DOMAIN(10),
	 * set_reg_domain_req=10}. */
	pb_winit(&w, buf, cap);
	rc = pb_wfield_varint(&w, 1, E80211_REQ_SET_REG_DOMAIN);
	if (rc)
		return rc;
	rc = pb_wfield_len(&w, E80211_WREQ_SET_REG, req, rw.len);
	if (rc)
		return rc;
	*out_len = w.len;
	return w.overflow ? -1 : 0;
}

static int decode_reg_chan_info(const u8 *d, size_t n,
				struct e80211_reg_chan_info *ci)
{
	struct pb_reader r;
	u32 field, wire;
	u64 vv;

	memset(ci, 0, sizeof(*ci));
	pb_rinit(&r, d, n);
	while (!pb_reof(&r)) {
		if (pb_rtag(&r, &field, &wire))
			return -1;
		switch (field) {
		case 1:
			if (pb_rvarint(&r, &vv))
				return -1;
			ci->center_freq_mhz = (u32)vv;
			break;
		case 2:
			if (pb_rvarint(&r, &vv))
				return -1;
			ci->max_power_dbm = (u32)vv;
			break;
		case 3:
			if (pb_rvarint(&r, &vv))
				return -1;
			ci->supported = (vv != 0);
			break;
		case 4:
			if (pb_rvarint(&r, &vv))
				return -1;
			ci->passive_only = (vv != 0);
			break;
		case 5:
			if (pb_rvarint(&r, &vv))
				return -1;
			ci->dfs = (vv != 0);
			break;
		default:
			if (pb_rskip(&r, wire))
				return -1;
			break;
		}
	}
	return 0;
}

/* Parse a GetRegulatoryDomainResponse (the WifiMgmtResponse field-5
 * payload) into a WifiRegDomain. country_code must be exactly the
 * .options fixed_length:2; channel_info entries beyond the schema
 * max_count are skipped, so a schema growth cannot overflow the decode. */
int e80211_decode_reg_domain(const u8 *data, size_t len,
			     struct e80211_reg_domain *out)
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
		case 1: {			/* reg_domain */
			struct pb_reader s;
			u32 sf, sw;
			const u8 *cd;
			size_t cn;

			if (wire != 2 || pb_rbytes(&r, &d, &n))
				return -1;
			pb_rinit(&s, d, n);
			while (!pb_reof(&s)) {
				if (pb_rtag(&s, &sf, &sw))
					return -1;
				switch (sf) {
				case 1:		/* country_code */
					if (pb_rbytes(&s, &cd, &cn))
						return -1;
					if (cn != E80211_REG_COUNTRY_LEN)
						return -1;
					out->country_code[0] = (char)cd[0];
					out->country_code[1] = (char)cd[1];
					out->country_code[2] = '\0';
					break;
				case 2:		/* force_update */
					if (pb_rvarint(&s, &vv))
						return -1;
					out->force_update = (vv != 0);
					break;
				case 3: {		/* channel_info[] */
					struct e80211_reg_chan_info ci;

					if (pb_rbytes(&s, &cd, &cn))
						return -1;
					if (decode_reg_chan_info(cd, cn, &ci))
						return -1;
					if (out->n_channels <
					    E80211_REG_CHANNEL_MAX)
						out->channels[out->n_channels++] = ci;
					break;
				}
				default:
					if (pb_rskip(&s, sw))
						return -1;
					break;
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

/* ---- Interface status (M4 join readback) --------------------------- */

int e80211_req_get_iface_status(u8 *buf, size_t cap, size_t *out_len,
				u32 iface_index)
{
	u8 req[8];
	struct pb_writer rw, w;
	int rc;

	/* GetInterfaceStatusRequest{iface_index=1}. */
	pb_winit(&rw, req, sizeof(req));
	rc = pb_wfield_u32(&rw, 1, iface_index);
	if (rc)
		return rc;

	/* WifiMgmtRequest{request_id=GET_IFACE_STATUS(12),
	 * get_iface_status_req=12}. */
	pb_winit(&w, buf, cap);
	rc = pb_wfield_varint(&w, 1, E80211_REQ_GET_IFACE_STATUS);
	if (rc)
		return rc;
	rc = pb_wfield_len(&w, E80211_WREQ_GET_IFACE_STATUS, req, rw.len);
	if (rc)
		return rc;
	*out_len = w.len;
	return w.overflow ? -1 : 0;
}

/* Parse a GetInterfaceStatusResponse (the WifiMgmtResponse field-6 payload)
 * into the fields the driver consumes for connect completion. The ssid and
 * the remaining descriptive fields are skipped. */
int e80211_decode_iface_status(const u8 *data, size_t len,
			       struct e80211_iface_status *out)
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
		case 1: {			/* status (WifiInterfaceStatus) */
			struct pb_reader s;
			u32 sf, sw;

			if (wire != 2 || pb_rbytes(&r, &d, &n))
				return -1;
			pb_rinit(&s, d, n);
			while (!pb_reof(&s)) {
				if (pb_rtag(&s, &sf, &sw))
					return -1;
				switch (sf) {
				case 1:		/* state */
					if (pb_rvarint(&s, &vv))
						return -1;
					out->state = (u32)vv;
					break;
				case 4:		/* bssid */
					if (pb_rbytes(&s, &d, &n))
						return -1;
					if (n == 6) {
						memcpy(out->bssid, d, 6);
						out->bssid_present = 1;
					}
					break;
				case 5:		/* channel */
					if (pb_rvarint(&s, &vv))
						return -1;
					out->channel = (u32)vv;
					break;
				case 15:		/* band */
					if (pb_rvarint(&s, &vv))
						return -1;
					out->band = (u32)vv;
					break;
				case 8:		/* rssi (int32) */
					if (pb_rvarint(&s, &vv))
						return -1;
					out->rssi = (s32)vv;
					out->rssi_present = 1;
					break;
				default:
					if (pb_rskip(&s, sw))
						return -1;
					break;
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
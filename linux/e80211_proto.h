/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Message-level codec for the embedded80211 Wi-Fi and net-if management
 * protobuf schemas (protos/wifi.proto, protos/network_interface.proto).
 *
 * Built on the minimal wire primitives in e80211_pb.h. Handwritten (handoff
 * R11) because the build target cannot run the nanopb generator. Field numbers
 * and proto3 default-elision follow the schemas exactly; the request builders
 * and response decoders here are validated in linux/tests/test_proto.c against
 * the handoff §3 protoc fixtures and the cli_test enumeration reference.
 *
 * This first increment covers the M0/M2 surface (GET_WIFI_VERSION,
 * GET_PROTOCOL_VERSION, interface enumeration, generic status); the scan /
 * connect / PS / regulatory / event messages are added with M3/M4.
 */
#ifndef E80211_PROTO_H
#define E80211_PROTO_H

#include "e80211_pb.h"

/* wifi.proto RequestType (also the Wi-Fi management operation ID). */
enum e80211_request_type {
	E80211_REQ_UNKNOWN		= 0,
	E80211_REQ_WIFI_CAPABILITIES	= 1,
	E80211_REQ_CONNECT		= 2,
	E80211_REQ_DISCONNECT		= 3,
	E80211_REQ_SCAN			= 4,
	E80211_REQ_AP_ENABLE		= 5,
	E80211_REQ_AP_DISABLE		= 6,
	E80211_REQ_GET_WIFI_VERSION	= 7,
	E80211_REQ_SET_PS_CONFIG	= 8,
	E80211_REQ_GET_PS_CONFIG	= 9,
	E80211_REQ_SET_REG_DOMAIN	= 10,
	E80211_REQ_GET_REG_DOMAIN	= 11,
	E80211_REQ_GET_IFACE_STATUS	= 12,
	E80211_REQ_GET_PROTOCOL_VERSION	= 13
};

/* network_interface.proto NetIfType. */
enum e80211_netif_type {
	E80211_NETIF_UNKNOWN	= 0,
	E80211_NETIF_WIFI	= 1,
	E80211_NETIF_OPENTHREAD	= 2
};

/* NetIfRequest.request_id for the get_interfaces operation (cli_test uses 1). */
#define E80211_NETIF_REQ_GET_INTERFACES_ID	1u

/* WifiMgmtRequest payload oneof field numbers. */
#define E80211_WREQ_CONNECT		2u
#define E80211_WREQ_DISCONNECT		3u
#define E80211_WREQ_SCAN		4u
#define E80211_WREQ_AP_ENABLE		5u
#define E80211_WREQ_AP_DISABLE		6u
#define E80211_WREQ_GET_VERSION		7u
#define E80211_WREQ_SET_PS		8u
#define E80211_WREQ_GET_PS		9u
#define E80211_WREQ_SET_REG		10u
#define E80211_WREQ_GET_REG		11u
#define E80211_WREQ_GET_IFACE_STATUS	12u

/* WifiMgmtResponse payload oneof field numbers. */
#define E80211_WRESP_STATUS		2u
#define E80211_WRESP_GET_VERSION	3u
#define E80211_WRESP_GET_PS		4u
#define E80211_WRESP_GET_REG		5u
#define E80211_WRESP_GET_IFACE_STATUS	6u
#define E80211_WRESP_CAPABILITIES	7u
#define E80211_WRESP_GET_PROTOCOL_VERSION	9u

/* NetIfResponse payload oneof field numbers. */
#define E80211_NRESP_INTERFACES		3u

#define E80211_WIFI_FW_VERSION_MAX	32u
#define E80211_NETIF_NAME_MAX		16u	/* Linux IFNAMSIZ */
#define E80211_NETIF_MAX		4	/* .options net_ifs max_count */

/* wifi.proto WifiVersion. */
struct e80211_wifi_version {
	u32	driver_major;
	u32	driver_minor;
	u32	driver_patch;
	u8	firmware_version[E80211_WIFI_FW_VERSION_MAX + 1];
	size_t	firmware_len;
};

/* Decoded WifiMgmtResponse: envelope plus whichever payload variant was set.
 * `payload_field` is the E80211_WRESP_* oneof field number; the driver matches
 * it against the request it serialized (management roundtrips are serialized). */
struct e80211_wifi_response {
	u32	request_id;
	u32	payload_field;	/* 0 if no known payload variant present */
	/* WifiStatusResponse (status_resp) */
	int	status_present;
	int	status_success;
	s32	status_error_code;
	/* GetWifiVersionResponse (get_version_resp) */
	struct e80211_wifi_version version;
	int	version_present;
	/* ProtocolVersionResponse (get_protocol_version_resp) */
	u32	proto_major;
	u32	proto_minor;
	int	proto_version_present;
};

/* network_interface.proto NetworkInterface (fields the driver consumes). */
struct e80211_netif {
	u32	index;		/* 1-based peer interface index */
	u32	net_if_type;	/* E80211_NETIF_* */
	u8	mac_address[6];
	int	mac_len;
	u32	mtu;
	char	name[E80211_NETIF_NAME_MAX];
	size_t	name_len;
	u32	oper_state;
	int	admin_up;
	int	carrier_ok;
	int	dormant;
	u32	flags;
};

/* Decoded NetIfResponse (interface enumeration). */
struct e80211_netif_response {
	u32	request_id;
	s32	status;			/* 0 = success */
	struct e80211_netif ifaces[E80211_NETIF_MAX];
	int	n_ifaces;
};

/* ---- Request builders ------------------------------------------------
 * Encode a request into `buf` (>= a few dozen bytes); on success set
 * *out_len and return 0; on overflow return -1 (writer.overflow set). */
int e80211_req_get_wifi_version(u8 *buf, size_t cap, size_t *out_len);
int e80211_req_get_protocol_version(u8 *buf, size_t cap, size_t *out_len);
int e80211_req_netif_get_interfaces(u8 *buf, size_t cap, size_t *out_len,
				    u32 net_if_type, u32 index);

/* ---- Response decoders ------------------------------------------------
 * Parse a device->host payload; return 0 on success, -1 on malformed input.
 * Unknown fields are skipped, so a schema addition does not break decode. */
int e80211_decode_wifi_response(const u8 *data, size_t len,
				struct e80211_wifi_response *out);
int e80211_decode_netif_response(const u8 *data, size_t len,
				 struct e80211_netif_response *out);

/* ---- Scan (M3) ------------------------------------------------------
 * wifi.proto WifiScanResult / ScanDoneEvent + the wildcard SCAN request. */
#define E80211_SCAN_SSID_MAX	32u	/* .options ssid max_count */
#define E80211_SCAN_MAX		32	/* .options scan results max_count */

struct e80211_scan_result {
	u8	ssid[E80211_SCAN_SSID_MAX];
	size_t	ssid_len;
	u8	bssid[6];
	int	bssid_len;
	u32	channel;
	s32	rssi;			/* dBm */
	u32	security;		/* WifiSecurityType */
	u32	band;			/* WifiBand */
};

/* Decoded ScanDoneEvent (WifiEvent.scan_done_event = field 2). */
struct e80211_scan_done {
	int	status_present;
	s32	status;			/* 0 = success, <0 Zephyr errno */
	int	n_results;
	struct e80211_scan_result results[E80211_SCAN_MAX];
};

int e80211_req_scan(u8 *buf, size_t cap, size_t *out_len, u32 iface_index);
int e80211_decode_scan_done(const u8 *data, size_t len,
			    struct e80211_scan_done *out);
#endif /* E80211_PROTO_H */
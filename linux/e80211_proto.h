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
	/* GetRegulatoryDomainResponse (get_reg_domain_resp): the inner
	 * message bytes point into `data` (caller-owned); decode them with
	 * e80211_decode_reg_domain(). */
	const u8	*reg_domain_payload;
	size_t		reg_domain_payload_len;
	/* GetInterfaceStatusResponse (get_iface_status_resp): the inner
	 * message bytes point into `data`; decode them with
	 * e80211_decode_iface_status(). */
	const u8	*iface_status_payload;
	size_t		iface_status_payload_len;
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

/* ---- Join (M4) ------------------------------------------------------
 * wifi.proto WifiConnectRequest / WifiDisconnectRequest plus the
 * ConnectResultEvent / DisconnectResultEvent notifications. Join mirrors
 * the scan flow: a WifiMgmtRequest carries the request, the peer answers
 * with a WifiStatusResponse (initiation ack), then emits a result event
 * inside a WifiMgmtNotification. */
#define E80211_SSID_MAX		32u	/* Zephyr wifi_connect_req_params.ssid */
#define E80211_PSK_MAX		64u	/* WEP hex max; PSK passphrase 8-63 */
#define E80211_SAE_PWD_MAX	128u	/* firmware MAX_SAE_PASSWORD_LEN_CB */

/* WifiSecurityType (wifi.proto) values the driver selects. */
#define E80211_SEC_NONE		1u	/* WIFI_SECURITY_TYPE_NONE (open) */
#define E80211_SEC_PSK		3u	/* WIFI_SECURITY_TYPE_PSK (WPA2-PSK) */
#define E80211_SEC_SAE		7u	/* WIFI_SECURITY_TYPE_SAE (WPA3-SAE) */
#define E80211_SEC_SAE_AUTO	14u	/* ..._SAE_AUTO (HnP and H2E) */

/* WifiMfpOptions (wifi.proto). OPTIONAL (0) is the proto3 default and is
 * omitted from the wire, which the device decodes as OPTIONAL. */
#define E80211_MFP_REQUIRED	1u

/* Parameters for e80211_req_connect. Optional fields are omitted from the
 * wire when their length is 0; open networks set security_type to
 * E80211_SEC_NONE and leave psk NULL. WPA3-SAE carries sae_password (a
 * passphrase, never a PMK) and mfp instead of psk. timeout_ms bounds the
 * firmware-side connect watchdog; 0 omits it and leaves the firmware
 * supplicant waiting forever on a non-completing connect. */
struct e80211_connect_params {
	u32		iface_index;
	const u8	*ssid;
	size_t		ssid_len;
	u32		security_type;	/* WifiSecurityType */
	const u8	*psk;
	size_t		psk_len;
	const u8	*sae_password;	/* WPA3-SAE passphrase */
	size_t		sae_password_len;
	u32		mfp;		/* WifiMfpOptions; 0 = omit */
	const u8	*bssid;		/* optional directed connect */
	size_t		bssid_len;
	u32		timeout_ms;	/* connect watchdog bound; 0 = omit */
	/* Scan hint: bound the firmware's connect-time scan to the channel
	 * (and band) of the BSS the host supplicant selected, so the
	 * firmware does not have to re-scan every channel before it can
	 * associate (WifiConnectRequest.channel=8 / band=13; 0 = omit =
	 * scan all channels, the pre-hint behaviour). Sourced from the
	 * driver's latest-scan BSSID -> channel cache on an exact BSSID
	 * match; the BSSID itself is never pinned (see .connect). */
	u32		channel;	/* WifiChannelConst; 0 = omit (ANY) */
	u32		band;		/* WifiBand; 0 = omit (ANY) */
};

/* Decoded ConnectResultEvent (WifiEvent.connect_result_event = field 3).
 * present is set when the event arm is found; status defaults to 0
 * (success) because proto3 elides the int32 when it is zero. */
struct e80211_connect_result {
	int	present;
	s32	status;			/* 0 = success, <0 Zephyr errno */
};

/* Decoded DisconnectResultEvent (WifiEvent.disconnect_result_event = 4). */
struct e80211_disconnect_result {
	int	present;
	int	initiated_by_user;	/* local request vs link loss */
	int	reason_code_present;
	u32	reason_code;		/* WLAN reason code, if present */
};

int e80211_req_connect(u8 *buf, size_t cap, size_t *out_len,
		       const struct e80211_connect_params *p);
int e80211_req_disconnect(u8 *buf, size_t cap, size_t *out_len,
			  u32 iface_index);
int e80211_decode_connect_result(const u8 *data, size_t len,
				 struct e80211_connect_result *out);
int e80211_decode_disconnect_result(const u8 *data, size_t len,
				    struct e80211_disconnect_result *out);

/* ---- Power save (M4 settings) --------------------------------------
 * wifi.proto SetPowerSaveConfigRequest -> NET_REQUEST_WIFI_PS. */
#define E80211_PS_MODEM		1u	/* WifiPowerSaveType MODEM (legacy PSPOLL) */

int e80211_req_set_ps_config(u8 *buf, size_t cap, size_t *out_len,
			     u32 iface_index, int enabled, u32 timeout_ms);

/* ---- Regulatory domain (M4 settings) --------------------------------
 * wifi.proto WifiRegDomain / WifiRegChanInfo; request IDs
 * SET_REG_DOMAIN(10) / GET_REG_DOMAIN(11). .options: country_code
 * fixed_length:2, channel_info max_count:64. The firmware fills
 * channel_info from its active regulatory domain: per-channel center
 * frequency (MHz), max power (dBm) and supported / passive_only / dfs
 * flags. */
#define E80211_REG_COUNTRY_LEN	2u
#define E80211_REG_CHANNEL_MAX	64u

struct e80211_reg_chan_info {
	u32	center_freq_mhz;
	u32	max_power_dbm;
	int	supported;
	int	passive_only;
	int	dfs;
};

struct e80211_reg_domain {
	char	country_code[3];	/* NUL-terminated alpha-2 */
	int	force_update;
	u32	n_channels;		/* clamped to E80211_REG_CHANNEL_MAX */
	struct e80211_reg_chan_info channels[E80211_REG_CHANNEL_MAX];
};

int e80211_req_get_reg_domain(u8 *buf, size_t cap, size_t *out_len,
			      u32 iface_index);
int e80211_req_set_reg_domain(u8 *buf, size_t cap, size_t *out_len,
			      u32 iface_index,
			      const u8 alpha2[E80211_REG_COUNTRY_LEN],
			      int force);
int e80211_decode_reg_domain(const u8 *data, size_t len,
			     struct e80211_reg_domain *out);

/* ---- Interface status (M4 join readback) ----------------------------
 * wifi.proto GetInterfaceStatusRequest -> NET_REQUEST_WIFI_IFACE_STATUS
 * (id 12). The ConnectResultEvent carries only a status; the associated
 * BSSID is read back with this request so the driver can complete the
 * cfg80211 connect with a BSS the scan cache actually holds. */
struct e80211_iface_status {
	u32	state;		/* WifiInterfaceState (7 = CONNECTED) */
	int	bssid_present;
	u8	bssid[6];
	u32	channel;
	u32	band;		/* WifiBand (1 = 2.4 GHz, 2 = 5 GHz) */
	int	rssi_present;
	s32	rssi;
};

int e80211_req_get_iface_status(u8 *buf, size_t cap, size_t *out_len,
				u32 iface_index);
int e80211_decode_iface_status(const u8 *data, size_t len,
			       struct e80211_iface_status *out);
#endif /* E80211_PROTO_H */
// SPDX-License-Identifier: GPL-2.0
/*
 * cfg80211 station interface for the embedded80211 radio co-processor (M3).
 * See e80211_cfg80211.h. Firmware owns scan/assoc/crypto; this ferries the
 * wildcard SCAN request and turns the batched scan_done notification into
 * cfg80211 BSS entries (minimal — no beacon/RSN IEs exist in the schema).
 */
#include <net/cfg80211.h>
#include <net/regulatory.h>
#include <linux/nl80211.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/if_ether.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/ctype.h>
#include <linux/overflow.h>

#include "e80211_cfg80211.h"
#include "e80211_bus.h"
#include "e80211_proto.h"
#include "e80211_link.h"
#include "e80211_pb.h"

#define E80211_SCAN_TIMEOUT_MS	20000U

/* Firmware-side connect bound: WifiConnectRequest.timeout_ms. Leaving it
 * 0 makes the firmware supplicant poll a non-completing connect forever
 * (no ConnectResultEvent ever, and every host retry then dies on the
 * connect_pending guard below); the Zephyr reference host bounds it the
 * same way (host_wifi.c). 30 s covers the connect-time scan plus the SAE
 * exchange and 4-way on real hardware. */
#define E80211_CONNECT_TIMEOUT_MS	30000U
/* Driver-side backstop for a lost ConnectResultEvent (dropped
 * notification, firmware hang): must exceed the firmware watchdog plus
 * event delivery, or a slow-but-alive connect gets failed twice. */
#define E80211_CONNECT_WATCHDOG_MS	45000U

#define E80211_N_CH_2G		14
#define E80211_N_CH_5G		24

/* 5 GHz channel numbers (UNII-1/2/2e/3), filled into e80211_chans_5g. */
static const u32 e80211_ch5_nums[E80211_N_CH_5G] = {
	36, 40, 44, 48, 52, 56, 60, 64,
	100, 104, 108, 112, 116, 120, 124, 128,
	132, 136, 140, 144, 149, 153, 157, 165
};

static struct ieee80211_channel e80211_chans_2g[E80211_N_CH_2G];
static struct ieee80211_channel e80211_chans_5g[E80211_N_CH_5G];
/* 2.4 GHz legacy rates: CCK (802.11b) 1/2/5.5/11 + OFDM (802.11g) 6-54
 * Mbit/s. bitrate unit = 100 Kbps. cfg80211 set_mandatory_flags_band()
 * counts down from want=7 across the CCK (10/20/55/110) and OFDM 60/120/240
 * mandatory rates, so this full set lands on want=0 (no WARN). */
static struct ieee80211_rate e80211_rates_2g[] = {
	{ .bitrate = 10,  .hw_value = 0 },	/* 1.0 Mbit/s CCK */
	{ .bitrate = 20,  .hw_value = 1 },	/* 2.0 Mbit/s CCK */
	{ .bitrate = 55,  .hw_value = 2 },	/* 5.5 Mbit/s CCK */
	{ .bitrate = 110, .hw_value = 3 },	/* 11.0 Mbit/s CCK */
	{ .bitrate = 60,  .hw_value = 4 },	/* 6.0 Mbit/s OFDM */
	{ .bitrate = 90,  .hw_value = 5 },	/* 9.0 Mbit/s OFDM */
	{ .bitrate = 120, .hw_value = 6 },	/* 12.0 Mbit/s OFDM */
	{ .bitrate = 180, .hw_value = 7 },	/* 18.0 Mbit/s OFDM */
	{ .bitrate = 240, .hw_value = 8 },	/* 24.0 Mbit/s OFDM */
	{ .bitrate = 360, .hw_value = 9 },	/* 36.0 Mbit/s OFDM */
	{ .bitrate = 480, .hw_value = 10 },	/* 48.0 Mbit/s OFDM */
	{ .bitrate = 540, .hw_value = 11 },	/* 54.0 Mbit/s OFDM */
};

/* 5 GHz legacy OFDM (802.11a) rates 6-54 Mbit/s; 60/120/240 satisfy the
 * mandatory-A set (want -> 0). */
static struct ieee80211_rate e80211_rates_5g[] = {
	{ .bitrate = 60,  .hw_value = 0 },	/* 6.0 Mbit/s */
	{ .bitrate = 90,  .hw_value = 1 },	/* 9.0 Mbit/s */
	{ .bitrate = 120, .hw_value = 2 },	/* 12.0 Mbit/s */
	{ .bitrate = 180, .hw_value = 3 },	/* 18.0 Mbit/s */
	{ .bitrate = 240, .hw_value = 4 },	/* 24.0 Mbit/s */
	{ .bitrate = 360, .hw_value = 5 },	/* 36.0 Mbit/s */
	{ .bitrate = 480, .hw_value = 6 },	/* 48.0 Mbit/s */
	{ .bitrate = 540, .hw_value = 7 },	/* 54.0 Mbit/s */
};

static struct ieee80211_supported_band e80211_band_2g = {
	.band		= NL80211_BAND_2GHZ,
	.channels	= e80211_chans_2g,
	.n_channels	= E80211_N_CH_2G,
	.bitrates	= e80211_rates_2g,
	.n_bitrates	= ARRAY_SIZE(e80211_rates_2g),
};

static struct ieee80211_supported_band e80211_band_5g = {
	.band		= NL80211_BAND_5GHZ,
	.channels	= e80211_chans_5g,
	.n_channels	= E80211_N_CH_5G,
	.bitrates	= e80211_rates_5g,
	.n_bitrates	= ARRAY_SIZE(e80211_rates_5g),
};

/* netdev private area: the embedded wireless_dev (cfg80211 owns the rest). */
struct e80211_vif {
	struct wireless_dev	wdev;
	struct e80211_cfg80211	*cfg;
};

/* Latest-scan BSSID -> (channel, band) map entry: the firmware's own
 * channel/band numbers for a BSS, echoed back on connect as a scan hint
 * (WifiConnectRequest.channel/band) so the firmware can bound its
 * connect-time scan to one channel instead of re-scanning everything. */
struct e80211_chan_entry {
	u8	bssid[6];
	u32	channel;	/* WifiChannelConst as reported by firmware */
	u32	band;	/* WifiBand as reported by firmware */
};

/* wiphy private area: the driver context + scan state. */
struct e80211_cfg80211 {
	struct e80211_bus	*bus;
	u32			peer_ifindex;
	struct wiphy		*wiphy;
	struct net_device	*ndev;
	struct mutex		lock;
	/* Scan state (guarded by lock). */
	struct cfg80211_scan_request *scan_req;
	bool			scan_pending;
	bool			scan_done_called;
	struct delayed_work	scan_timeout;
	/* Latest completed scan's BSS locations, replaced wholesale on
	 * every scan; consulted by .connect for the scan hint. */
	struct e80211_chan_entry	scan_chan[E80211_SCAN_MAX];
	u8			scan_chan_n;
	/* Connect state (guarded by lock). */
	bool			connect_pending;
	bool			connect_secured;	/* secured connect: 4-way offloaded */
	u8			connect_bssid[6];
	u8			connect_ssid[E80211_SCAN_SSID_MAX];
	size_t			connect_ssid_len;
	u32			connect_sec;	/* E80211_SEC_* of the pending connect */
	s32			connect_status;	/* latest ConnectResultEvent status */
	struct work_struct	connect_worker;	/* BSSID readback + completion */
	struct delayed_work	connect_timeout;	/* lost-result backstop */
	bool			link_connected;	/* success connect_result reported */
	/* Regulatory readback (M4 settings, ADR 0005 D12). regd is the
	 * driver-owned original handed to wiphy_apply_custom_regulatory
	 * (cfg80211 keeps its own copy); freed at unregister. */
	struct ieee80211_regdomain *regd;
	char reg_country[3];		/* firmware's current alpha-2 */
	/* Data-path TX: bounded queue drained by tx_worker (bus_send sleeps). */
	struct sk_buff_head	tx_queue;
	struct work_struct	tx_worker;
};

static void e80211_fill_channels(void)
{
	static bool done;
	int i;

	if (done)
		return;
	for (i = 0; i < E80211_N_CH_2G; i++) {
		e80211_chans_2g[i].band = NL80211_BAND_2GHZ;
		/* ch 1..13 = 2412 + 5*(n-1); ch 14 = 2484. */
		e80211_chans_2g[i].center_freq =
			(i == 13) ? 2484u : (2412u + 5u * i);
		e80211_chans_2g[i].max_antenna_gain = 0;
		e80211_chans_2g[i].max_power = 20;
	}
	for (i = 0; i < E80211_N_CH_5G; i++) {
		e80211_chans_5g[i].band = NL80211_BAND_5GHZ;
		e80211_chans_5g[i].center_freq =
			5000u + 5u * e80211_ch5_nums[i];
		e80211_chans_5g[i].max_antenna_gain = 0;
		e80211_chans_5g[i].max_power = 20;
	}
	done = true;
}

/* WifiBand + channel number -> MHz. 0 if not resolvable. */
static u32 e80211_scan_freq(u32 band, u32 channel)
{
	switch (band) {
	case 1:				/* WIFI_BAND_2_4_GHZ */
		if (channel >= 1 && channel <= 13)
			return 2407u + 5u * channel;
		if (channel == 14)
			return 2484u;
		return 0;
	case 2:				/* WIFI_BAND_5_GHZ */
		if (channel >= 7 && channel <= 200)
			return 5000u + 5u * channel;
		return 0;
	default:
		return 0;
	}
}

/* Fabricate the SSID + RSN element pair and capability word for a BSS
 * entry from a security summary. The firmware carries no raw beacon IEs,
 * so the RSN element is synthesized: without it wpa_supplicant sees the
 * BSS as open and a secured network never matches (the join stalls in
 * SCANNING), and cfg80211 cannot resolve a secured BSS in its
 * connect-result lookup. Cipher detail is assumed CCMP (ADR 0014); PSK
 * uses the PSK AKM, SAE (including the connect-side SAE_AUTO) the SAE
 * AKM with MFP capable. Returns the element-pair length; *caps gets
 * ESS, plus PRIVACY when secured. ie must hold at least
 * 2 + E80211_SCAN_SSID_MAX + 22 bytes.
 */
static size_t e80211_bss_ies(u32 security, const u8 *ssid, size_t ssid_len,
			     u8 *ie, size_t ie_cap, u16 *caps)
{
	size_t ielen = 0;
	u16 c = (u16) BIT(0);	/* ESS */

	/* Prefix a SSID element (tag 0) so the BSS entry is identifiable;
	 * the firmware supplies the SSID. */
	if (ssid && ssid_len <= E80211_SCAN_SSID_MAX &&
	    2 + ssid_len <= ie_cap) {
		ie[0] = 0;	/* WLAN_EID_SSID */
		ie[1] = (u8) ssid_len;
		memcpy(&ie[2], ssid, ssid_len);
		ielen = 2 + ssid_len;
	}
	if (security == E80211_SEC_PSK) {
		static const u8 rsn[] = {
			48, 20,			/* WLAN_EID_RSN, len */
			0x01, 0x00,			/* version 1 */
			0x00, 0x0F, 0xAC, 0x04,	/* group: CCMP */
			0x01, 0x00,			/* one pairwise */
			0x00, 0x0F, 0xAC, 0x04,	/* pairwise: CCMP */
			0x01, 0x00,			/* one AKM */
			0x00, 0x0F, 0xAC, 0x02,	/* AKM: PSK */
			0x00, 0x00,			/* MFP not capable */
		};

		if (ielen + sizeof(rsn) <= ie_cap) {
			memcpy(&ie[ielen], rsn, sizeof(rsn));
			ielen += sizeof(rsn);
		}
		/* A hostapd-style secured BSS also sets the privacy
		 * capability bit; wpa_supplicant's selection skips a
		 * secured network on an "open" BSS ("skip - privacy
		 * mismatch"). */
		c |= WLAN_CAPABILITY_PRIVACY;
	} else if (security == E80211_SEC_SAE ||
		   security == E80211_SEC_SAE_AUTO) {
		/* WPA3-SAE, including transitional WPA2/WPA3 BSSes the
		 * firmware classifies as SAE: same CCMP assumption, the
		 * SAE AKM (00-50-f2:0:8) and MFP capable. */
		static const u8 rsn_sae[] = {
			48, 20,			/* WLAN_EID_RSN, len */
			0x01, 0x00,			/* version 1 */
			0x00, 0x0F, 0xAC, 0x04,	/* group: CCMP */
			0x01, 0x00,			/* one pairwise */
			0x00, 0x0F, 0xAC, 0x04,	/* pairwise: CCMP */
			0x01, 0x00,			/* one AKM */
			0x00, 0x0F, 0xAC, 0x08,	/* AKM: SAE */
			0x80, 0x00,			/* caps: MFPC */
		};

		if (ielen + sizeof(rsn_sae) <= ie_cap) {
			memcpy(&ie[ielen], rsn_sae, sizeof(rsn_sae));
			ielen += sizeof(rsn_sae);
		}
		c |= WLAN_CAPABILITY_PRIVACY;
	}
	*caps = c;
	return ielen;
}

/* ---- Scan completion (exactly-once) ---- */

static void e80211_scan_complete(struct e80211_cfg80211 *cfg, bool aborted,
				 const struct e80211_scan_done *sd)
{
	struct cfg80211_scan_info info = { .aborted = aborted };
	struct cfg80211_scan_request *req;
	int i;

	mutex_lock(&cfg->lock);
	if (cfg->scan_done_called) {
		mutex_unlock(&cfg->lock);
		return;
	}
	cfg->scan_done_called = true;
	cfg->scan_pending = false;
	req = cfg->scan_req;
	cfg->scan_req = NULL;
	mutex_unlock(&cfg->lock);

	if (!req)
		return;

	if (!aborted && sd) {
		for (i = 0; i < sd->n_results; i++) {
			const struct e80211_scan_result *r = &sd->results[i];
			u32 freq = e80211_scan_freq(r->band, r->channel);
			struct ieee80211_channel *chan;
			u8 ie[2 + E80211_SCAN_SSID_MAX + 22];
			size_t ielen;
			u16 caps;

			if (!freq || r->bssid_len != 6)
				continue;
			chan = ieee80211_get_channel(cfg->wiphy, freq);
			if (!chan)
				continue;	/* channel not in our tables */
			ielen = e80211_bss_ies(r->security, r->ssid,
					       r->ssid_len, ie,
					       sizeof(ie), &caps);
			/* Capability bit 0 (ESS): userspace skips a scan BSS
			 * without it ("not ESS"); report infrastructure.
			 */
			if (IS_ERR(cfg80211_inform_bss(cfg->wiphy, chan,
					CFG80211_BSS_FTYPE_UNKNOWN, r->bssid,
					0, caps, 0, ie, ielen, r->rssi,
					GFP_KERNEL)))
				pr_warn_ratelimited("e80211: inform_bss failed\n");
		}

		/* Refresh the connect scan-hint cache with this scan's BSS
		 * locations. Raw firmware values, stored for every result
		 * with a valid BSSID (whether or not the BSS itself was
		 * informed above); .connect only uses an entry on an exact
		 * BSSID match, so partial/filtered scans stay safe. */
		mutex_lock(&cfg->lock);
		cfg->scan_chan_n = 0;
		for (i = 0; i < sd->n_results; i++) {
			const struct e80211_scan_result *r = &sd->results[i];
			struct e80211_chan_entry *e;

			if (r->bssid_len != 6)
				continue;
			if (cfg->scan_chan_n >= E80211_SCAN_MAX)
				break;
			e = &cfg->scan_chan[cfg->scan_chan_n++];
			memcpy(e->bssid, r->bssid, 6);
			e->channel = r->channel;
			e->band = r->band;
		}
		mutex_unlock(&cfg->lock);
	}
	cfg80211_scan_done(req, &info);
}

static void e80211_scan_timeout_fn(struct work_struct *work)
{
	struct e80211_cfg80211 *cfg = container_of(work,
				struct e80211_cfg80211, scan_timeout.work);

	e80211_scan_complete(cfg, true, NULL);
}

/* Connect backstop (E80211_CONNECT_WATCHDOG_MS): the firmware owns the
 * real bound (WifiConnectRequest.timeout_ms); this fires only when the
 * ConnectResultEvent never arrives at all, so connect_pending cannot
 * wedge the interface until module reload. Completes through the same
 * worker path as a real event: status -ETIMEDOUT -> wstatus 1 (fail).
 * A late real event after this is dropped by the worker's pending check
 * (exactly-once completion, same as the scan path). */
static void e80211_connect_timeout_fn(struct work_struct *work)
{
	struct e80211_cfg80211 *cfg = container_of(work,
				struct e80211_cfg80211, connect_timeout.work);
	bool fire;

	mutex_lock(&cfg->lock);
	fire = cfg->connect_pending;
	if (fire) {
		cfg->connect_status = -ETIMEDOUT;
		pr_warn("e80211: connect watchdog: no result event in %u ms; failing connect\n",
			E80211_CONNECT_WATCHDOG_MS);
	}
	mutex_unlock(&cfg->lock);
	if (fire)
		schedule_work(&cfg->connect_worker);
}

/* Defined below with the other response filters. */
static int e80211_req_id_filter(const u8 *payload, size_t len, void *user);

/* Read back the BSS the firmware actually joined and re-inform cfg80211 of
 * it. The firmware re-scans at connect time and may select a different BSS
 * than the host requested; GET_IFACE_STATUS reports the one it joined.
 * Re-informing it (fresh timestamp, ESS capability, exact BSSID + SSID)
 * keeps it resolvable after the scan cache expires. The query blocks on the
 * firmware's wpa_supplicant, which is busy finishing the connect, so this
 * must stay off the path that reports the connect result. */
static void e80211_readback_reinform_joined_bss(struct e80211_cfg80211 *cfg,
						u8 *bssid, u32 sec,
						const u8 *ssid, size_t ssid_len)
{
	struct e80211_iface_status st = {0};
	struct e80211_wifi_response wr;
	u8 req[16], resp[192];
	size_t req_len, resp_len;
	int rc;

	resp_len = sizeof(resp);
	rc = e80211_req_get_iface_status(req, sizeof(req), &req_len,
					 cfg->peer_ifindex);
	if (rc == 0)
		rc = e80211_bus_request(cfg->bus, E80211_WIFI_MGMT,
					req, req_len, resp, &resp_len,
					2000, e80211_req_id_filter,
					(void *)(uintptr_t)
					E80211_REQ_GET_IFACE_STATUS);
	if (rc != 0 ||
	    e80211_decode_wifi_response(resp, resp_len, &wr) != 0 ||
	    !wr.iface_status_payload ||
	    e80211_decode_iface_status(wr.iface_status_payload,
				       wr.iface_status_payload_len,
				       &st) != 0 ||
	    !st.bssid_present) {
		pr_warn("e80211: iface-status BSSID readback failed; completing with the request BSSID\n");
		return;
	}
	memcpy(bssid, st.bssid, 6);

	/* The lookup ignores the channel (it passes NULL), so the channel
	 * only affects entry accuracy: resolve it from the readback,
	 * treating a value >= 1000 as a frequency and falling back to the
	 * other band if the band field is unusable. */
	{
		u32 freq = e80211_scan_freq(st.band, st.channel);
		struct ieee80211_channel *chan;
		struct cfg80211_bss *probe;
		u8 ie[2 + E80211_SCAN_SSID_MAX + 22];
		size_t ielen;
		u16 caps;

		if (!freq && st.channel >= 1000)
			freq = st.channel;	/* already a frequency */
		if (!freq) {
			freq = e80211_scan_freq(1, st.channel);
			if (!freq)
				freq = e80211_scan_freq(2, st.channel);
		}
		chan = freq ? ieee80211_get_channel(cfg->wiphy, freq) : NULL;
		if (!chan) {
			pr_warn("e80211: joined-BSS channel unresolved (ch=%u band=%u)\n",
				st.channel, st.band);
		} else {
			ielen = e80211_bss_ies(sec, ssid, ssid_len, ie,
					       sizeof(ie), &caps);
			/* cfg80211_inform_bss returns NULL on failure,
			 * never ERR_PTR.
			 */
			probe = cfg80211_inform_bss(cfg->wiphy, chan,
					CFG80211_BSS_FTYPE_UNKNOWN, bssid, 0,
					caps, 0, ie, ielen,
					st.rssi_present ? st.rssi : 0,
					GFP_KERNEL);
			if (IS_ERR_OR_NULL(probe))
				pr_warn("e80211: joined-BSS inform_bss failed (%px)\n",
					probe);
			pr_info("e80211: re-informed joined BSS %pM ch=%u band=%u freq=%u\n",
				bssid, st.channel, st.band, freq);
		}
	}
}

/* Complete a pending connect. ConnectResultEvent.status is a Zephyr errno;
 * cfg80211 wants a WLAN status code (0 = success, else unspecified failure).
 * The event carries no BSSID. The host already scanned the target network,
 * so the requested BSSID resolves in cfg80211's scan cache; reporting the
 * result immediately keeps cfg80211_connect_result inside the host
 * supplicant's auth timeout (the firmware re-scans and can take ~10 s to
 * associate). The BSS the firmware actually joined is read back and
 * re-informed afterwards, so the slow readback never delays the result. A
 * request carrying no BSSID has nothing to look up, so it reads back first.
 * This runs in a worker because the query's response is delivered by the
 * same bus RX worker that dispatched the event. */
static void e80211_connect_worker(struct work_struct *work)
{
	struct e80211_cfg80211 *cfg = container_of(work,
				struct e80211_cfg80211, connect_worker);
	u8 bssid[6], ssid[E80211_SCAN_SSID_MAX];
	size_t ssid_len;
	u16 wstatus;
	u32 sec;
	bool pending;
	bool secured;
	bool zero_bssid;

	mutex_lock(&cfg->lock);
	pending = cfg->connect_pending;
	wstatus = cfg->connect_status ? 1 : 0;
	secured = cfg->connect_secured;
	sec = cfg->connect_sec;
	ssid_len = cfg->connect_ssid_len;
	memcpy(ssid, cfg->connect_ssid, ssid_len);
	memcpy(bssid, cfg->connect_bssid, 6);
	cfg->connect_pending = false;
	mutex_unlock(&cfg->lock);
	if (!pending)
		return;

	/* Drop the backstop: it belongs to the connect just completed, and
	 * firing it later would fail whatever connect is pending by then. */
	cancel_delayed_work_sync(&cfg->connect_timeout);

	/* A request with no BSSID gives the deferred lookup nothing to
	 * match, so read the joined BSS back before reporting the result.
	 * With a requested BSSID the result goes out immediately (the host's
	 * scan cache holds it) and the readback is deferred to after the
	 * authorization below. */
	zero_bssid = is_zero_ether_addr(bssid);
	if (wstatus == 0 && zero_bssid)
		e80211_readback_reinform_joined_bss(cfg, bssid, sec, ssid,
						    ssid_len);

	if (wstatus == 0) {
		mutex_lock(&cfg->lock);
		cfg->link_connected = true;
		mutex_unlock(&cfg->lock);
	}
	pr_info("e80211: connect result: wstatus=%u\n", wstatus);
	cfg80211_connect_result(cfg->ndev, bssid, NULL, 0, NULL, 0, wstatus,
				GFP_KERNEL);
	if (wstatus != 0)
		return;
	netif_carrier_on(cfg->ndev);
	/* Secured connects run the 4-way handshake in firmware (SAE or PSK
	 * offload). wpa_supplicant >= 2.11 (commit 416386060, "Mark
	 * authorization completed on driver indication during 4-way HS
	 * offload") waits for NL80211_CMD_PORT_AUTHORIZED before reporting
	 * COMPLETED; without it the connect stalls in ASSOCIATED and the
	 * auth timeout tears it down. Report it after connect_result so
	 * EVENT_ASSOC precedes EVENT_PORT_AUTHORIZED -- the ordering
	 * brcmfmac uses for its offloaded profiles. Open connects complete
	 * from EVENT_ASSOC alone and need no such report.
	 */
	if (secured)
		cfg80211_port_authorized(cfg->ndev, bssid, NULL, 0, GFP_KERNEL);

	/* Read back + re-inform the BSS the firmware actually joined. Done
	 * after the result and authorization so the readback -- which blocks
	 * on the firmware's wpa_supplicant while it finishes the connect --
	 * cannot delay them. Skipped when the pre-result readback already
	 * ran (no requested BSSID). */
	if (!zero_bssid)
		e80211_readback_reinform_joined_bss(cfg, bssid, sec, ssid,
						    ssid_len);
}

/* WIFI_MGMT port handler: async WifiEvent notifications (scan_done). */
static void e80211_mgmt_event(const u8 *payload, size_t len, void *user)
{
	struct e80211_cfg80211 *cfg = user;
	struct e80211_scan_done *sd;
	struct e80211_connect_result cr;
	struct e80211_disconnect_result dr;

	/* Connect result: record the status and let the worker complete the
	 * association -- it reads the BSSID back (see connect_worker). */
	if (e80211_decode_connect_result(payload, len, &cr) == 0 &&
	    cr.present) {
		mutex_lock(&cfg->lock);
		pr_info("e80211: ConnectResultEvent: status=%d pending=%d\n",
			cr.status, cfg->connect_pending);
		if (cfg->connect_pending)
			cfg->connect_status = cr.status;
		mutex_unlock(&cfg->lock);
		schedule_work(&cfg->connect_worker);
		return;
	}
	/* Disconnect result (local request or link loss). Only forward when
	 * a connect was actually reported: the firmware tears down a stale
	 * association when a new connect arrives, and forwarding that event
	 * would clear cfg80211's in-progress connect state (u.client.ssid_len
	 * via __cfg80211_disconnected) and break the BSS lookup inside
	 * __cfg80211_connect_result (bss_not_found WARN + no wdev->connected).
	 */
	if (e80211_decode_disconnect_result(payload, len, &dr) == 0 &&
	    dr.present) {
		u16 reason = dr.reason_code_present ? (u16)dr.reason_code : 3;
		bool forward;

		mutex_lock(&cfg->lock);
		forward = cfg->link_connected;
		cfg->link_connected = false;
		mutex_unlock(&cfg->lock);
		if (!forward) {
			pr_debug("e80211: disconnect event ignored (no reported link)\n");
			return;
		}
		netif_carrier_off(cfg->ndev);
		cfg80211_disconnected(cfg->ndev, reason, NULL, 0,
				      dr.initiated_by_user, GFP_KERNEL);
		return;
	}

	/* Heap-allocate: scan_done holds the result array (avoids a ~2 KiB
	 * stack frame in the RX workqueue). */
	sd = kzalloc(sizeof(*sd), GFP_KERNEL);
	if (!sd)
		return;
	if (e80211_decode_scan_done(payload, len, sd) == 0 &&
	    sd->status_present) {
		cancel_delayed_work_sync(&cfg->scan_timeout);
		e80211_scan_complete(cfg, false, sd);
	} else {
		pr_info_ratelimited("e80211: mgmt event unhandled (len=%zu)\n",
				    len);
	}
	kfree(sd);
}

/* ---- cfg80211 ops ---- */

/* Only accept the WifiMgmtResponse that echoes request_id == SCAN; a
 * WifiEvent notification (iface_index in field 1) is not the response and is
 * dispatched to the port handler instead. */
static int e80211_scan_response_filter(const u8 *payload, size_t len,
				       void *user)
{
	struct pb_reader r;
	u32 field, wire;
	u64 vv;

	(void)user;
	pb_rinit(&r, payload, len);
	if (pb_rtag(&r, &field, &wire))
		return 0;
	if (field != 1 || wire != 0 || pb_rvarint(&r, &vv))
		return 0;
	return vv == E80211_REQ_SCAN;
}

/* Match a WifiMgmtResponse echoing request_id == (uintptr_t)user; used for
 * the CONNECT/DISCONNECT roundtrips (scan uses its dedicated filter). */
static int e80211_req_id_filter(const u8 *payload, size_t len, void *user)
{
	struct pb_reader r;
	u32 field, wire;
	u64 vv;
	u64 want = (u64)(uintptr_t)user;

	pb_rinit(&r, payload, len);
	if (pb_rtag(&r, &field, &wire))
		return 0;
	if (field != 1 || wire != 0 || pb_rvarint(&r, &vv))
		return 0;
	return vv == want;
}

static int e80211_cfg80211_scan(struct wiphy *wiphy,
				struct cfg80211_scan_request *request)
{
	struct e80211_cfg80211 *cfg = wiphy_priv(wiphy);
	u8 req[32], resp[64];
	size_t req_len, resp_len;
	int rc;

	mutex_lock(&cfg->lock);
	if (cfg->scan_pending) {
		mutex_unlock(&cfg->lock);
		return -EBUSY;
	}
	cfg->scan_req = request;
	cfg->scan_pending = true;
	cfg->scan_done_called = false;
	mutex_unlock(&cfg->lock);

	/* Wildcard: WifiScanRequest{iface_index}, params absent. */
	if (e80211_req_scan(req, sizeof(req), &req_len, cfg->peer_ifindex) != 0) {
		rc = -EIO;
		goto err;
	}

	resp_len = sizeof(resp);
	rc = e80211_bus_request(cfg->bus, E80211_WIFI_MGMT, req, req_len,
				resp, &resp_len, 5000,
				e80211_scan_response_filter, NULL);
	if (rc != 0)
		goto err;

	/* Accepted: cfg80211 owns completion via the scan_done event or the
	 * timeout. */
	schedule_delayed_work(&cfg->scan_timeout,
			      msecs_to_jiffies(E80211_SCAN_TIMEOUT_MS));
	return 0;

err:
	/* On an error return cfg80211 keeps ownership of the request and
	 * frees it, so we must NOT call cfg80211_scan_done here; just drop
	 * our scan state. */
	mutex_lock(&cfg->lock);
	cfg->scan_pending = false;
	cfg->scan_req = NULL;
	mutex_unlock(&cfg->lock);
	return rc;
}

/* 32-byte PMK -> 64 lowercase hex chars, the precomputed-PMK convention the
 * firmware-side wpa_supplicant recognizes. `out` is 65 bytes; the NUL is
 * for local safety only -- the wire psk_len stays 64 (MAX_PSK_LEN_CB). */
static void e80211_pmk_to_hex(const u8 *pmk, char *out)
{
	static const char digits[] = "0123456789abcdef";
	int i;

	for (i = 0; i < 32; i++) {
		out[i * 2] = digits[pmk[i] >> 4];
		out[i * 2 + 1] = digits[pmk[i] & 0xf];
	}
	out[64] = '\0';
}

/* cfg80211 .connect: send WifiConnectRequest (CONNECT). The status response
 * acks initiation; ConnectResultEvent (via the WIFI_MGMT handler) completes
 * the association. Open networks carry no credential; WPA2-PSK rides the
 * 4-way-handshake offload (ADR 0014 option A): the host supplicant derives
 * the PMK and hands it over in crypto.psk, which we hex-encode into
 * WifiConnectRequest.psk -- the firmware-side wpa_supplicant consumes a
 * 64-hex-char psk as a precomputed PMK and runs the handshake itself.
 * WPA3-SAE rides SAE authentication offload: the supplicant's passphrase
 * arrives in crypto.sae_pwd and goes out as WifiConnectRequest.sae_password,
 * and the firmware-side wpa_supplicant runs SAE. EAP stays -EOPNOTSUPP. */
static int e80211_cfg80211_connect(struct wiphy *wiphy,
				   struct net_device *dev,
				   struct cfg80211_connect_params *sme)
{
	struct e80211_cfg80211 *cfg = wiphy_priv(wiphy);
	struct e80211_connect_params p;
	u8 req[256], resp[64];
	char pmk_hex[65];
	size_t req_len, resp_len;
	bool hint = false;
	int rc;

	(void)dev;
	pr_info("e80211: .connect: privacy=%d pmk=%d sae=%u mfp=%d wpa=0x%08x akms=%d\n",
		(int)sme->privacy, sme->crypto.psk ? 32 : 0,
		sme->crypto.sae_pwd_len, (int)sme->mfp,
		sme->crypto.wpa_versions, sme->crypto.n_akm_suites);
	memset(&p, 0, sizeof(p));
	p.iface_index = cfg->peer_ifindex;
	p.ssid = sme->ssid;
	p.ssid_len = sme->ssid_len;
	/* Bound the firmware-side connect watchdog (see
	 * E80211_CONNECT_TIMEOUT_MS): without it a connect that never
	 * completes leaves the firmware supplicant polling forever and no
	 * ConnectResultEvent ever reaches us. */
	p.timeout_ms = E80211_CONNECT_TIMEOUT_MS;
	if (sme->privacy) {
		if (sme->crypto.sae_pwd && sme->crypto.sae_pwd_len) {
			/* WPA3-SAE: crypto.sae_pwd is the passphrase the
			 * host supplicant hands over because the wiphy
			 * advertises NL80211_EXT_FEATURE_SAE_OFFLOAD; the
			 * firmware-side wpa_supplicant runs SAE and the
			 * 4-way itself (ADR 0006). Never log the
			 * passphrase -- metadata only. */
			if (sme->crypto.sae_pwd_len > E80211_SAE_PWD_MAX) {
				pr_warn("e80211: SAE password too long (%u)\n",
					sme->crypto.sae_pwd_len);
				return -EINVAL;
			}
			p.security_type = E80211_SEC_SAE_AUTO;
			p.sae_password = sme->crypto.sae_pwd;
			p.sae_password_len = sme->crypto.sae_pwd_len;
			p.mfp = E80211_MFP_REQUIRED;
			pr_info("e80211: WPA3-SAE connect: pwd=%u mfp=%d akms=%d, password offloaded\n",
				sme->crypto.sae_pwd_len, (int)sme->mfp,
				sme->crypto.n_akm_suites);
		} else if (sme->crypto.psk) {
			/* WPA2-PSK via 4-way offload: crypto.psk is the
			 * 32-byte PMK the host supplicant derived (the
			 * wiphy advertises NL80211_EXT_FEATURE_4WAY_HANDSHAKE_STA_PSK).
			 * Never log key material -- metadata only. */
			e80211_pmk_to_hex(sme->crypto.psk, pmk_hex);
			p.security_type = E80211_SEC_PSK;
			p.psk = (const u8 *)pmk_hex;
			p.psk_len = 64;
			pr_info("e80211: WPA2-PSK connect: mfp=%d wpa=0x%08x akms=%d, PMK offloaded\n",
				(int)sme->mfp, sme->crypto.wpa_versions,
				sme->crypto.n_akm_suites);
		} else {
			return -EOPNOTSUPP;	/* EAP: no credential path */
		}
	} else {
		p.security_type = E80211_SEC_NONE;
	}
	/* Deliberately do NOT forward sme->bssid. The firmware runs its own
	 * wpa_supplicant that re-scans at connect time and selects the best
	 * BSS for the SSID. The host's BSSID comes from its (possibly cached)
	 * scan and need not match the firmware's fresh one; pinning it
	 * (WifiConnectRequest.bssid -> supp_api "set_network bssid" ->
	 * bssid_set) makes the firmware reject every BSS with "BSSID
	 * mismatch" -> "No suitable network found" (status AP_NOT_FOUND).
	 * Leaving field 9 out decodes to all-zeros, which the stack treats as
	 * "any BSSID" (wifi_mgmt_proxy.c). The BSS actually joined is read
	 * back via GET_IFACE_STATUS in the connect worker.
	 *
	 * The scan hint (WifiConnectRequest.channel/band, filled from the
	 * latest-scan cache below) is the sanctioned way to cut the
	 * firmware's connect latency: it bounds the firmware's re-scan to
	 * the selected BSS's channel while keeping the "any BSSID on that
	 * channel" selection semantics that made joins reliable on
	 * multi-BSS networks. */

	mutex_lock(&cfg->lock);
	if (cfg->connect_pending) {
		mutex_unlock(&cfg->lock);
		return -EBUSY;
	}
	cfg->connect_pending = true;
	cfg->connect_secured = sme->privacy;
	cfg->connect_sec = p.security_type;
	/* Remember the target SSID + security for the joined-BSS
	 * re-inform in the connect worker (see e80211_connect_worker). */
	if (sme->ssid_len <= E80211_SCAN_SSID_MAX) {
		memcpy(cfg->connect_ssid, sme->ssid, sme->ssid_len);
		cfg->connect_ssid_len = sme->ssid_len;
	} else {
		cfg->connect_ssid_len = 0;
	}
	if (sme->bssid)
		memcpy(cfg->connect_bssid, sme->bssid, 6);
	else
		memset(cfg->connect_bssid, 0, sizeof(cfg->connect_bssid));
	/* Scan hint: bound the firmware's connect-time scan to the channel
	 * (and band) of the BSS the host supplicant selected. Without it
	 * the firmware re-scans every channel before it can associate
	 * (~10 s), which straddles the host supplicant's hardcoded 10 s
	 * ap_scan=1 authentication timeout and makes connects flaky (see
	 * docs/troubleshooting/nrf70-wpa3-infra-connect-latency.md).
	 * Exact-BSSID match against the latest scan only; a miss leaves
	 * channel=ANY (the pre-hint behaviour). The BSSID itself is never
	 * pinned -- see the comment above. */
	if (sme->bssid) {
		int ci;

		for (ci = 0; ci < cfg->scan_chan_n; ci++) {
			const struct e80211_chan_entry *e =
				&cfg->scan_chan[ci];

			if (!memcmp(e->bssid, sme->bssid, 6)) {
				p.channel = e->channel;
				p.band = e->band;
				hint = true;
				break;
			}
		}
	}
	mutex_unlock(&cfg->lock);
	if (hint)
		pr_info("e80211: connect: scan hint ch=%u band=%u (cached BSS)\n",
			p.channel, p.band);
	/* Backstop against a lost ConnectResultEvent; the worker cancels it
	 * on completion, the error path below cancels it on failure. */
	cancel_delayed_work(&cfg->connect_timeout);
	schedule_delayed_work(&cfg->connect_timeout,
			      msecs_to_jiffies(E80211_CONNECT_WATCHDOG_MS));

	if (e80211_req_connect(req, sizeof(req), &req_len, &p) != 0) {
		rc = -EIO;
		goto err;
	}
	resp_len = sizeof(resp);
	rc = e80211_bus_request(cfg->bus, E80211_WIFI_MGMT, req, req_len,
				resp, &resp_len, 5000, e80211_req_id_filter,
				(void *)(uintptr_t)E80211_REQ_CONNECT);
	/* Erase transient credential material (goal §4). */
	memzero_explicit(req, sizeof(req));
	memzero_explicit(pmk_hex, sizeof(pmk_hex));
	if (rc != 0) {
		pr_warn("e80211: connect request failed: %d\n", rc);
		goto err;
	}
	/* The firmware replies with a WifiStatusResponse before the async
	 * ConnectResultEvent; an explicit rejection must surface as an
	 * error, never as a silent success. */
	{
		struct e80211_wifi_response wr;

		if (e80211_decode_wifi_response(resp, resp_len, &wr) == 0 &&
		    wr.status_present) {
			pr_info("e80211: connect response: success=%d err=%d\n",
				wr.status_success, wr.status_error_code);
			if (!wr.status_success) {
				rc = (wr.status_error_code < 0 &&
				      wr.status_error_code > -4096) ?
					(int)wr.status_error_code : -EIO;
				goto err;
			}
		} else {
			pr_warn("e80211: connect: no status response (len=%zu)\n",
				resp_len);
		}
	}
	return 0;	/* ConnectResultEvent completes the association */

err:
	memzero_explicit(req, sizeof(req));
	memzero_explicit(pmk_hex, sizeof(pmk_hex));
	cancel_delayed_work_sync(&cfg->connect_timeout);
	mutex_lock(&cfg->lock);
	cfg->connect_pending = false;
	mutex_unlock(&cfg->lock);
	return rc;
}

/* cfg80211 .disconnect: send WifiDisconnectRequest (DISCONNECT). Returns 0
 * when initiation is accepted; the DisconnectResultEvent (via the handler)
 * then reports completion with cfg80211_disconnected. A send failure returns
 * the error so cfg80211 knows initiation did not happen. */
static int e80211_cfg80211_disconnect(struct wiphy *wiphy,
				      struct net_device *dev,
				      u16 reason_code)
{
	struct e80211_cfg80211 *cfg = wiphy_priv(wiphy);
	u8 req[16], resp[64];
	size_t req_len, resp_len;
	int rc;

	(void)dev;
	(void)reason_code;	/* not carried in WifiDisconnectRequest */

	if (e80211_req_disconnect(req, sizeof(req), &req_len,
				  cfg->peer_ifindex) != 0)
		return -EIO;

	resp_len = sizeof(resp);
	rc = e80211_bus_request(cfg->bus, E80211_WIFI_MGMT, req, req_len,
				resp, &resp_len, 5000, e80211_req_id_filter,
				(void *)(uintptr_t)E80211_REQ_DISCONNECT);
	return rc;
}

static void e80211_cfg80211_abort_scan(struct wiphy *wiphy,
				       struct wireless_dev *wdev)
{
	struct e80211_cfg80211 *cfg = wiphy_priv(wiphy);

	(void)wdev;
	cancel_delayed_work_sync(&cfg->scan_timeout);
	e80211_scan_complete(cfg, true, NULL);
}

/* cfg80211 .set_power_mgmt: toggle power save via SET_PS_CONFIG. The
 * firmware applies state, timeout and mode (legacy/MODEM) per net_mgmt. */
static int e80211_cfg80211_set_power_mgmt(struct wiphy *wiphy,
					  struct net_device *dev,
					  bool enabled, int timeout)
{
	struct e80211_cfg80211 *cfg = wiphy_priv(wiphy);
	u8 req[64], resp[64];
	size_t req_len, resp_len;
	int rc;

	(void)dev;
	if (timeout < 0)
		timeout = 0;

	if (e80211_req_set_ps_config(req, sizeof(req), &req_len,
				     cfg->peer_ifindex, enabled,
				     (u32)timeout) != 0)
		return -EIO;

	resp_len = sizeof(resp);
	rc = e80211_bus_request(cfg->bus, E80211_WIFI_MGMT, req, req_len,
				resp, &resp_len, 5000, e80211_req_id_filter,
				(void *)(uintptr_t)E80211_REQ_SET_PS_CONFIG);
	return rc;
}

static const struct cfg80211_ops e80211_cfg80211_ops = {
	.scan		= e80211_cfg80211_scan,
	.abort_scan	= e80211_cfg80211_abort_scan,
	.connect	= e80211_cfg80211_connect,
	.disconnect	= e80211_cfg80211_disconnect,
	.set_power_mgmt	= e80211_cfg80211_set_power_mgmt,
};

/* ---- Regulatory domain (M4 settings, ADR 0005 D12) ---------------- */

/* Map the firmware's WifiRegDomain onto an ieee80211_regdomain. D12: the
 * passive and DFS flags pass through (RRF_NO_IR_ALL / RRF_DFS map to the
 * cfg80211 NO_IR / RADAR channel flags); CAC stays with the firmware,
 * which owns radar detection, so dfs_cac_ms remains 0. Each supported
 * channel becomes one 20 MHz rule spanning center +-10 MHz; adjacent
 * rules touch or overlap and cfg80211 merges contiguous ranges when it
 * derives the usable bandwidth. Channels the firmware does not list as
 * supported get no rule: under a custom regdomain cfg80211 disables them,
 * mirroring the firmware's view. Returns a kmalloc'd regdomain (the
 * driver keeps ownership; cfg80211 copies it) or ERR_PTR on failure. */
static struct ieee80211_regdomain *
e80211_build_regdomain(const struct e80211_reg_domain *rd)
{
	struct ieee80211_regdomain *out;
	const struct e80211_reg_chan_info *ci;
	u32 n_rules = 0, i;

	for (i = 0; i < rd->n_channels; i++) {
		ci = &rd->channels[i];
		if (ci->supported && ci->center_freq_mhz >= 2400 &&
		    ci->center_freq_mhz <= 5925)
			n_rules++;
	}
	if (!n_rules)
		return ERR_PTR(-EINVAL);

	out = kzalloc(struct_size(out, reg_rules, n_rules), GFP_KERNEL);
	if (!out)
		return ERR_PTR(-ENOMEM);

	out->alpha2[0] = rd->country_code[0];
	out->alpha2[1] = rd->country_code[1];
	out->alpha2[2] = '\0';
	out->dfs_region = NL80211_DFS_UNSET;	/* schema has no dfs_region */
	out->n_reg_rules = n_rules;

	n_rules = 0;
	for (i = 0; i < rd->n_channels; i++) {
		struct ieee80211_reg_rule *rule;
		u32 flags = 0;

		ci = &rd->channels[i];
		if (!ci->supported || ci->center_freq_mhz < 2400 ||
		    ci->center_freq_mhz > 5925)
			continue;
		rule = &out->reg_rules[n_rules++];
		rule->freq_range.start_freq_khz =
			MHZ_TO_KHZ(ci->center_freq_mhz - 10);
		rule->freq_range.end_freq_khz =
			MHZ_TO_KHZ(ci->center_freq_mhz + 10);
		rule->freq_range.max_bandwidth_khz = MHZ_TO_KHZ(20);
		rule->power_rule.max_antenna_gain = 0;
		rule->power_rule.max_eirp = DBM_TO_MBM(ci->max_power_dbm);
		if (ci->passive_only)
			flags |= NL80211_RRF_NO_IR_ALL;
		if (ci->dfs)
			flags |= NL80211_RRF_DFS;
		rule->flags = flags;
		rule->dfs_cac_ms = 0;		/* firmware owns radar/CAC */
		rule->has_wmm = false;
	}
	return out;
}

/* Regulatory readback: query the firmware's domain once during
 * registration and apply it as the wiphy's custom regdomain. Best effort:
 * a firmware that does not answer keeps the default regdomain and logs --
 * station registration must not depend on it (cf. the recorded
 * GET_WIFI_VERSION primitive gap). Wire data is untrusted: the country
 * code and the channel list are validated before anything reaches
 * cfg80211. */
static void e80211_reg_readback(struct e80211_cfg80211 *cfg)
{
	struct e80211_reg_domain *rd;
	struct ieee80211_regdomain *regd;
	struct e80211_wifi_response wr;
	u8 req[16], *resp;
	size_t req_len, resp_len;
	int rc;

	rd = kzalloc(sizeof(*rd), GFP_KERNEL);
	resp = kmalloc(1024, GFP_KERNEL);
	if (!rd || !resp) {
		rc = -ENOMEM;
		goto out;
	}

	if (e80211_req_get_reg_domain(req, sizeof(req), &req_len,
				      cfg->peer_ifindex) != 0) {
		rc = -EIO;
		goto out;
	}
	resp_len = 1024;
	rc = e80211_bus_request(cfg->bus, E80211_WIFI_MGMT, req, req_len,
				resp, &resp_len, 5000, e80211_req_id_filter,
				(void *)(uintptr_t)E80211_REQ_GET_REG_DOMAIN);
	if (rc)
		goto out;

	if (e80211_decode_wifi_response(resp, resp_len, &wr) ||
	    !wr.reg_domain_payload) {
		rc = -EINVAL;
		goto out;
	}
	rc = e80211_decode_reg_domain(wr.reg_domain_payload,
				      wr.reg_domain_payload_len, rd);
	if (rc)
		goto out;
	if (!rd->n_channels ||
	    !isalpha((unsigned char)rd->country_code[0]) ||
	    !isalpha((unsigned char)rd->country_code[1])) {
		rc = -EINVAL;
		goto out;
	}

	regd = e80211_build_regdomain(rd);
	if (IS_ERR(regd)) {
		rc = PTR_ERR(regd);
		goto out;
	}

	cfg->regd = regd;
	memcpy(cfg->reg_country, rd->country_code, 3);
	wiphy_apply_custom_regulatory(cfg->wiphy, regd);
	pr_info("e80211: regulatory readback: country %c%c, %u channel entries reported\n",
		cfg->reg_country[0], cfg->reg_country[1], rd->n_channels);
out:
	kfree(rd);
	kfree(resp);
	if (rc)
		pr_warn("e80211: regulatory readback failed (%d); default regdomain stays\n",
			rc);
}

/* cfg80211 regulatory notification (user `iw reg set`, country-IE path).
 * cfg80211 has already intersected the request with its own regulatory
 * database; the firmware owns the radio-level domain and confirms an
 * applied change with a follow-up GET of its own, so forward the
 * permitted change and report the firmware's verdict. A custom-regdomain
 * driver may be notified with request == NULL (see the wiphy
 * reg_notifier docs); there is nothing to forward then. */
static void e80211_reg_notifier(struct wiphy *wiphy,
				struct regulatory_request *request)
{
	struct e80211_cfg80211 *cfg = wiphy_priv(wiphy);
	struct e80211_wifi_response wr;
	u8 req[48], resp[96];
	size_t req_len, resp_len;
	char alpha2[3];
	int rc;

	if (!request)
		return;
	if (!isalpha((unsigned char)request->alpha2[0]) ||
	    !isalpha((unsigned char)request->alpha2[1]) ||
	    request->alpha2[2] != '\0')
		return;

	alpha2[0] = (char)toupper((unsigned char)request->alpha2[0]);
	alpha2[1] = (char)toupper((unsigned char)request->alpha2[1]);
	alpha2[2] = '\0';

	/* The firmware already reports this country: nothing to forward. */
	if (cfg->reg_country[0] == alpha2[0] &&
	    cfg->reg_country[1] == alpha2[1])
		return;

	if (e80211_req_set_reg_domain(req, sizeof(req), &req_len,
				      cfg->peer_ifindex,
				      (const u8 *)alpha2, 0) != 0) {
		pr_warn("e80211: SET_REG_DOMAIN encode failed\n");
		return;
	}
	/* The firmware confirms via a follow-up GET; allow its slow path. */
	resp_len = sizeof(resp);
	rc = e80211_bus_request(cfg->bus, E80211_WIFI_MGMT, req, req_len,
				resp, &resp_len, 15000, e80211_req_id_filter,
				(void *)(uintptr_t)E80211_REQ_SET_REG_DOMAIN);
	if (rc) {
		pr_warn("e80211: SET_REG_DOMAIN %s request failed (%d)\n",
			alpha2, rc);
		return;
	}
	if (e80211_decode_wifi_response(resp, resp_len, &wr) == 0 &&
	    wr.status_present && wr.status_success) {
		mutex_lock(&cfg->lock);
		memcpy(cfg->reg_country, alpha2, 3);
		mutex_unlock(&cfg->lock);
		pr_info("e80211: regulatory domain %s confirmed by firmware\n",
			alpha2);
	} else {
		pr_warn("e80211: firmware rejected regdomain %s (err %d)\n",
			alpha2,
			wr.status_present ? wr.status_error_code : 0);
	}
}

/* ---- Data path (M4): WIFI_DATA TX queue + RX to netdev ---- */

#define E80211_TX_QMAX		64	/* bounded TX queue depth (skbs) */

/* Dequeue one skb for the TX worker (atomic; xmit enqueues, worker sends). */
static struct sk_buff *e80211_tx_dequeue(struct e80211_cfg80211 *cfg)
{
	struct sk_buff *skb;
	unsigned long flags;

	spin_lock_irqsave(&cfg->tx_queue.lock, flags);
	skb = __skb_dequeue(&cfg->tx_queue);
	spin_unlock_irqrestore(&cfg->tx_queue.lock, flags);
	return skb;
}

/* Drain the TX queue: linearize each frame and hand it to the bus. bus_send
 * sleeps (tx_lock), so this runs in a workqueue, never in xmit context. */
static void e80211_tx_worker(struct work_struct *work)
{
	struct e80211_cfg80211 *cfg = container_of(work,
				struct e80211_cfg80211, tx_worker);
	struct sk_buff *skb;

	while ((skb = e80211_tx_dequeue(cfg)) != NULL) {
		int rc;

		if (skb_linearize(skb) == 0) {
			rc = e80211_bus_send(cfg->bus, E80211_WIFI_DATA,
					     skb->data, skb->len);
			if (rc)
				netdev_dbg(cfg->ndev, "WIFI_DATA tx err %d\n",
					   rc);
		}
		kfree_skb(skb);
	}
	if (netif_queue_stopped(cfg->ndev))
		netif_wake_queue(cfg->ndev);
}

/* ndo_start_xmit: enqueue the frame (atomic, no sleeping). Bounded queue;
 * stop the netdev when full, the worker wakes it after draining. */
static netdev_tx_t e80211_start_xmit(struct sk_buff *skb,
				     struct net_device *dev)
{
	struct e80211_cfg80211 *cfg = ((struct e80211_vif *)
				       netdev_priv(dev))->cfg;
	unsigned long flags;

	spin_lock_irqsave(&cfg->tx_queue.lock, flags);
	if (skb_queue_len(&cfg->tx_queue) >= E80211_TX_QMAX) {
		spin_unlock_irqrestore(&cfg->tx_queue.lock, flags);
		netif_stop_queue(dev);
		kfree_skb(skb);
		/* Schedule the drain worker even on drop so it wakes the queue
		 * after the stop (closes the SMP stop-vs-worker-exit race). */
		schedule_work(&cfg->tx_worker);
		return NETDEV_TX_OK;
	}
	__skb_queue_tail(&cfg->tx_queue, skb);
	spin_unlock_irqrestore(&cfg->tx_queue.lock, flags);

	schedule_work(&cfg->tx_worker);
	return NETDEV_TX_OK;
}

/* WIFI_DATA port handler (bus RX workqueue): a complete Ethernet frame from
 * the radio. Bound the length (ingress validation), then hand it up. */
static void e80211_wifi_data_rx(const u8 *payload, size_t len, void *user)
{
	struct e80211_cfg80211 *cfg = user;
	struct net_device *ndev = cfg->ndev;
	struct sk_buff *skb;

	if (!ndev || len < ETH_HLEN)
		return;		/* not ready / runt frame */
	if (len > ndev->mtu + ETH_HLEN + 4)
		return;		/* oversize: MTU + header + one VLAN tag */

	skb = netdev_alloc_skb(ndev, len + NET_SKB_PAD);
	if (!skb)
		return;		/* drop under memory pressure */

	memcpy(skb_put(skb, len), payload, len);
	skb->protocol = eth_type_trans(skb, ndev);
	netif_receive_skb(skb);
}

static int e80211_ndo_open(struct net_device *dev)
{
	return 0;
}

static int e80211_ndo_stop(struct net_device *dev)
{
	return 0;
}

static const struct net_device_ops e80211_netdev_ops = {
	.ndo_open		= e80211_ndo_open,
	.ndo_stop		= e80211_ndo_stop,
	.ndo_start_xmit		= e80211_start_xmit,
};

/* ---- register / unregister ---- */

struct e80211_cfg80211 *e80211_cfg80211_register(struct e80211_bus *bus,
						 const u8 *mac,
						 u32 peer_ifindex)
{
	struct e80211_cfg80211 *cfg;
	struct e80211_vif *vif;
	struct wiphy *wiphy;
	struct net_device *ndev;
	int rc;

	if (!bus || !mac)
		return ERR_PTR(-EINVAL);

	e80211_fill_channels();

	wiphy = wiphy_new_nm(&e80211_cfg80211_ops, sizeof(*cfg), "wlanx");
	if (!wiphy)
		return ERR_PTR(-ENOMEM);

	cfg = wiphy_priv(wiphy);
	cfg->bus = bus;
	cfg->peer_ifindex = peer_ifindex;
	cfg->wiphy = wiphy;
	mutex_init(&cfg->lock);
	INIT_DELAYED_WORK(&cfg->scan_timeout, e80211_scan_timeout_fn);
	skb_queue_head_init(&cfg->tx_queue);
	INIT_WORK(&cfg->tx_worker, e80211_tx_worker);
	INIT_WORK(&cfg->connect_worker, e80211_connect_worker);
	INIT_DELAYED_WORK(&cfg->connect_timeout, e80211_connect_timeout_fn);

	wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION);
	/* 4-way handshake offload for WPA2-PSK (ADR 0014 option A): lets the
	 * host supplicant hand its derived PMK over in CONNECT
	 * (NL80211_ATTR_PMK) instead of running the handshake itself --
	 * firmware filters EAPOL and the proto has no key surface, so a
	 * host-side 4-way is impossible here; the firmware-side
	 * wpa_supplicant owns it. */
	wiphy_ext_feature_set(wiphy, NL80211_EXT_FEATURE_4WAY_HANDSHAKE_STA_PSK);
	/* SAE authentication offload for WPA3-Personal: the host supplicant
	 * hands its passphrase over in CONNECT (NL80211_ATTR_SAE_PASSWORD)
	 * instead of running SAE locally; the firmware-side wpa_supplicant
	 * owns the SAE exchange. */
	wiphy_ext_feature_set(wiphy, NL80211_EXT_FEATURE_SAE_OFFLOAD);
	wiphy->bands[NL80211_BAND_2GHZ] = &e80211_band_2g;
	wiphy->bands[NL80211_BAND_5GHZ] = &e80211_band_5g;
	wiphy->max_scan_ssids = 1;
	/* Probe-request template IEs: nl80211 rejects TRIGGER_SCAN with
	 * -EINVAL when the request carries NL80211_ATTR_IE beyond this
	 * (wpa_supplicant >= 2.11 sends the default template IEs). The
	 * firmware probes on its own, so the content is advisory. */
	wiphy->max_scan_ie_len = 256;

	/* Cipher/AKM advertisement: nl80211 rejects a WPA2 CONNECT whose
	 * pairwise/group ciphers are absent from wiphy->cipher_suites
	 * (cfg80211_supported_cipher_suite) and whose AKM count exceeds
	 * max_num_akm_suites. The nRF7002 firmware does CCMP; PSK (WPA2)
	 * and SAE (WPA3) are the AKMs the scan-summary fabrication can
	 * express (ADR 0014). */
	{
		static const u32 ciphers[] = { WLAN_CIPHER_SUITE_CCMP };
		static const u32 akms[] = { WLAN_AKM_SUITE_PSK,
					    WLAN_AKM_SUITE_SAE };

		wiphy->cipher_suites = ciphers;
		wiphy->n_cipher_suites = ARRAY_SIZE(ciphers);
		wiphy->akm_suites = akms;
		wiphy->n_akm_suites = ARRAY_SIZE(akms);
		/* max_num_akm_suites stays 0: wiphy_register rejects any
		 * non-zero value below NL80211_MAX_NR_AKM_SUITES; the
		 * default already covers a single-AKM supplicant. */
	}

	/* Regulatory must be in place before registration: the custom
	 * regdomain has to precede wiphy_register, and cfg80211 starts
	 * delivering regulatory hints immediately afterwards. */
	wiphy->regulatory_flags |= REGULATORY_CUSTOM_REG;
	wiphy->reg_notifier = e80211_reg_notifier;
	e80211_reg_readback(cfg);

	rc = wiphy_register(wiphy);
	if (rc < 0) {
		wiphy_free(wiphy);
		return ERR_PTR(rc);
	}

	ndev = alloc_netdev(sizeof(*vif), "wlan%d", NET_NAME_UNKNOWN,
			    ether_setup);
	if (!ndev) {
		wiphy_unregister(wiphy);
		wiphy_free(wiphy);
		return ERR_PTR(-ENOMEM);
	}

	vif = netdev_priv(ndev);
	vif->cfg = cfg;
	vif->wdev.wiphy = wiphy;
	vif->wdev.iftype = NL80211_IFTYPE_STATION;
	ndev->ieee80211_ptr = &vif->wdev;
	ndev->netdev_ops = &e80211_netdev_ops;
	ndev->mtu = 1500;
	eth_hw_addr_set(ndev, mac);
	/* Claim WIFI_MGMT for notifications (scan_done, later connect/etc). */
	rc = e80211_bus_register_handler(bus, E80211_WIFI_MGMT,
					 e80211_mgmt_event, cfg);
	if (rc) {
		free_netdev(ndev);
		wiphy_unregister(wiphy);
		wiphy_free(wiphy);
		return ERR_PTR(rc);
	}

	/* Claim WIFI_DATA for the data path (RX frames -> netdev). */
	rc = e80211_bus_register_handler(bus, E80211_WIFI_DATA,
					 e80211_wifi_data_rx, cfg);
	if (rc) {
		e80211_bus_release_handler(bus, E80211_WIFI_MGMT);
		free_netdev(ndev);
		wiphy_unregister(wiphy);
		wiphy_free(wiphy);
		return ERR_PTR(rc);
	}

	rc = register_netdev(ndev);
	if (rc) {
		e80211_bus_release_handler(bus, E80211_WIFI_DATA);
		e80211_bus_release_handler(bus, E80211_WIFI_MGMT);
		free_netdev(ndev);
		wiphy_unregister(wiphy);
		wiphy_free(wiphy);
		return ERR_PTR(rc);
	}

	cfg->ndev = ndev;
	pr_info("e80211: cfg80211 station registered (wiphy %s, %s, peer idx %u)\n",
		wiphy_name(wiphy), ndev->name, peer_ifindex);
	return cfg;
}

void e80211_cfg80211_unregister(struct e80211_cfg80211 *cfg)
{
	struct wiphy *wiphy;
	struct net_device *ndev;

	if (!cfg)
		return;
	wiphy = cfg->wiphy;
	ndev = cfg->ndev;

	cancel_delayed_work_sync(&cfg->scan_timeout);
	e80211_scan_complete(cfg, true, NULL);
	cancel_delayed_work_sync(&cfg->connect_timeout);
	cancel_work_sync(&cfg->tx_worker);
	cancel_work_sync(&cfg->connect_worker);
	skb_queue_purge(&cfg->tx_queue);

	/* The transport is going away: the firmware can no longer deliver a
	 * disconnect event, so synthesize one while the netdev is still
	 * registered. Otherwise the station wdev still holds current_bss at
	 * unregister, _cfg80211_unregister_wdev WARNs (core.c:1426), and
	 * supplicants never learn the link died. */
	if (ndev) {
		bool was_connected;

		mutex_lock(&cfg->lock);
		was_connected = cfg->link_connected;
		cfg->link_connected = false;
		mutex_unlock(&cfg->lock);
		if (was_connected) {
			netif_carrier_off(ndev);
			/* 3 = WLAN_REASON_DEAUTH_LEAVING (local teardown). */
			cfg80211_disconnected(ndev, 3, NULL, 0, false,
					      GFP_KERNEL);
		}
	}

	if (ndev) {
		e80211_bus_release_handler(cfg->bus, E80211_WIFI_MGMT);
		e80211_bus_release_handler(cfg->bus, E80211_WIFI_DATA);
		unregister_netdev(ndev);
		free_netdev(ndev);
	}
	if (wiphy) {
		wiphy_unregister(wiphy);
		/* cfg80211 copied the custom regdomain at registration;
		 * the driver-owned original is freed here. */
		kfree(cfg->regd);
		cfg->regd = NULL;
		wiphy_free(wiphy);
	}
	mutex_destroy(&cfg->lock);
	pr_info("e80211: cfg80211 station unregistered\n");
}
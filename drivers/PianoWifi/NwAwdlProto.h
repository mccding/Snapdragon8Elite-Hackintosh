/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room Apple Wireless Direct Link (AWDL) software protocol engine for PianoWifi.
 *
 * Primary upstream reference:
 *   - reference/UniXNU-Ath12kWifi/include/nw_awdl_proto.h
 *   - reference/UniXNU-Ath12kWifi/include/nw_p2p_awdl.h
 *   - reference/UniXNU-Ath12kWifi/src/nw_awdl_proto.c
 *   - reference/UniXNU-Ath12kWifi/src/nw_p2p_awdl.c
 *   - reference/UniXNU-Ath12kWifi/src/nw_awdl_bridge.c
 *
 * Implements:
 *   - Periodic 110ms PSF (subtype 0x00) and 16ms/48ms MIF (subtype 0x03) Action
 *     frame synthesis with macOS 27.3 (26C5035r) verified TLVs (Version 0xa2,
 *     71B SyncParams, 38B opclass ChanSeq, 21B Election v1, 40B Election v2,
 *     13B DataPathState 0x0b22, 20B HT Caps 0x07, ServiceParams 0x06, ARPA 0x10
 *     with 0xc00c .local suffix, and rotating DNS-SD 0x01/0x02 service TLVs)
 *   - Bidirectional incoming Action frame classification, TLV validation, peer
 *     table tracking, election tree, minimum-delay AW clock resync, and Master
 *     channel-sequence adoption
 *   - Apple 8-byte AWDL Data frame encapsulation/decapsulation + RFC 1042 unwrap
 *   - STA-safe ROC pacing policy (960ms quiet / 192ms discovery / 56ms active /
 *     32ms escalated / 1000ms high-throughput / 8000ms bulk + 4s ch 6 throttle)
 *
 * Freestanding C11: zero Linux headers, zero dynamic allocations, zero static .bss.
 */
#ifndef PIANO_WIFI_NW_AWDL_PROTO_H
#define PIANO_WIFI_NW_AWDL_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* IEEE 802.11 Frame Control & Apple AWDL wire constants */
#define NW_IEEE80211_HDR_LEN            24u
#define NW_IEEE80211_FC_MGMT_ACTION     0x00d0u
#define NW_IEEE80211_FC_DATA            0x0008u
#define NW_IEEE80211_FCTL_FTYPE_MASK    0x000cu
#define NW_IEEE80211_FCTL_FTYPE_MGMT    0x0000u
#define NW_IEEE80211_FCTL_FTYPE_DATA    0x0008u
#define NW_IEEE80211_FCTL_STYPE_MASK    0x00f0u
#define NW_IEEE80211_FCTL_STYPE_ACTION  0x00d0u
#define NW_IEEE80211_FCTL_STYPE_ACTION_NOACK 0x00e0u
#define NW_IEEE80211_STYPE_QOS_DATA     0x0080u
#define NW_IEEE80211_FCTL_PROTECTED     0x4000u
#define NW_IEEE80211_FCTL_ORDER         0x8000u

#define NW_WLAN_CATEGORY_VENDOR_SPEC    0x7fu
#define NW_AWDL_OUI_0                   0x00u
#define NW_AWDL_OUI_1                   0x17u
#define NW_AWDL_OUI_2                   0xf2u
#define NW_AWDL_ACTION_TYPE             0x08u
#define NW_AWDL_VERSION_1_0             0x10u
#define NW_AWDL_SUBTYPE_PSF             0x00u
#define NW_AWDL_SUBTYPE_MIF             0x03u

#define NW_AWDL_VENDOR_HDR_LEN          4u
#define NW_AWDL_FIXED_BODY_LEN          12u
#define NW_AWDL_MIN_ACTION_FRAME_LEN    (NW_IEEE80211_HDR_LEN + NW_AWDL_VENDOR_HDR_LEN + NW_AWDL_FIXED_BODY_LEN)
#define NW_AWDL_MAX_FRAME_LEN           1536u
#define NW_AWDL_TLV_HDR_LEN             3u
#define NW_AWDL_LLC_LEN                 8u
#define NW_AWDL_DATA_SUBHDR_LEN         8u
#define NW_AWDL_MAX_MTU                 1500u
#define NW_AWDL_MAX_ETH_FRAME           (14u + NW_AWDL_MAX_MTU)
#define NW_AWDL_MAX_DOT11_DATA_FRAME    (NW_IEEE80211_HDR_LEN + 2u + NW_AWDL_LLC_LEN + NW_AWDL_DATA_SUBHDR_LEN + NW_AWDL_MAX_MTU)

/* Social channel frequencies (MHz) */
#define NW_AWDL_SOCIAL_CH_6_MHZ         2437u
#define NW_AWDL_SOCIAL_CH_44_MHZ        5220u
#define NW_AWDL_SOCIAL_CH_149_MHZ       5745u

/* AWDL protocol timing & sizing */
#define NW_AWDL_MAX_PEERS               16u
#define NW_AWDL_CHANSEQ_LEN             16u
#define NW_AWDL_AW_PERIOD_TU            16u
#define NW_AWDL_AW_US                   16384u
#define NW_AWDL_SLOT_AWS                4u
#define NW_AWDL_SLOT_US                 (NW_AWDL_SLOT_AWS * NW_AWDL_AW_US) /* 65536 us */
#define NW_AWDL_PSF_PERIOD_MS           110u
#define NW_AWDL_MIF_PERIOD_MS           16u
#define NW_AWDL_SLAVE_MIF_PERIOD_MS     48u
#define NW_AWDL_PEER_EXPIRY_MS          20000u
#define NW_AWDL_ESCALATION_HOLD_MS      5000u
#define NW_AWDL_ESCALATION_LARGE_LEN    512u
#define NW_AWDL_ESCALATION_BURST_WIN_MS 250u
#define NW_AWDL_ESCALATION_BURST_PKTS   3u
#define NW_AWDL_DEFAULT_METRIC          60u
#define NW_AWDL_SYNC_MIN_RSSI_DBM       (-88)
#define NW_AWDL_RESYNC_HYSTERESIS_US    1000u
#define NW_AWDL_RESYNC_AHEAD_WINDOW_MS  3000u
#define NW_AWDL_RESYNC_AHEAD_MIN_FRAMES 3u
#define NW_AWDL_MAX_VALID_TX_DELAY_US   8192u
#define NW_AWDL_MAX_SAME_MASTER_DIFF_US 1000000u
#define NW_AWDL_MAX_SERVICE_TLVS        1024u

/* STA-safe ROC pacing constants (verified on macOS 27.3 / WCN7850) */
#define NW_AWDL_ROC_QUIET_GAP_MS        960u
#define NW_AWDL_ROC_DISCOVERY_GAP_MS    192u
#define NW_AWDL_ROC_ACTIVE_GAP_MS       56u
#define NW_AWDL_ROC_ESCALATED_GAP_MS    32u
#define NW_AWDL_ROC_STA_HIGH_GAP_MS     1000u
#define NW_AWDL_ROC_STA_BULK_GAP_MS     8000u
#define NW_AWDL_ROC_BOOST_MS            3000u
#define NW_AWDL_ROC_CH6_MIN_GAP_MS      4000u
#define NW_AWDL_ROC_MIN_DWELL_MS        36u
#define NW_AWDL_ROC_MAX_DWELL_MS        66u

/* AWDL TLV types */
#define NW_AWDL_TLV_SERVICE_REQUEST     0x01u
#define NW_AWDL_TLV_SERVICE_RESPONSE    0x02u
#define NW_AWDL_TLV_SYNCPARAMS          0x04u
#define NW_AWDL_TLV_ELECTION            0x05u
#define NW_AWDL_TLV_SERVICE_PARAMS      0x06u
#define NW_AWDL_TLV_ENH_DATA_RATE_CAPS  0x07u
#define NW_AWDL_TLV_DATA_PATH_STATE     0x0cu
#define NW_AWDL_TLV_ARPA                0x10u
#define NW_AWDL_TLV_VHT_CAPS            0x11u
#define NW_AWDL_TLV_CHANSEQ             0x12u
#define NW_AWDL_TLV_SYNCTREE            0x14u
#define NW_AWDL_TLV_VERSION             0x15u
#define NW_AWDL_TLV_ELECTION_V2         0x18u

#define NW_AWDL_OPCLASS_80MHZ           128u
#define NW_AWDL_VHT_CAPS_LEN            14u
#define NW_AWDL_HT_CAPS_2SS             0x006eu
#define NW_AWDL_VHT_CAPS_INFO_2SS       0x038001b2u
#define NW_AWDL_VHT_MCS_MAP_2SS_MCS9    0xfffau
#define NW_AWDL_VHT_MAX_RATE_867        867u
#define NW_AWDL_ROC_FAST_MAX_DWELL_MS   260u

/* macOS 27.3 (26C5035r) verified AWDL Version TLV value */
#define NW_AWDL_TLV_VERSION_VALUE       0xa2u
#define NW_AWDL_DEVCLASS_MACOS          0x01u

/* ChanSeq encoding types */
#define NW_AWDL_CHANSEQ_ENC_SIMPLE      0x00u
#define NW_AWDL_CHANSEQ_ENC_LEGACY      0x01u
#define NW_AWDL_CHANSEQ_ENC_OPCLASS     0x03u

#define NW_AWDL_SERVICE_PARAMS_MIN_VAL_LEN 9u
#define NW_AWDL_SERVICE_PARAMS_MAX_VAL_LEN 41u

#define NW_AWDL_OPER_MODE_OFF           0u
#define NW_AWDL_OPER_MODE_AUTO          1u
#define NW_AWDL_OPER_MODE_MANUAL        2u
#define NW_AWDL_OPER_MODE_USER_BRIDGE   3u

/* Diagnostic TLV omit bits */
#define NW_AWDL_OMIT_CHANSEQ            (1u << 0)
#define NW_AWDL_OMIT_ELECTION           (1u << 1)
#define NW_AWDL_OMIT_ELECTION_V2        (1u << 2)
#define NW_AWDL_OMIT_DATA_PATH          (1u << 3)
#define NW_AWDL_OMIT_SERVICE_PARAMS     (1u << 4)
#define NW_AWDL_OMIT_VERSION            (1u << 5)
#define NW_AWDL_OMIT_SERVICE_TLVS       (1u << 6)
#define NW_AWDL_OMIT_HT_CAPS            (1u << 7)

enum nw_mgmt_rx_class {
  NW_MGMT_RX_OTHER = 0,
  NW_MGMT_RX_AWDL_PSF = 1,
  NW_MGMT_RX_AWDL_MIF = 2,
  NW_MGMT_RX_AWDL_ACTION = 3,
  NW_MGMT_RX_MALFORMED = 4,
};

enum nw_awdl_sync_kind {
  NW_AWDL_SYNC_NONE = 0,
  NW_AWDL_SYNC_PSF = 1,
  NW_AWDL_SYNC_MIF = 2,
};

struct nw_awdl_action_tx_params {
  uint8_t da[6];
  uint8_t sa[6];
  uint8_t bssid[6];
  uint16_t seq_num;
  uint8_t version;
  uint8_t subtype;
  uint32_t phy_tx_time_us;
  uint32_t target_tx_time_us;
  const uint8_t *tlv_payload;
  size_t tlv_len;
};

struct nw_awdl_rx_meta {
  uint32_t freq_mhz;
  int8_t rssi_dbm;
  uint8_t awdl_version;
  uint8_t awdl_subtype;
  uint8_t reserved;
  uint16_t seq_num;
  uint16_t tlv_offset;
  uint16_t tlv_len;
  uint16_t tlv_count;
  uint32_t phy_tx_time_us;
  uint32_t target_tx_time_us;
  uint64_t rx_ts_us;
  uint8_t da[6];
  uint8_t sa[6];
  uint8_t bssid[6];
};

struct nw_awdl_election_state {
  uint8_t flags;
  uint8_t reserved;
  uint16_t id;
  uint16_t dist_to_master;
  uint8_t master_addr[6];
  uint8_t sync_addr[6];
  uint32_t master_counter;
  uint32_t self_counter;
  uint32_t master_metric;
  uint32_t self_metric;
};

struct nw_awdl_peer {
  bool in_use;
  bool has_election;
  bool has_chanseq;
  bool has_sync;
  bool has_service_params;
  bool has_ht_caps;
  bool has_vht_caps;
  bool supports_80mhz;
  uint8_t max_nss;
  uint16_t ht_caps;
  uint8_t ht_mcs_mask[2];
  uint32_t vht_caps;
  uint16_t vht_rx_mcs;
  uint16_t vht_tx_mcs;
  uint8_t mac[6];
  uint8_t ipv6_ll[16];
  uint8_t version;
  uint8_t devclass;
  int8_t rssi_dbm;
  uint8_t last_next_ch;
  char country_code[2];
  uint16_t social_channel_map;
  uint16_t aw_seq;
  uint16_t tx_down_tu;
  uint16_t service_sui;
  uint32_t service_bitmap;
  uint32_t last_freq_mhz;
  uint32_t last_phy_tx_us;
  uint32_t last_target_tx_us;
  uint32_t last_sync_phy_tx_us;
  uint32_t last_sync_target_tx_us;
  uint32_t last_sync_seq;
  uint64_t last_seen_ms;
  uint64_t last_rx_ts_us;
  uint64_t last_sync_rx_ts_us;
  uint64_t escalate_until_ms;
  uint8_t chanseq[NW_AWDL_CHANSEQ_LEN];
  struct nw_awdl_election_state election;
};

struct nw_awdl_proto_stats {
  uint32_t tx_psf;
  uint32_t tx_mif;
  uint32_t rx_psf;
  uint32_t rx_mif;
  uint32_t rx_action;
  uint32_t rx_malformed;
  uint32_t tx_data;
  uint32_t rx_data;
  uint32_t peers_added;
  uint32_t peers_expired;
  uint32_t elections_changed;
  uint32_t escalations;
  uint32_t resync_count;
  uint32_t resync_suppressed;
  uint32_t resync_late_held;
  uint32_t resync_ahead_shift;
  uint32_t resync_over_8ms;
  uint32_t resync_max_abs_us;
  int32_t resync_last_diff_us;
  uint32_t last_sync_delay_us;
  uint32_t max_sync_delay_us;
  uint32_t sync_delay_clamped;
  uint32_t rx_align[5];
  uint32_t rx_align_n;
  uint32_t rx_slotq[4];
  uint16_t last_rx_aw_seq;
  uint16_t last_rx_tx_down;
  uint8_t last_rx_next_ch;
  uint8_t last_rx_c4;
  uint8_t last_rx_c1;
  uint8_t last_rx_our_ch;
  uint32_t unknown_tlv_count;
  uint8_t last_unknown_tlv_type;
  uint16_t last_unknown_tlv_len;
  uint8_t last_unknown_tlv_sample[16];
  uint16_t last_dp_tlv_len;
  uint8_t last_dp_tlv[64];
};

struct nw_awdl_proto {
  bool enabled;
  bool sync_enabled;
  bool custom_chanseq;
  bool has_master_sync;
  bool omit_arpa;
  bool advertise_vht80;
  bool fast_mode;
  bool suppress_ch6_active;
  uint8_t hwdp_chan;
  uint8_t hwdp_chan_mode;
  bool infra_dp_enabled;
  uint16_t infra_dp_flags;
  uint8_t infra_bssid[6];
  uint16_t infra_chan;
  uint8_t presence_mode;
  uint16_t aw_seq;
  uint16_t aw_base;
  uint16_t action_seq;
  uint16_t data_seq;
  uint16_t service_sui;
  uint16_t service_tlv_len;
  uint16_t service_tlv_cursor;
  uint16_t ahead_win_n;
  uint16_t lag_win_n;
  uint32_t oper_mode;
  uint32_t omit_mask;
  uint32_t peer_count;
  uint32_t preferred_5g_freq_mhz;
  uint32_t configured_5g_freq_mhz;
  uint32_t current_slot_freq_mhz;
  uint32_t sync_rx_seq;
  uint32_t last_diff_sync_seq;
  uint32_t ahead_win_min_us;
  uint8_t self_mac[6];
  uint8_t self_ipv6_ll[16];
  char country_code[2];
  char hostname[32];
  uint8_t idle_chanseq[NW_AWDL_CHANSEQ_LEN];
  uint8_t active_chanseq[NW_AWDL_CHANSEQ_LEN];
  uint8_t configured_idle_chanseq[NW_AWDL_CHANSEQ_LEN];
  uint8_t configured_active_chanseq[NW_AWDL_CHANSEQ_LEN];
  uint8_t service_tlvs[NW_AWDL_MAX_SERVICE_TLVS];
  uint64_t aw_epoch_us;
  uint64_t last_psf_ms;
  uint64_t last_mif_ms;
  uint64_t last_diff_rx_ts_us;
  uint64_t ahead_win_start_ms;
  uint64_t escalate_until_ms;
  uint64_t data_burst_win_ms;
  uint8_t data_burst_count;
  struct nw_awdl_election_state election;
  struct nw_awdl_peer peers[NW_AWDL_MAX_PEERS];
  struct nw_awdl_proto_stats stats;
};

/* STA-safe ROC pacing inputs and computed schedule */
struct nw_awdl_roc_pacing_input {
  bool sta_associated;
  bool sta_high_throughput;
  bool sta_bulk_transfer;
  bool discovery_boost;
  bool has_pending_tx;
  bool has_active_peers;
  bool escalated;
  bool same_channel_as_sta;
  uint32_t slot_dwell_ms;
};

struct nw_awdl_roc_pacing_plan {
  uint32_t gap_ms;
  uint32_t dwell_ms;
};

extern const uint8_t nw_awdl_default_bssid[6];

/* MAC & channel helpers */
bool nw_p2p_mac_is_broadcast(const uint8_t mac[6]);
bool nw_p2p_mac_is_valid_unicast(const uint8_t mac[6]);
bool nw_awdl_is_social_channel(uint32_t freq_mhz);
bool nw_awdl_is_supported_channel(uint32_t freq_mhz);
uint8_t nw_awdl_freq_to_chan(uint32_t freq_mhz);
uint32_t nw_awdl_chan_to_freq(uint8_t chan);
uint8_t nw_awdl_freq_to_opclass(uint32_t freq_mhz);
void nw_awdl_mac_to_ipv6_ll(const uint8_t mac[6], uint8_t out_ipv6[16]);

/* Action frame codec & RX classifier */
int nw_awdl_validate_tlvs(const uint8_t *tlvs, size_t len, uint16_t *out_count);
int nw_awdl_build_action_frame(const struct nw_awdl_action_tx_params *params,
                               uint8_t *out_buf, size_t out_cap, size_t *out_len);
int nw_awdl_wrap_raw_action_frame(const uint8_t *da, const uint8_t sa[6],
                                  const uint8_t *bssid, uint16_t seq_num,
                                  const uint8_t *action_body, size_t body_len,
                                  uint8_t *out_buf, size_t out_cap, size_t *out_len);
int nw_awdl_is_action_frame(const uint8_t *frame, size_t len);
enum nw_mgmt_rx_class nw_awdl_classify_rx_frame(const uint8_t *frame, size_t len,
                                                uint32_t freq_mhz, int8_t rssi_dbm,
                                                uint64_t rx_ts_us,
                                                struct nw_awdl_rx_meta *out_meta);

/* Protocol engine lifecycle & configuration */
int nw_awdl_proto_init(struct nw_awdl_proto *proto, const uint8_t self_mac[6], uint64_t now_ms);
void nw_awdl_proto_set_mac(struct nw_awdl_proto *proto, const uint8_t self_mac[6]);
void nw_awdl_proto_set_enabled(struct nw_awdl_proto *proto, bool enabled, uint32_t oper_mode, uint64_t now_ms);
void nw_awdl_proto_set_country(struct nw_awdl_proto *proto, const char cc[2]);
void nw_awdl_proto_set_hostname(struct nw_awdl_proto *proto, const char *name);
void nw_awdl_proto_set_vht80(struct nw_awdl_proto *proto, bool advertise_vht80);
void nw_awdl_proto_set_hwdp_chan(struct nw_awdl_proto *proto, uint8_t chan);
void nw_awdl_proto_set_hwdp_chan_mode(struct nw_awdl_proto *proto, uint8_t chan, uint8_t mode);
void nw_awdl_proto_set_infra_info(struct nw_awdl_proto *proto, bool enabled, const uint8_t bssid[6], uint16_t chan);
void nw_awdl_proto_set_infra_dp_flags(struct nw_awdl_proto *proto, uint16_t flags);
void nw_awdl_proto_set_fast_mode(struct nw_awdl_proto *proto, bool fast_mode, bool suppress_ch6_active);
const struct nw_awdl_peer *nw_awdl_proto_find_peer(const struct nw_awdl_proto *proto, const uint8_t mac[6]);
uint32_t nw_awdl_proto_peer_best_5g_freq_mhz(const struct nw_awdl_proto *proto, const uint8_t mac[6]);
int nw_awdl_build_vht_caps_tlv(uint8_t out_val[NW_AWDL_VHT_CAPS_LEN]);
uint8_t nw_awdl_proto_master_channel(const struct nw_awdl_proto *proto);
uint8_t nw_awdl_proto_secondary_channel(const struct nw_awdl_proto *proto);
int nw_awdl_proto_set_chanseq_mhz(struct nw_awdl_proto *proto, const uint16_t *freqs_mhz, size_t count);
int nw_awdl_proto_set_service_tlvs(struct nw_awdl_proto *proto, const uint8_t *tlvs, size_t len);
int nw_awdl_build_service_params_tlv(uint16_t sui, uint32_t values_bitmap,
                                     const uint8_t *values, uint8_t *out,
                                     size_t out_cap, size_t *out_len);

/* Election, AW timing, and sync TX/RX */
int nw_awdl_election_compare(const struct nw_awdl_election_state *a, const struct nw_awdl_election_state *b);
bool nw_awdl_proto_is_master(const struct nw_awdl_proto *proto);
bool nw_awdl_proto_is_escalated(const struct nw_awdl_proto *proto, uint64_t now_ms);
uint32_t nw_awdl_proto_slot_freq_mhz(const struct nw_awdl_proto *proto, uint8_t slot, uint64_t now_ms);
uint64_t nw_awdl_proto_aw_index(const struct nw_awdl_proto *proto, uint64_t now_us);
uint8_t nw_awdl_proto_slot_at(const struct nw_awdl_proto *proto, uint64_t now_us);
uint32_t nw_awdl_proto_current_freq_mhz(const struct nw_awdl_proto *proto, uint64_t now_ms);
uint32_t nw_awdl_proto_consecutive_slot_dwell_ms(const struct nw_awdl_proto *proto, uint64_t now_ms);
uint32_t nw_awdl_proto_slot_offset_us(const struct nw_awdl_proto *proto, uint64_t now_us);
uint32_t nw_awdl_proto_slot_remaining_ms(const struct nw_awdl_proto *proto, uint64_t now_us);
uint8_t nw_awdl_proto_peer_chan_at(const struct nw_awdl_proto *proto, const uint8_t mac[6], uint64_t now_us);
bool nw_awdl_proto_peer_ready_on_chan_ex(const struct nw_awdl_proto *proto, const uint8_t da[6],
                                         uint32_t freq_mhz, uint64_t now_us, bool strict_next_8ms);
bool nw_awdl_proto_peer_ready_on_chan(const struct nw_awdl_proto *proto, const uint8_t da[6],
                                      uint32_t freq_mhz, uint64_t now_us);
uint32_t nw_awdl_proto_preferred_tx_freq_mhz(const struct nw_awdl_proto *proto, const uint8_t da[6],
                                             uint64_t now_us);
bool nw_awdl_proto_ch6_active(const struct nw_awdl_proto *proto, uint64_t now_ms);
bool nw_awdl_proto_note_tx_eth(struct nw_awdl_proto *proto, const uint8_t *eth, size_t len, uint64_t now_ms);
bool nw_awdl_proto_note_rx_eth(struct nw_awdl_proto *proto, const uint8_t *eth, size_t len, uint64_t now_ms);
void nw_awdl_proto_recompute_election(struct nw_awdl_proto *proto, uint64_t now_ms);
int nw_awdl_proto_ingest_rx(struct nw_awdl_proto *proto, const struct nw_awdl_rx_meta *meta,
                            const uint8_t *frame, size_t len, uint64_t now_ms);
uint32_t nw_awdl_proto_expire_peers(struct nw_awdl_proto *proto, uint64_t now_ms);
enum nw_awdl_sync_kind nw_awdl_proto_sync_due(const struct nw_awdl_proto *proto, uint64_t now_ms);
int nw_awdl_proto_build_psf(struct nw_awdl_proto *proto, uint64_t now_us,
                            uint8_t *out_frame, size_t out_cap, size_t *out_len);
int nw_awdl_proto_build_mif(struct nw_awdl_proto *proto, uint64_t now_us,
                            uint8_t *out_frame, size_t out_cap, size_t *out_len);

/* Apple 8-byte AWDL Data frame encap/decap */
int nw_awdl_data_encap(struct nw_awdl_proto *proto, const uint8_t *eth_frame, size_t eth_len,
                       uint8_t *out_dot11, size_t out_cap, size_t *out_len);
int nw_awdl_data_decap(const uint8_t *dot11_frame, size_t dot11_len,
                       uint8_t *out_eth, size_t out_cap, size_t *out_len);

/* STA-safe ROC pacing helper */
struct nw_awdl_roc_pacing_plan nw_awdl_compute_roc_pacing(const struct nw_awdl_roc_pacing_input *in);

#ifdef __cplusplus
}
#endif

#endif /* PIANO_WIFI_NW_AWDL_PROTO_H */

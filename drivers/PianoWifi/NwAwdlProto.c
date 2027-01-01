/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean-room Apple Wireless Direct Link (AWDL) software protocol engine for PianoWifi.
 * Ported from primary reference UniXNU-Ath12kWifi (nw_awdl_proto.c, nw_p2p_awdl.c,
 * nw_awdl_bridge.c). Freestanding C11; zero Linux headers; zero static .bss. */
#include "NwAwdlProto.h"

#if defined(__clang__)
#define NW_AWDL_NOINLINE __attribute__((noinline))
#elif defined(__GNUC__)
#define NW_AWDL_NOINLINE __attribute__((noinline))
#else
#define NW_AWDL_NOINLINE
#endif

const uint8_t nw_awdl_default_bssid[6] = { 0x00u, 0x25u, 0x00u, 0xffu, 0x94u, 0x73u };

static void nw_memcpy(void *dst, const void *src, size_t n) {
  if (n > 0u) __builtin_memcpy(dst, src, n);
}

static void nw_memset(void *dst, int c, size_t n) {
  if (n > 0u) __builtin_memset(dst, c, n);
}

static int nw_memcmp(const void *a, const void *b, size_t n) {
  const uint8_t *p = (const uint8_t *)a;
  const uint8_t *q = (const uint8_t *)b;
  for (size_t i = 0u; i < n; ++i) {
    if (p[i] != q[i]) return (p[i] < q[i]) ? -1 : 1;
  }
  return 0;
}

static void nw_memmove(void *dst, const void *src, size_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint8_t *s = (const uint8_t *)src;
  if (d == s || n == 0u) return;
  if (d < s) {
    for (size_t i = 0u; i < n; ++i) d[i] = s[i];
  } else {
    for (size_t i = n; i > 0u; --i) d[i - 1u] = s[i - 1u];
  }
}

static void put_le16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void put_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put_be16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)((v >> 8) & 0xffu);
  p[1] = (uint8_t)(v & 0xffu);
}

static uint16_t get_le16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t get_be16(const uint8_t *p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static bool mac_is_zero(const uint8_t mac[6]) {
  return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0u;
}

bool nw_p2p_mac_is_broadcast(const uint8_t mac[6]) {
  if (!mac) return false;
  return (mac[0] & mac[1] & mac[2] & mac[3] & mac[4] & mac[5]) == 0xffu;
}

bool nw_p2p_mac_is_valid_unicast(const uint8_t mac[6]) {
  if (!mac) return false;
  if (mac_is_zero(mac) || nw_p2p_mac_is_broadcast(mac)) return false;
  return (mac[0] & 0x01u) == 0u;
}

bool nw_awdl_is_social_channel(uint32_t freq_mhz) {
  return freq_mhz == NW_AWDL_SOCIAL_CH_6_MHZ ||
         freq_mhz == NW_AWDL_SOCIAL_CH_44_MHZ ||
         freq_mhz == NW_AWDL_SOCIAL_CH_149_MHZ;
}

bool nw_awdl_is_supported_channel(uint32_t freq_mhz) {
  if (freq_mhz >= 2412u && freq_mhz <= 2462u && ((freq_mhz - 2412u) % 5u) == 0u)
    return true;
  if (freq_mhz == 5180u || freq_mhz == 5200u || freq_mhz == 5220u || freq_mhz == 5240u)
    return true;
  if (freq_mhz == 5745u || freq_mhz == 5765u || freq_mhz == 5785u ||
      freq_mhz == 5805u || freq_mhz == 5825u)
    return true;
  return false;
}

uint8_t nw_awdl_freq_to_chan(uint32_t freq_mhz) {
  if (freq_mhz >= 2412u && freq_mhz <= 2472u && ((freq_mhz - 2407u) % 5u) == 0u) {
    return (uint8_t)((freq_mhz - 2407u) / 5u);
  }
  if (freq_mhz == 2484u) {
    return 14u;
  }
  if (freq_mhz >= 5180u && freq_mhz <= 5885u && ((freq_mhz - 5000u) % 5u) == 0u) {
    return (uint8_t)((freq_mhz - 5000u) / 5u);
  }
  return 0u;
}

uint32_t nw_awdl_chan_to_freq(uint8_t chan) {
  if (chan >= 1u && chan <= 13u) {
    return 2407u + (uint32_t)chan * 5u;
  }
  if (chan == 14u) {
    return 2484u;
  }
  if (chan >= 36u && chan <= 177u) {
    return 5000u + (uint32_t)chan * 5u;
  }
  return 0u;
}

uint8_t nw_awdl_freq_to_opclass(uint32_t freq_mhz) {
  if (freq_mhz >= 2412u && freq_mhz <= 2484u) return 81u;
  if (freq_mhz >= 5180u && freq_mhz <= 5240u) return 115u;
  if (freq_mhz >= 5745u && freq_mhz <= 5825u) return 125u;
  return 0u;
}

void nw_awdl_mac_to_ipv6_ll(const uint8_t mac[6], uint8_t out_ipv6[16]) {
  if (!mac || !out_ipv6) return;
  nw_memset(out_ipv6, 0, 16u);
  out_ipv6[0] = 0xfeu;
  out_ipv6[1] = 0x80u;
  out_ipv6[8] = (uint8_t)(mac[0] ^ 0x02u);
  out_ipv6[9] = mac[1];
  out_ipv6[10] = mac[2];
  out_ipv6[11] = 0xffu;
  out_ipv6[12] = 0xfeu;
  out_ipv6[13] = mac[3];
  out_ipv6[14] = mac[4];
  out_ipv6[15] = mac[5];
}

/* ---- Action Frame Validation, Builder & RX Classifier ---- */

static bool awdl_bytes_all_zero(const uint8_t *p, size_t n) {
  for (size_t i = 0u; i < n; ++i) {
    if (p[i] != 0u) return false;
  }
  return true;
}

static int awdl_validate_tlvs_ex(const uint8_t *tlvs, size_t len, uint16_t *out_count, size_t *out_valid_len) {
  if (len > 0u && !tlvs) return -1;
  size_t offset = 0u;
  uint16_t count = 0u;
  while (offset < len) {
    /* Apple AWDL PSF/MIF frames commonly carry 2..8 trailing 0x00 alignment padding bytes after
     * the final TLV. Stop cleanly at a TLV boundary when all remaining bytes are zero. */
    if (tlvs[offset] == 0u && awdl_bytes_all_zero(tlvs + offset, len - offset)) {
      break;
    }
    if (len - offset < NW_AWDL_TLV_HDR_LEN) return -1;
    uint16_t tlv_len = get_le16(tlvs + offset + 1u);
    offset += NW_AWDL_TLV_HDR_LEN;
    if ((size_t)tlv_len > len - offset) return -1;
    offset += (size_t)tlv_len;
    count++;
  }
  if (out_count) *out_count = count;
  if (out_valid_len) *out_valid_len = offset;
  return 0;
}

int nw_awdl_validate_tlvs(const uint8_t *tlvs, size_t len, uint16_t *out_count) {
  return awdl_validate_tlvs_ex(tlvs, len, out_count, NULL);
}

static bool awdl_subtype_valid(uint8_t subtype) {
  return subtype == NW_AWDL_SUBTYPE_PSF || subtype == NW_AWDL_SUBTYPE_MIF;
}

int nw_awdl_build_action_frame(const struct nw_awdl_action_tx_params *params,
                               uint8_t *out_buf, size_t out_cap, size_t *out_len) {
  if (!params || !out_buf || !out_len) return -1;
  if (!nw_p2p_mac_is_valid_unicast(params->sa)) return -1;
  if (mac_is_zero(params->da)) return -1;
  if (!awdl_subtype_valid(params->subtype)) return -1;
  if (params->tlv_len > 0u && !params->tlv_payload) return -1;

  uint8_t version = params->version ? params->version : NW_AWDL_VERSION_1_0;
  if ((version >> 4) != 1u) return -1;

  if (params->tlv_len > NW_AWDL_MAX_FRAME_LEN - NW_AWDL_MIN_ACTION_FRAME_LEN)
    return -1;
  size_t total = NW_AWDL_MIN_ACTION_FRAME_LEN + params->tlv_len;
  if (total > out_cap) return -1;

  if (params->tlv_len > 0u && nw_awdl_validate_tlvs(params->tlv_payload, params->tlv_len, NULL) != 0)
    return -1;

  const uint8_t *bssid = mac_is_zero(params->bssid) ? nw_awdl_default_bssid : params->bssid;

  put_le16(out_buf + 0u, NW_IEEE80211_FC_MGMT_ACTION);
  put_le16(out_buf + 2u, 0u);
  nw_memcpy(out_buf + 4u, params->da, 6u);
  nw_memcpy(out_buf + 10u, params->sa, 6u);
  nw_memcpy(out_buf + 16u, bssid, 6u);
  put_le16(out_buf + 22u, (uint16_t)((params->seq_num & 0x0fffu) << 4));

  out_buf[24u] = NW_WLAN_CATEGORY_VENDOR_SPEC;
  out_buf[25u] = NW_AWDL_OUI_0;
  out_buf[26u] = NW_AWDL_OUI_1;
  out_buf[27u] = NW_AWDL_OUI_2;

  out_buf[28u] = NW_AWDL_ACTION_TYPE;
  out_buf[29u] = version;
  out_buf[30u] = params->subtype;
  out_buf[31u] = 0u;
  put_le32(out_buf + 32u, params->phy_tx_time_us);
  put_le32(out_buf + 36u, params->target_tx_time_us);

  if (params->tlv_len > 0u && params->tlv_payload != out_buf + NW_AWDL_MIN_ACTION_FRAME_LEN)
    nw_memmove(out_buf + NW_AWDL_MIN_ACTION_FRAME_LEN, params->tlv_payload, params->tlv_len);

  *out_len = total;
  return 0;
}

int nw_awdl_wrap_raw_action_frame(const uint8_t *da, const uint8_t sa[6],
                                  const uint8_t *bssid, uint16_t seq_num,
                                  const uint8_t *action_body, size_t body_len,
                                  uint8_t *out_buf, size_t out_cap, size_t *out_len) {
  static const uint8_t bcast[6] = { 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu };
  if (!sa || !nw_p2p_mac_is_valid_unicast(sa) || !action_body || !out_buf || !out_len)
    return -1;
  if (body_len < NW_AWDL_VENDOR_HDR_LEN + NW_AWDL_FIXED_BODY_LEN)
    return -1;
  if (body_len > NW_AWDL_MAX_FRAME_LEN - NW_IEEE80211_HDR_LEN)
    return -1;
  if (action_body[0] != NW_WLAN_CATEGORY_VENDOR_SPEC ||
      action_body[1] != NW_AWDL_OUI_0 ||
      action_body[2] != NW_AWDL_OUI_1 ||
      action_body[3] != NW_AWDL_OUI_2 ||
      action_body[4] != NW_AWDL_ACTION_TYPE ||
      action_body[5] == 0u)
    return -1;

  size_t total = NW_IEEE80211_HDR_LEN + body_len;
  if (total > out_cap) return -1;

  const uint8_t *use_da = (!da || mac_is_zero(da)) ? bcast : da;
  const uint8_t *use_bssid = (!bssid || mac_is_zero(bssid)) ? nw_awdl_default_bssid : bssid;

  if (action_body != out_buf + NW_IEEE80211_HDR_LEN)
    nw_memmove(out_buf + NW_IEEE80211_HDR_LEN, action_body, body_len);

  put_le16(out_buf + 0u, NW_IEEE80211_FC_MGMT_ACTION);
  put_le16(out_buf + 2u, 0u);
  nw_memcpy(out_buf + 4u, use_da, 6u);
  nw_memcpy(out_buf + 10u, sa, 6u);
  nw_memcpy(out_buf + 16u, use_bssid, 6u);
  put_le16(out_buf + 22u, (uint16_t)((seq_num & 0x0fffu) << 4));

  *out_len = total;
  return 0;
}

static bool fc_is_mgmt_action(uint16_t fc) {
  if ((fc & NW_IEEE80211_FCTL_FTYPE_MASK) != NW_IEEE80211_FCTL_FTYPE_MGMT)
    return false;
  uint16_t stype = fc & NW_IEEE80211_FCTL_STYPE_MASK;
  return stype == NW_IEEE80211_FCTL_STYPE_ACTION ||
         stype == NW_IEEE80211_FCTL_STYPE_ACTION_NOACK;
}

static bool frame_has_apple_awdl_prefix(const uint8_t *frame, size_t len) {
  if (!frame || len < 29u) return false;
  uint16_t fc = get_le16(frame);
  if (!fc_is_mgmt_action(fc)) return false;
  return frame[24u] == NW_WLAN_CATEGORY_VENDOR_SPEC &&
         frame[25u] == NW_AWDL_OUI_0 &&
         frame[26u] == NW_AWDL_OUI_1 &&
         frame[27u] == NW_AWDL_OUI_2 &&
         frame[28u] == NW_AWDL_ACTION_TYPE;
}

int nw_awdl_is_action_frame(const uint8_t *frame, size_t len) {
  if (!frame || len < NW_AWDL_MIN_ACTION_FRAME_LEN || len > NW_AWDL_MAX_FRAME_LEN)
    return 0;
  uint16_t fc = get_le16(frame);
  if (fc & NW_IEEE80211_FCTL_PROTECTED) return 0;
  if (!frame_has_apple_awdl_prefix(frame, len)) return 0;
  return frame[29u] != 0u ? 1 : 0;
}

enum nw_mgmt_rx_class nw_awdl_classify_rx_frame(const uint8_t *frame, size_t len,
                                                uint32_t freq_mhz, int8_t rssi_dbm,
                                                uint64_t rx_ts_us,
                                                struct nw_awdl_rx_meta *out_meta) {
  if (!frame || len < NW_IEEE80211_HDR_LEN) return NW_MGMT_RX_MALFORMED;

  uint16_t fc = get_le16(frame);
  if (!fc_is_mgmt_action(fc)) return NW_MGMT_RX_OTHER;
  if (len < NW_IEEE80211_HDR_LEN + 1u) return NW_MGMT_RX_MALFORMED;
  if (frame[24u] != NW_WLAN_CATEGORY_VENDOR_SPEC) return NW_MGMT_RX_OTHER;
  if (len < NW_IEEE80211_HDR_LEN + NW_AWDL_VENDOR_HDR_LEN) return NW_MGMT_RX_MALFORMED;
  if (frame[25u] != NW_AWDL_OUI_0 || frame[26u] != NW_AWDL_OUI_1 || frame[27u] != NW_AWDL_OUI_2)
    return NW_MGMT_RX_OTHER;
  if (fc & NW_IEEE80211_FCTL_PROTECTED) return NW_MGMT_RX_MALFORMED;
  if (len < NW_IEEE80211_HDR_LEN + NW_AWDL_VENDOR_HDR_LEN + 1u) return NW_MGMT_RX_MALFORMED;
  if (frame[28u] != NW_AWDL_ACTION_TYPE) return NW_MGMT_RX_OTHER;
  if (len < NW_AWDL_MIN_ACTION_FRAME_LEN || len > NW_AWDL_MAX_FRAME_LEN) return NW_MGMT_RX_MALFORMED;

  const uint8_t *da = frame + 4u;
  const uint8_t *sa = frame + 10u;
  const uint8_t *bssid = frame + 16u;
  if (!nw_p2p_mac_is_valid_unicast(sa) || mac_is_zero(da)) return NW_MGMT_RX_MALFORMED;

  uint8_t version = frame[29u];
  uint8_t subtype = frame[30u];
  if (version == 0u) return NW_MGMT_RX_MALFORMED;

  size_t tlv_len = len - NW_AWDL_MIN_ACTION_FRAME_LEN;
  if (tlv_len > 0xffffu) return NW_MGMT_RX_MALFORMED;
  size_t valid_tlv_len = tlv_len;
  uint16_t tlv_count = 0u;
  if (tlv_len > 0u) {
    if (awdl_validate_tlvs_ex(frame + NW_AWDL_MIN_ACTION_FRAME_LEN, tlv_len, &tlv_count, &valid_tlv_len) != 0) {
      /* WMI_MGMT_RX / RAW monitor frames may still carry a trailing 4-byte 802.11 FCS after valid TLVs. */
      if (tlv_len < 4u ||
          awdl_validate_tlvs_ex(frame + NW_AWDL_MIN_ACTION_FRAME_LEN, tlv_len - 4u, &tlv_count, &valid_tlv_len) != 0 ||
          tlv_count == 0u) {
        return NW_MGMT_RX_MALFORMED;
      }
    }
  }

  if (out_meta) {
    nw_memset(out_meta, 0, sizeof(*out_meta));
    out_meta->freq_mhz = freq_mhz;
    out_meta->rssi_dbm = rssi_dbm;
    out_meta->rx_ts_us = rx_ts_us;
    out_meta->phy_tx_time_us = get_le32(frame + 32u);
    out_meta->target_tx_time_us = get_le32(frame + 36u);
    out_meta->seq_num = (uint16_t)(get_le16(frame + 22u) >> 4);
    nw_memcpy(out_meta->da, da, 6u);
    nw_memcpy(out_meta->sa, sa, 6u);
    nw_memcpy(out_meta->bssid, bssid, 6u);
    out_meta->awdl_version = version;
    out_meta->awdl_subtype = subtype;
    out_meta->tlv_offset = NW_AWDL_MIN_ACTION_FRAME_LEN;
    out_meta->tlv_len = (uint16_t)valid_tlv_len;
    out_meta->tlv_count = tlv_count;
  }

  if (subtype == NW_AWDL_SUBTYPE_PSF) return NW_MGMT_RX_AWDL_PSF;
  if (subtype == NW_AWDL_SUBTYPE_MIF) return NW_MGMT_RX_AWDL_MIF;
  return NW_MGMT_RX_AWDL_ACTION;
}

/* ---- Country & Schedule Policy ---- */

static bool is_country_cn(const char cc[2]) {
  return cc[0] == 'C' && cc[1] == 'N';
}

static bool is_country_ch44_primary_only(const char cc[2]) {
  static const char kCh44Only[][2] = {
    {'D','E'}, {'F','R'}, {'G','B'}, {'E','U'}, {'J','P'}, {'I','T'},
    {'E','S'}, {'N','L'}, {'S','E'}, {'C','H'}, {'A','T'}, {'B','E'},
    {'I','E'}, {'P','L'}, {'F','I'}, {'D','K'}, {'N','O'}, {'P','T'},
    {'G','R'}, {'C','Z'},
  };
  for (size_t i = 0u; i < sizeof(kCh44Only) / sizeof(kCh44Only[0]); ++i) {
    if (cc[0] == kCh44Only[i][0] && cc[1] == kCh44Only[i][1]) return true;
  }
  return false;
}

static bool is_country_us_ca(const char cc[2]) {
  return (cc[0] == 'U' && cc[1] == 'S') || (cc[0] == 'C' && cc[1] == 'A');
}

static uint8_t country_primary_5g_channel(const struct nw_awdl_proto *proto) {
  if (!proto) return 149u;
  if (is_country_cn(proto->country_code)) return 149u;
  if (is_country_ch44_primary_only(proto->country_code)) return 44u;
  if (is_country_us_ca(proto->country_code)) return 44u;
  return 149u;
}

static bool is_country_social_channel(const struct nw_awdl_proto *proto, uint8_t ch) {
  if (ch == 6u) return true;
  if (proto && is_country_cn(proto->country_code)) return ch == 149u;
  if (proto && is_country_ch44_primary_only(proto->country_code)) return ch == 44u;
  return ch == 44u || ch == 149u;
}

static void reset_default_schedules(struct nw_awdl_proto *proto) {
  nw_memset(proto->idle_chanseq, 0, sizeof(proto->idle_chanseq));
  nw_memset(proto->active_chanseq, 0, sizeof(proto->active_chanseq));

  if (is_country_cn(proto->country_code)) {
    proto->idle_chanseq[0] = 149u;
    proto->idle_chanseq[2] = 149u;
    proto->idle_chanseq[8] = 6u;
    proto->idle_chanseq[10] = 149u;

    proto->active_chanseq[0] = 149u;
    proto->active_chanseq[1] = 149u;
    proto->active_chanseq[2] = 149u;
    proto->active_chanseq[3] = 149u;
    proto->active_chanseq[8] = proto->suppress_ch6_active ? 149u : 6u;
    proto->active_chanseq[9] = 149u;
    proto->active_chanseq[10] = 149u;
    proto->active_chanseq[11] = 149u;

    proto->preferred_5g_freq_mhz = NW_AWDL_SOCIAL_CH_149_MHZ;
  } else if (is_country_ch44_primary_only(proto->country_code)) {
    proto->idle_chanseq[0] = 44u;
    proto->idle_chanseq[2] = 44u;
    proto->idle_chanseq[8] = 6u;
    proto->idle_chanseq[10] = 44u;

    proto->active_chanseq[0] = 44u;
    proto->active_chanseq[1] = 44u;
    proto->active_chanseq[2] = 44u;
    proto->active_chanseq[3] = 44u;
    proto->active_chanseq[8] = proto->suppress_ch6_active ? 44u : 6u;
    proto->active_chanseq[9] = 44u;
    proto->active_chanseq[10] = 44u;
    proto->active_chanseq[11] = 44u;

    proto->preferred_5g_freq_mhz = NW_AWDL_SOCIAL_CH_44_MHZ;
  } else if (is_country_us_ca(proto->country_code)) {
    proto->idle_chanseq[0] = 44u;
    proto->idle_chanseq[2] = 44u;
    proto->idle_chanseq[8] = 6u;
    proto->idle_chanseq[10] = 149u;

    proto->active_chanseq[0] = 44u;
    proto->active_chanseq[1] = 44u;
    proto->active_chanseq[2] = 44u;
    proto->active_chanseq[3] = 44u;
    proto->active_chanseq[8] = proto->suppress_ch6_active ? 149u : 6u;
    proto->active_chanseq[9] = 149u;
    proto->active_chanseq[10] = 149u;
    proto->active_chanseq[11] = 149u;

    proto->preferred_5g_freq_mhz = NW_AWDL_SOCIAL_CH_44_MHZ;
  } else {
    proto->idle_chanseq[0] = 44u;
    proto->idle_chanseq[2] = 149u;
    proto->idle_chanseq[8] = 6u;
    proto->idle_chanseq[10] = 149u;

    proto->active_chanseq[0] = 44u;
    proto->active_chanseq[1] = 44u;
    proto->active_chanseq[2] = 149u;
    proto->active_chanseq[3] = 149u;
    proto->active_chanseq[8] = proto->suppress_ch6_active ? 149u : 6u;
    proto->active_chanseq[9] = 149u;
    proto->active_chanseq[10] = 149u;
    proto->active_chanseq[11] = 149u;

    proto->preferred_5g_freq_mhz = NW_AWDL_SOCIAL_CH_149_MHZ;
  }
}

static void reset_self_election(struct nw_awdl_proto *proto) {
  nw_memset(&proto->election, 0, sizeof(proto->election));
  proto->election.flags = 0u;
  proto->election.id = 0u;
  proto->election.dist_to_master = 0u;
  nw_memcpy(proto->election.master_addr, proto->self_mac, 6u);
  nw_memcpy(proto->election.sync_addr, proto->self_mac, 6u);
  proto->election.master_counter = 0u;
  proto->election.self_counter = 0u;
  proto->election.master_metric = NW_AWDL_DEFAULT_METRIC;
  proto->election.self_metric = NW_AWDL_DEFAULT_METRIC;
}

int nw_awdl_proto_init(struct nw_awdl_proto *proto, const uint8_t self_mac[6], uint64_t now_ms) {
  if (!proto || !self_mac || !nw_p2p_mac_is_valid_unicast(self_mac)) return -1;
  nw_memset(proto, 0, sizeof(*proto));
  nw_memcpy(proto->self_mac, self_mac, 6u);
  nw_awdl_mac_to_ipv6_ll(self_mac, proto->self_ipv6_ll);
  proto->country_code[0] = 'X';
  proto->country_code[1] = 'X';
  nw_memcpy(proto->hostname, "piano-macos", 12u);
  proto->presence_mode = 4u;
  proto->aw_epoch_us = now_ms * 1000ULL;
  reset_default_schedules(proto);
  reset_self_election(proto);
  return 0;
}

void nw_awdl_proto_set_mac(struct nw_awdl_proto *proto, const uint8_t self_mac[6]) {
  if (!proto || !self_mac || !nw_p2p_mac_is_valid_unicast(self_mac)) return;
  const bool was_master = nw_awdl_proto_is_master(proto);
  nw_memcpy(proto->self_mac, self_mac, 6u);
  nw_awdl_mac_to_ipv6_ll(self_mac, proto->self_ipv6_ll);
  if (was_master) {
    nw_memcpy(proto->election.master_addr, self_mac, 6u);
    nw_memcpy(proto->election.sync_addr, self_mac, 6u);
  }
}

void nw_awdl_proto_set_enabled(struct nw_awdl_proto *proto, bool enabled, uint32_t oper_mode, uint64_t now_ms) {
  if (!proto) return;
  proto->enabled = enabled && (oper_mode != NW_AWDL_OPER_MODE_OFF);
  proto->oper_mode = proto->enabled ? oper_mode : NW_AWDL_OPER_MODE_OFF;
  proto->sync_enabled = proto->enabled;
  if (!proto->enabled) {
    proto->escalate_until_ms = 0u;
    proto->data_burst_win_ms = 0u;
    proto->data_burst_count = 0u;
    proto->current_slot_freq_mhz = 0u;
    proto->has_master_sync = false;
    proto->ahead_win_n = 0u;
    proto->lag_win_n = 0u;
    proto->last_diff_rx_ts_us = 0u;
    proto->last_diff_sync_seq = 0u;
    nw_memset(proto->peers, 0, sizeof(proto->peers));
    proto->peer_count = 0u;
    reset_self_election(proto);
    if (!proto->custom_chanseq) reset_default_schedules(proto);
  } else {
    proto->aw_epoch_us = now_ms * 1000ULL;
    proto->aw_base = 0u;
    proto->has_master_sync = false;
    proto->ahead_win_n = 0u;
    proto->lag_win_n = 0u;
    proto->last_diff_rx_ts_us = 0u;
    proto->last_diff_sync_seq = 0u;
    proto->last_psf_ms = 0u;
    proto->last_mif_ms = 0u;
  }
}

void nw_awdl_proto_set_country(struct nw_awdl_proto *proto, const char cc[2]) {
  if (!proto || !cc) return;
  if (cc[0] >= 'A' && cc[0] <= 'Z' && cc[1] >= 'A' && cc[1] <= 'Z') {
    bool changed = (proto->country_code[0] != cc[0] || proto->country_code[1] != cc[1]);
    proto->country_code[0] = cc[0];
    proto->country_code[1] = cc[1];
    if (changed && !proto->custom_chanseq) {
      reset_default_schedules(proto);
    }
  }
}

void nw_awdl_proto_set_hostname(struct nw_awdl_proto *proto, const char *name) {
  if (!proto || !name || name[0] == '\0') return;
  size_t n = 0u;
  while (n + 1u < sizeof(proto->hostname) && name[n] != '\0') {
    proto->hostname[n] = name[n];
    n++;
  }
  proto->hostname[n] = '\0';
}

uint8_t nw_awdl_proto_master_channel(const struct nw_awdl_proto *proto) {
  if (!proto) return 149u;
  uint8_t ch = nw_awdl_freq_to_chan(proto->preferred_5g_freq_mhz);
  if (ch != 0u) return ch;
  return is_country_cn(proto->country_code) ? 149u : 44u;
}

uint8_t nw_awdl_proto_secondary_channel(const struct nw_awdl_proto *proto) {
  if (!proto) return 6u;
  if (is_country_cn(proto->country_code) || is_country_ch44_primary_only(proto->country_code)) {
    return 6u;
  }
  uint8_t master = nw_awdl_proto_master_channel(proto);
  return (master == 149u) ? 44u : 149u;
}

int nw_awdl_proto_set_chanseq_mhz(struct nw_awdl_proto *proto, const uint16_t *freqs_mhz, size_t count) {
  if (!proto || !freqs_mhz || count == 0u || count > NW_AWDL_CHANSEQ_LEN) return -1;
  uint8_t next[NW_AWDL_CHANSEQ_LEN];
  nw_memset(next, 0, sizeof(next));
  size_t non_zero = 0u;
  bool has_ch6 = false;
  uint16_t last_5g = 0u;
  for (size_t i = 0u; i < count; ++i) {
    if (freqs_mhz[i] == 0u) {
      next[i] = 0u;
      continue;
    }
    uint32_t f = freqs_mhz[i] <= 200u ? nw_awdl_chan_to_freq((uint8_t)freqs_mhz[i]) : (uint32_t)freqs_mhz[i];
    if (!nw_awdl_is_supported_channel(f)) return -1;
    next[i] = nw_awdl_freq_to_chan(f);
    non_zero++;
    if (next[i] == 6u) has_ch6 = true;
    if (f >= 5180u) {
      last_5g = (uint16_t)f;
      proto->preferred_5g_freq_mhz = f;
    }
  }
  if (next[0] == 0u && non_zero > 0u) {
    if (last_5g != 0u) {
      next[0] = nw_awdl_freq_to_chan(last_5g);
    } else {
      for (size_t i = 1u; i < count; ++i) {
        if (next[i] != 0u) {
          next[0] = next[i];
          break;
        }
      }
    }
    non_zero++;
  }
  nw_memcpy(proto->idle_chanseq, next, sizeof(next));
  if (non_zero > 4u) {
    nw_memcpy(proto->active_chanseq, next, sizeof(next));
  } else if (last_5g != 0u) {
    uint8_t ch5 = nw_awdl_freq_to_chan(last_5g);
    for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
      proto->active_chanseq[i] = (i == 8u && has_ch6 && !proto->suppress_ch6_active) ? 6u : ch5;
    }
  } else if (non_zero > 0u) {
    nw_memcpy(proto->active_chanseq, next, sizeof(next));
  }
  nw_memcpy(proto->configured_idle_chanseq, proto->idle_chanseq, sizeof(proto->configured_idle_chanseq));
  nw_memcpy(proto->configured_active_chanseq, proto->active_chanseq, sizeof(proto->configured_active_chanseq));
  proto->configured_5g_freq_mhz = proto->preferred_5g_freq_mhz;
  proto->custom_chanseq = true;
  return 0;
}

int nw_awdl_proto_set_service_tlvs(struct nw_awdl_proto *proto, const uint8_t *tlvs, size_t len) {
  if (!proto) return -1;
  if (len > NW_AWDL_MAX_SERVICE_TLVS) return -1;
  if (len > 0u) {
    if (!tlvs || nw_awdl_validate_tlvs(tlvs, len, NULL) != 0) return -1;
  }
  size_t kept_len = 0u;
  bool changed = false;
  for (size_t off = 0u; off + NW_AWDL_TLV_HDR_LEN <= len;) {
    uint16_t vl = (uint16_t)(tlvs[off + 1u] | (uint16_t)(tlvs[off + 2u] << 8));
    size_t rec = NW_AWDL_TLV_HDR_LEN + (size_t)vl;
    if (tlvs[off] == NW_AWDL_TLV_ARPA) {
      const uint8_t *v = tlvs + off + NW_AWDL_TLV_HDR_LEN;
      size_t hl = vl >= 2u ? v[1] : 0u;
      if (vl >= 5u && hl >= 1u && hl < sizeof(proto->hostname) && vl == 4u + hl &&
          v[2u + hl] == 0xc0u && v[3u + hl] == 0x0cu) {
        nw_memcpy(proto->hostname, v + 2u, hl);
        proto->hostname[hl] = '\0';
      }
    } else {
      if (!changed && (kept_len + rec > proto->service_tlv_len ||
                       nw_memcmp(proto->service_tlvs + kept_len, tlvs + off, rec) != 0)) {
        changed = true;
      }
      kept_len += rec;
    }
    off += rec;
  }
  if (kept_len != proto->service_tlv_len) changed = true;
  if (changed) {
    size_t w = 0u;
    for (size_t off = 0u; off + NW_AWDL_TLV_HDR_LEN <= len;) {
      size_t rec = NW_AWDL_TLV_HDR_LEN + (size_t)(uint16_t)(tlvs[off + 1u] | (uint16_t)(tlvs[off + 2u] << 8));
      if (tlvs[off] != NW_AWDL_TLV_ARPA) {
        nw_memmove(proto->service_tlvs + w, tlvs + off, rec);
        w += rec;
      }
      off += rec;
    }
  }
  proto->service_tlv_len = (uint16_t)kept_len;
  if (changed || kept_len == 0u) {
    proto->service_tlv_cursor = 0u;
    if (changed) proto->service_sui++;
  }
  return 0;
}

int nw_awdl_build_service_params_tlv(uint16_t sui, uint32_t values_bitmap,
                                     const uint8_t *values, uint8_t *out,
                                     size_t out_cap, size_t *out_len) {
  if (!out || !out_len) return -1;
  if (values_bitmap != 0u && !values) return -1;

  uint16_t val_count = 0u;
  for (unsigned i = 0u; i < 32u; ++i) {
    if ((values_bitmap >> i) & 1u) val_count++;
  }
  uint16_t tlv_val_len = (uint16_t)(NW_AWDL_SERVICE_PARAMS_MIN_VAL_LEN + val_count);
  size_t total = NW_AWDL_TLV_HDR_LEN + (size_t)tlv_val_len;
  if (total > out_cap) return -1;

  out[0] = NW_AWDL_TLV_SERVICE_PARAMS;
  put_le16(out + 1u, tlv_val_len);
  out[3] = 0u;
  out[4] = 0u;
  out[5] = 0u;
  put_le16(out + 6u, sui);
  put_le32(out + 8u, values_bitmap);

  size_t off = 12u;
  for (unsigned i = 0u; i < 32u; ++i) {
    if ((values_bitmap >> i) & 1u) {
      out[off++] = values[i];
    }
  }
  *out_len = total;
  return 0;
}

int nw_awdl_election_compare(const struct nw_awdl_election_state *a, const struct nw_awdl_election_state *b) {
  if (!a || !b) return 0;
  if (a->master_metric != b->master_metric) return (a->master_metric > b->master_metric) ? 1 : -1;
  if (a->master_counter != b->master_counter) return (a->master_counter > b->master_counter) ? 1 : -1;
  int cmp = nw_memcmp(a->master_addr, b->master_addr, 6u);
  if (cmp != 0) return (cmp > 0) ? 1 : -1;
  return 0;
}

bool nw_awdl_proto_is_master(const struct nw_awdl_proto *proto) {
  if (!proto) return false;
  return nw_memcmp(proto->election.master_addr, proto->self_mac, 6u) == 0;
}

bool nw_awdl_proto_is_escalated(const struct nw_awdl_proto *proto, uint64_t now_ms) {
  if (!proto || !proto->enabled) return false;
  if (proto->escalate_until_ms > now_ms) return true;
  for (size_t i = 0u; i < NW_AWDL_MAX_PEERS; ++i) {
    if (proto->peers[i].in_use && proto->peers[i].escalate_until_ms > now_ms) return true;
  }
  return false;
}

uint32_t nw_awdl_proto_slot_freq_mhz(const struct nw_awdl_proto *proto, uint8_t slot, uint64_t now_ms) {
  if (!proto || !proto->enabled) return 0u;
  uint8_t idx = (uint8_t)(slot % NW_AWDL_CHANSEQ_LEN);
  const uint8_t *seq = nw_awdl_proto_is_escalated(proto, now_ms) ? proto->active_chanseq : proto->idle_chanseq;
  uint8_t ch = seq[idx];
  return ch ? nw_awdl_chan_to_freq(ch) : 0u;
}

uint64_t nw_awdl_proto_aw_index(const struct nw_awdl_proto *proto, uint64_t now_us) {
  if (!proto) return 0u;
  uint64_t delta_us = (now_us >= proto->aw_epoch_us) ? (now_us - proto->aw_epoch_us) : 0ULL;
  return (uint64_t)proto->aw_base + delta_us / NW_AWDL_AW_US;
}

uint8_t nw_awdl_proto_slot_at(const struct nw_awdl_proto *proto, uint64_t now_us) {
  return (uint8_t)((nw_awdl_proto_aw_index(proto, now_us) / NW_AWDL_SLOT_AWS) % NW_AWDL_CHANSEQ_LEN);
}

uint32_t nw_awdl_proto_current_freq_mhz(const struct nw_awdl_proto *proto, uint64_t now_ms) {
  if (!proto || !proto->enabled) return 0u;
  return nw_awdl_proto_slot_freq_mhz(proto, nw_awdl_proto_slot_at(proto, now_ms * 1000ULL), now_ms);
}

uint32_t nw_awdl_proto_consecutive_slot_dwell_ms(const struct nw_awdl_proto *proto, uint64_t now_ms) {
  if (!proto || !proto->enabled) return 0u;
  uint64_t now_us = now_ms * 1000ULL;
  uint64_t aw = nw_awdl_proto_aw_index(proto, now_us);
  uint8_t slot = (uint8_t)((aw / NW_AWDL_SLOT_AWS) % NW_AWDL_CHANSEQ_LEN);
  bool escalated = nw_awdl_proto_is_escalated(proto, now_ms);
  const uint8_t *seq = escalated ? proto->active_chanseq : proto->idle_chanseq;
  uint8_t ch = seq[slot];
  if (ch == 0u) return 0u;
  uint64_t delta_us = (now_us >= proto->aw_epoch_us) ? (now_us - proto->aw_epoch_us) : 0ULL;
  uint64_t into_aw_us = delta_us % NW_AWDL_AW_US;
  uint64_t left_us = (uint64_t)(NW_AWDL_SLOT_AWS - (aw % NW_AWDL_SLOT_AWS)) * NW_AWDL_AW_US - into_aw_us;
  if (proto->fast_mode && escalated) {
    uint8_t run = 1u;
    while (run < 4u && seq[(slot + run) % NW_AWDL_CHANSEQ_LEN] == ch) {
      left_us += NW_AWDL_SLOT_US;
      ++run;
    }
  }
  uint64_t dwell = (left_us + 999u) / 1000ULL;
  uint64_t max_dwell = (proto->fast_mode && escalated) ? NW_AWDL_ROC_FAST_MAX_DWELL_MS : (NW_AWDL_SLOT_US / 1000u + 1u);
  if (dwell < 20u) dwell = 20u;
  if (dwell > max_dwell) dwell = max_dwell;
  return (uint32_t)dwell;
}

uint32_t nw_awdl_proto_slot_offset_us(const struct nw_awdl_proto *proto, uint64_t now_us) {
  if (!proto) return 0u;
  uint64_t delta_us = (now_us >= proto->aw_epoch_us) ? (now_us - proto->aw_epoch_us) : 0ULL;
  uint64_t aw = (uint64_t)proto->aw_base + delta_us / NW_AWDL_AW_US;
  return (uint32_t)((aw % NW_AWDL_SLOT_AWS) * NW_AWDL_AW_US + delta_us % NW_AWDL_AW_US);
}

uint32_t nw_awdl_proto_slot_remaining_ms(const struct nw_awdl_proto *proto, uint64_t now_us) {
  if (!proto || !proto->enabled) return 0u;
  uint32_t off_us = nw_awdl_proto_slot_offset_us(proto, now_us);
  if (off_us >= NW_AWDL_SLOT_US) return 0u;
  return (uint32_t)((NW_AWDL_SLOT_US - off_us + 500u) / 1000u);
}

uint8_t nw_awdl_proto_peer_chan_at(const struct nw_awdl_proto *proto, const uint8_t mac[6], uint64_t now_us) {
  if (!proto || !mac) return 0u;
  for (size_t i = 0u; i < NW_AWDL_MAX_PEERS; ++i) {
    const struct nw_awdl_peer *p = &proto->peers[i];
    if (!p->in_use || !p->has_chanseq || nw_memcmp(p->mac, mac, 6u) != 0) continue;
    return p->chanseq[nw_awdl_proto_slot_at(proto, now_us)];
  }
  return 0u;
}

bool nw_awdl_proto_peer_ready_on_chan_ex(const struct nw_awdl_proto *proto, const uint8_t da[6],
                                         uint32_t freq_mhz, uint64_t now_us, bool strict_next_8ms) {
  if (!proto || !da || (da[0] & 0x01u) != 0u) return true;
  uint8_t ch = nw_awdl_freq_to_chan(freq_mhz);
  if (ch == 0u) return false;
  const struct nw_awdl_peer *peer = NULL;
  for (size_t i = 0u; i < NW_AWDL_MAX_PEERS; ++i) {
    if (proto->peers[i].in_use && nw_memcmp(proto->peers[i].mac, da, 6u) == 0) {
      peer = &proto->peers[i];
      break;
    }
  }
  if (!peer || !peer->has_chanseq) return true;
  bool has_common = false;
  for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
    uint8_t pch = peer->chanseq[i];
    if (pch != 0u && (pch == proto->active_chanseq[i] || pch == proto->idle_chanseq[i])) {
      has_common = true;
      break;
    }
  }
  if (!has_common) return true;
  uint8_t s_now = nw_awdl_proto_slot_at(proto, now_us);
  if (peer->chanseq[s_now] != ch) return false;
  if (!strict_next_8ms) return true;
  uint8_t s_end = nw_awdl_proto_slot_at(proto, now_us + 8000ULL);
  return peer->chanseq[s_end] == ch;
}

bool nw_awdl_proto_peer_ready_on_chan(const struct nw_awdl_proto *proto, const uint8_t da[6],
                                      uint32_t freq_mhz, uint64_t now_us) {
  return nw_awdl_proto_peer_ready_on_chan_ex(proto, da, freq_mhz, now_us, true);
}

uint32_t nw_awdl_proto_preferred_tx_freq_mhz(const struct nw_awdl_proto *proto, const uint8_t da[6],
                                             uint64_t now_us) {
  if (!proto) return NW_AWDL_SOCIAL_CH_149_MHZ;
  if (da && (da[0] & 0x01u) == 0u) {
    uint8_t pch = nw_awdl_proto_peer_chan_at(proto, da, now_us);
    uint32_t pfreq = pch ? nw_awdl_chan_to_freq(pch) : 0u;
    if (pfreq != 0u && nw_awdl_is_supported_channel(pfreq)) return pfreq;
    for (size_t i = 0u; i < NW_AWDL_MAX_PEERS; ++i) {
      const struct nw_awdl_peer *p = &proto->peers[i];
      if (!p->in_use || nw_memcmp(p->mac, da, 6u) != 0) continue;
      if (p->last_freq_mhz != 0u && nw_awdl_is_supported_channel(p->last_freq_mhz)) {
        return p->last_freq_mhz;
      }
      break;
    }
  }
  uint32_t cur = nw_awdl_proto_current_freq_mhz(proto, now_us / 1000ULL);
  if (cur != 0u && nw_awdl_is_supported_channel(cur)) return cur;
  if (proto->preferred_5g_freq_mhz != 0u && nw_awdl_is_supported_channel(proto->preferred_5g_freq_mhz)) {
    return proto->preferred_5g_freq_mhz;
  }
  uint32_t mf = nw_awdl_chan_to_freq(nw_awdl_proto_master_channel(proto));
  return mf ? mf : NW_AWDL_SOCIAL_CH_149_MHZ;
}

bool nw_awdl_proto_ch6_active(const struct nw_awdl_proto *proto, uint64_t now_ms) {
  if (!proto || !proto->enabled) return false;
  if (proto->current_slot_freq_mhz == NW_AWDL_SOCIAL_CH_6_MHZ) return true;
  const uint8_t *seq = nw_awdl_proto_is_escalated(proto, now_ms) ? proto->active_chanseq : proto->idle_chanseq;
  for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
    if (seq[i] == 6u) return true;
  }
  return false;
}

static struct nw_awdl_peer *find_peer(struct nw_awdl_proto *proto, const uint8_t mac[6]) {
  for (size_t i = 0u; i < NW_AWDL_MAX_PEERS; ++i) {
    if (proto->peers[i].in_use && nw_memcmp(proto->peers[i].mac, mac, 6u) == 0) {
      return &proto->peers[i];
    }
  }
  return NULL;
}

static bool note_eth_escalation(struct nw_awdl_proto *proto, const uint8_t *eth, size_t len,
                                uint64_t now_ms, bool allow_small_burst) {
  if (!proto || !proto->enabled || !eth || len < 14u + 40u) return false;
  if (get_be16(eth + 12u) != 0x86ddu) return false;
  const uint8_t *ip6 = eth + 14u;
  if ((ip6[0] >> 4) != 6u) return false;
  uint16_t ip6_plen = get_be16(ip6 + 4u);
  uint8_t next_hdr = ip6[6];
  size_t l4_off = 14u + 40u;
  bool escalate = false;
  bool small_data = false;

  if (next_hdr == 6u && len >= l4_off + 20u) {
    const uint8_t *tcp = eth + l4_off;
    uint16_t sport = get_be16(tcp + 0u);
    uint16_t dport = get_be16(tcp + 2u);
    uint8_t tcp_flags = tcp[13];
    size_t tcp_hlen = (size_t)((tcp[12] >> 4) & 0x0fu) * 4u;
    if ((tcp_flags & 0x02u) != 0u || sport == 8770u || dport == 8770u) {
      escalate = true;
    } else if (tcp_hlen >= 20u && len > l4_off + tcp_hlen && (ip6_plen == 0u || ip6_plen > tcp_hlen)) {
      if (len > NW_AWDL_ESCALATION_LARGE_LEN) escalate = true;
      else small_data = true;
    }
  } else if (next_hdr == 17u && len >= l4_off + 8u) {
    const uint8_t *udp = eth + l4_off;
    uint16_t sport = get_be16(udp + 0u);
    uint16_t dport = get_be16(udp + 2u);
    if (sport == 5353u || dport == 5353u) {
      escalate = true;
    } else if (len >= l4_off + 8u + 5u && ((udp[8] & 0xf0u) == 0xc0u)) {
      escalate = true;
    } else if ((eth[0] & 0x01u) == 0u && len > l4_off + 8u && (ip6_plen == 0u || ip6_plen > 8u)) {
      if (len > NW_AWDL_ESCALATION_LARGE_LEN) escalate = true;
      else small_data = true;
    }
  } else if (next_hdr == 58u && len >= l4_off + 4u) {
    /* Only explicit ICMPv6 Echo Request/Reply (128/129) escalates AWDL; ignore background
     * NDP/MLD (types 130..143 including NS/NA 135/136) so idle neighbor probes never wake AWDL. */
    uint8_t icmp_type = eth[l4_off];
    if (icmp_type == 128u || icmp_type == 129u) escalate = true;
  }

  if (!escalate && small_data && allow_small_burst) {
    if (proto->data_burst_win_ms == 0u || now_ms < proto->data_burst_win_ms ||
        (now_ms - proto->data_burst_win_ms) > NW_AWDL_ESCALATION_BURST_WIN_MS) {
      proto->data_burst_win_ms = now_ms;
      proto->data_burst_count = 1u;
    } else if (proto->data_burst_count < 255u) {
      proto->data_burst_count++;
    }
    if (proto->data_burst_count >= NW_AWDL_ESCALATION_BURST_PKTS) escalate = true;
  }

  if (escalate) {
    uint64_t until = now_ms + NW_AWDL_ESCALATION_HOLD_MS;
    if (until > proto->escalate_until_ms) proto->escalate_until_ms = until;
    struct nw_awdl_peer *peer = find_peer(proto, eth);
    if (!peer) peer = find_peer(proto, eth + 6u);
    if (peer) peer->escalate_until_ms = until;
    proto->stats.escalations++;
  }
  return escalate;
}

bool nw_awdl_proto_note_tx_eth(struct nw_awdl_proto *proto, const uint8_t *eth, size_t len, uint64_t now_ms) {
  return note_eth_escalation(proto, eth, len, now_ms, true);
}

bool nw_awdl_proto_note_rx_eth(struct nw_awdl_proto *proto, const uint8_t *eth, size_t len, uint64_t now_ms) {
  if (proto && eth && len >= 14u) {
    struct nw_awdl_peer *src = find_peer(proto, eth + 6u);
    if (src && now_ms > src->last_seen_ms) src->last_seen_ms = now_ms;
  }
  return note_eth_escalation(proto, eth, len, now_ms, false);
}

static struct nw_awdl_peer *find_or_alloc_peer(struct nw_awdl_proto *proto, const uint8_t mac[6], uint64_t now_ms) {
  struct nw_awdl_peer *existing = find_peer(proto, mac);
  if (existing) return existing;

  struct nw_awdl_peer *victim = NULL;
  for (size_t i = 0u; i < NW_AWDL_MAX_PEERS; ++i) {
    if (!proto->peers[i].in_use) {
      victim = &proto->peers[i];
      break;
    }
  }
  if (!victim) {
    victim = &proto->peers[0];
    for (size_t i = 1u; i < NW_AWDL_MAX_PEERS; ++i) {
      if (proto->peers[i].last_seen_ms < victim->last_seen_ms) victim = &proto->peers[i];
    }
    if (proto->peer_count > 0u) proto->peer_count--;
  }

  nw_memset(victim, 0, sizeof(*victim));
  victim->in_use = true;
  nw_memcpy(victim->mac, mac, 6u);
  nw_awdl_mac_to_ipv6_ll(mac, victim->ipv6_ll);
  victim->last_seen_ms = now_ms;
  proto->peer_count++;
  proto->stats.peers_added++;
  return victim;
}

static void parse_chanseq_body(struct nw_awdl_peer *peer, const uint8_t *v, size_t l) {
  if (l < 6u) return;
  uint8_t total_cnt = (uint8_t)(v[0] + 1u);
  uint8_t cnt = total_cnt > NW_AWDL_CHANSEQ_LEN ? NW_AWDL_CHANSEQ_LEN : total_cnt;
  uint8_t enc = v[1];
  if (enc == NW_AWDL_CHANSEQ_ENC_SIMPLE && l >= (size_t)(6u + cnt)) {
    nw_memset(peer->chanseq, 0, sizeof(peer->chanseq));
    nw_memcpy(peer->chanseq, v + 6u, cnt);
    peer->has_chanseq = true;
  } else if ((enc == NW_AWDL_CHANSEQ_ENC_LEGACY || enc == NW_AWDL_CHANSEQ_ENC_OPCLASS) &&
             l >= (size_t)(6u + cnt * 2u)) {
    nw_memset(peer->chanseq, 0, sizeof(peer->chanseq));
    for (uint8_t i = 0u; i < cnt; ++i) {
      peer->chanseq[i] = v[6u + (size_t)i * 2u];
    }
    peer->has_chanseq = true;
  }
}

static NW_AWDL_NOINLINE bool parse_peer_tlvs(struct nw_awdl_proto *proto, struct nw_awdl_peer *peer,
                                           const uint8_t *tlvs, size_t len) {
  size_t pos = 0u;
  bool got_v2_election = false;
  bool got_chanseq_tlv = false;
  bool got_sync = false;
  while (pos + NW_AWDL_TLV_HDR_LEN <= len) {
    uint8_t t = tlvs[pos];
    uint16_t l = get_le16(tlvs + pos + 1u);
    pos += NW_AWDL_TLV_HDR_LEN;
    if (l > len - pos) break;
    const uint8_t *v = tlvs + pos;

    switch (t) {
      case NW_AWDL_TLV_CHANSEQ:
        parse_chanseq_body(peer, v, l);
        got_chanseq_tlv = true;
        break;
      case NW_AWDL_TLV_SYNCPARAMS:
        if (l >= 33u) {
          peer->aw_seq = get_le16(v + 29u);
          peer->tx_down_tu = get_le16(v + 1u);
          peer->has_sync = true;
          got_sync = true;
          peer->last_next_ch = v[0];
          if (!peer->has_election) nw_memcpy(peer->election.master_addr, v + 21u, 6u);
        }
        if (l >= 39u && !got_chanseq_tlv) parse_chanseq_body(peer, v + 33u, l - 33u);
        break;
      case NW_AWDL_TLV_ELECTION:
        if (l >= 19u && !got_v2_election) {
          peer->election.flags = v[0];
          peer->election.id = get_le16(v + 1u);
          peer->election.dist_to_master = v[3];
          nw_memcpy(peer->election.master_addr, v + 5u, 6u);
          nw_memcpy(peer->election.sync_addr, peer->mac, 6u);
          peer->election.master_metric = get_le32(v + 11u);
          peer->election.self_metric = get_le32(v + 15u);
          peer->has_election = true;
        }
        break;
      case NW_AWDL_TLV_ELECTION_V2:
        if (l >= 32u) {
          nw_memcpy(peer->election.master_addr, v + 0u, 6u);
          nw_memcpy(peer->election.sync_addr, v + 6u, 6u);
          peer->election.master_counter = get_le32(v + 12u);
          peer->election.dist_to_master = (uint16_t)get_le32(v + 16u);
          peer->election.master_metric = get_le32(v + 20u);
          peer->election.self_metric = get_le32(v + 24u);
          peer->election.self_counter = l >= 40u ? get_le32(v + 36u) : get_le32(v + 28u);
          peer->has_election = true;
          got_v2_election = true;
        }
        break;
      case NW_AWDL_TLV_SERVICE_PARAMS:
        if (l >= NW_AWDL_SERVICE_PARAMS_MIN_VAL_LEN && l <= NW_AWDL_SERVICE_PARAMS_MAX_VAL_LEN) {
          peer->service_sui = get_le16(v + 3u);
          peer->service_bitmap = get_le32(v + 5u);
          peer->has_service_params = true;
        }
        break;
      case NW_AWDL_TLV_ENH_DATA_RATE_CAPS:
        if (l >= 7u) {
          peer->ht_caps = get_le16(v + 2u);
          peer->ht_mcs_mask[0] = v[5];
          peer->ht_mcs_mask[1] = v[6];
          peer->has_ht_caps = true;
          uint8_t nss = (v[6] != 0u) ? 2u : 1u;
          if (nss > peer->max_nss) peer->max_nss = nss;
        }
        break;
      case NW_AWDL_TLV_VHT_CAPS:
        if (l >= NW_AWDL_VHT_CAPS_LEN) {
          peer->vht_caps = get_le32(v + 2u);
          peer->vht_rx_mcs = get_le16(v + 6u);
          peer->vht_tx_mcs = get_le16(v + 10u);
          peer->has_vht_caps = true;
          peer->supports_80mhz = true;
          uint8_t nss = ((peer->vht_rx_mcs & 0x000cu) != 0x000cu) ? 2u : 1u;
          if (nss > peer->max_nss) peer->max_nss = nss;
        }
        break;
      case NW_AWDL_TLV_DATA_PATH_STATE:
        if (proto) {
          proto->stats.last_dp_tlv_len = l;
          size_t copy_n = l < sizeof(proto->stats.last_dp_tlv) ? (size_t)l : sizeof(proto->stats.last_dp_tlv);
          nw_memset(proto->stats.last_dp_tlv, 0, sizeof(proto->stats.last_dp_tlv));
          if (copy_n > 0u) nw_memcpy(proto->stats.last_dp_tlv, v, copy_n);
        }
        if (l >= 7u) {
          if (v[2] >= 'A' && v[2] <= 'Z' && v[3] >= 'A' && v[3] <= 'Z') {
            peer->country_code[0] = (char)v[2];
            peer->country_code[1] = (char)v[3];
          }
          peer->social_channel_map = get_le16(v + 5u);
        }
        break;
      case NW_AWDL_TLV_VERSION:
        if (l >= 2u) {
          peer->version = v[0];
          peer->devclass = v[1];
        }
        break;
      default:
        /* Rate-limited telemetry for unknown high-numbered TLVs (e.g. Apple N1 HE/EHT probe). */
        if (proto && t >= 0x19u) {
          proto->stats.unknown_tlv_count++;
          if (proto->stats.unknown_tlv_count <= 32u || (proto->stats.unknown_tlv_count & 63u) == 0u) {
            proto->stats.last_unknown_tlv_type = t;
            proto->stats.last_unknown_tlv_len = l;
            size_t copy_n = l < sizeof(proto->stats.last_unknown_tlv_sample)
                              ? (size_t)l : sizeof(proto->stats.last_unknown_tlv_sample);
            nw_memset(proto->stats.last_unknown_tlv_sample, 0, sizeof(proto->stats.last_unknown_tlv_sample));
            if (copy_n > 0u) nw_memcpy(proto->stats.last_unknown_tlv_sample, v, copy_n);
          }
        }
        break;
    }
    pos += l;
  }
  return got_sync;
}

static void note_rx_alignment(struct nw_awdl_proto *proto, const struct nw_awdl_peer *peer,
                              const struct nw_awdl_rx_meta *meta) {
  if (!peer->has_chanseq || meta->rx_ts_us == 0u) return;
  uint8_t ch = nw_awdl_freq_to_chan(meta->freq_mhz);
  if (ch == 0u) return;
  uint8_t s = nw_awdl_proto_slot_at(proto, meta->rx_ts_us);
  for (int k = -2; k <= 2; ++k) {
    uint8_t idx = (uint8_t)(((int)s + (int)NW_AWDL_CHANSEQ_LEN + k) % (int)NW_AWDL_CHANSEQ_LEN);
    if (peer->chanseq[idx] == ch) proto->stats.rx_align[k + 2]++;
  }
  proto->stats.rx_align_n++;
  uint32_t q = nw_awdl_proto_slot_offset_us(proto, meta->rx_ts_us) / NW_AWDL_AW_US;
  if (q < 4u) proto->stats.rx_slotq[q]++;
}

static NW_AWDL_NOINLINE void adopt_master_chanseq(struct nw_awdl_proto *proto, const struct nw_awdl_peer *best_peer) {
  uint8_t adopted_active[NW_AWDL_CHANSEQ_LEN];
  uint8_t adopted_idle[NW_AWDL_CHANSEQ_LEN];
  nw_memset(adopted_active, 0, sizeof(adopted_active));
  nw_memset(adopted_idle, 0, sizeof(adopted_idle));
  uint8_t active_used = 0u;
  uint8_t idle_used = 0u;
  uint32_t pref_5g = 0u;
  uint8_t reg_5g = country_primary_5g_channel(proto);

  uint8_t slot0_fill = 0u;
  for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
    uint8_t ch = best_peer->chanseq[i];
    uint32_t freq = ch ? nw_awdl_chan_to_freq(ch) : 0u;
    if (freq == 0u || !nw_awdl_is_supported_channel(freq) || !is_country_social_channel(proto, ch)) continue;
    if (freq >= 5180u) {
      slot0_fill = ch;
      break;
    }
    if (slot0_fill == 0u) slot0_fill = ch;
  }
  if (slot0_fill == 0u) slot0_fill = reg_5g;

  for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
    uint8_t ch = best_peer->chanseq[i];
    uint32_t freq = ch ? nw_awdl_chan_to_freq(ch) : 0u;
    if (freq == 0u || !nw_awdl_is_supported_channel(freq) || !is_country_social_channel(proto, ch)) {
      if (i != 0u || slot0_fill == 0u) continue;
      ch = slot0_fill;
      freq = nw_awdl_chan_to_freq(ch);
    }
    if (freq >= 5180u && pref_5g == 0u) pref_5g = freq;
    if (active_used < 12u) {
      adopted_active[i] = ch;
      active_used++;
    }
  }

  bool has_ch6_master = false;
  bool has_5g_master = false;
  for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
    if (adopted_active[i] == 6u) has_ch6_master = true;
    if (adopted_active[i] != 0u && adopted_active[i] != 6u) has_5g_master = true;
  }
  if (!has_ch6_master && adopted_active[8] == 0u && active_used < 12u) {
    adopted_active[8] = 6u;
    active_used++;
  }
  if (!has_5g_master && reg_5g != 0u) {
    if (adopted_active[0] == 0u && active_used < 12u) { adopted_active[0] = reg_5g; active_used++; }
    if (adopted_active[2] == 0u && active_used < 12u) { adopted_active[2] = reg_5g; active_used++; }
    if (adopted_active[10] == 0u && active_used < 12u) { adopted_active[10] = reg_5g; active_used++; }
    if (pref_5g == 0u) pref_5g = nw_awdl_chan_to_freq(reg_5g);
  } else if (adopted_active[2] == 0u && adopted_active[10] == 0u && reg_5g != 0u && active_used + 2u <= 12u) {
    adopted_active[2] = reg_5g;
    adopted_active[10] = reg_5g;
    active_used += 2u;
  }

  static const uint8_t kCanonicalIdleSlots[4] = {0u, 2u, 8u, 10u};
  for (size_t k = 0u; k < 4u && idle_used < 4u; ++k) {
    uint8_t s = kCanonicalIdleSlots[k];
    uint8_t ch = best_peer->chanseq[s];
    uint32_t freq = ch ? nw_awdl_chan_to_freq(ch) : 0u;
    if (freq != 0u && nw_awdl_is_supported_channel(freq) && is_country_social_channel(proto, ch)) {
      adopted_idle[s] = ch;
      idle_used++;
    } else if (s == 0u && slot0_fill != 0u) {
      adopted_idle[0] = slot0_fill;
      idle_used++;
    }
  }
  static const uint8_t kQuarterFallback[2] = {4u, 12u};
  for (size_t k = 0u; k < 2u && idle_used < 4u; ++k) {
    uint8_t s = kQuarterFallback[k];
    if (adopted_idle[s] != 0u) continue;
    uint8_t ch = best_peer->chanseq[s];
    uint32_t freq = ch ? nw_awdl_chan_to_freq(ch) : 0u;
    if (freq != 0u && nw_awdl_is_supported_channel(freq) && is_country_social_channel(proto, ch)) {
      adopted_idle[s] = ch;
      idle_used++;
    }
  }
  for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN && idle_used < 4u; ++i) {
    if (adopted_idle[i] != 0u) continue;
    uint8_t ch = best_peer->chanseq[i];
    uint32_t freq = ch ? nw_awdl_chan_to_freq(ch) : 0u;
    if (freq != 0u && nw_awdl_is_supported_channel(freq) && is_country_social_channel(proto, ch)) {
      adopted_idle[i] = ch;
      idle_used++;
    }
  }

  bool idle_has_ch6 = false;
  bool idle_has_5g = false;
  for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
    if (adopted_idle[i] == 6u) idle_has_ch6 = true;
    if (adopted_idle[i] != 0u && adopted_idle[i] != 6u) idle_has_5g = true;
  }
  if (!idle_has_ch6 && adopted_idle[8] == 0u) {
    if (idle_used >= 4u) {
      for (size_t i = NW_AWDL_CHANSEQ_LEN; i > 0u; --i) {
        size_t idx = i - 1u;
        if (idx == 0u || idx == 2u || idx == 8u || idx == 10u) continue;
        if (adopted_idle[idx] != 0u) {
          adopted_idle[idx] = 0u;
          idle_used--;
          break;
        }
      }
    }
    if (idle_used < 4u) {
      adopted_idle[8] = 6u;
      idle_used++;
    }
  }
  if (reg_5g != 0u && (!idle_has_5g || (adopted_idle[2] == 0u && adopted_idle[10] == 0u))) {
    if (adopted_idle[2] == 0u && idle_used < 4u) { adopted_idle[2] = reg_5g; idle_used++; }
    if (adopted_idle[10] == 0u && idle_used < 4u) { adopted_idle[10] = reg_5g; idle_used++; }
  }
  if (active_used > 0u) {
    nw_memcpy(proto->active_chanseq, adopted_active, sizeof(adopted_active));
    if (idle_used > 0u) nw_memcpy(proto->idle_chanseq, adopted_idle, sizeof(adopted_idle));
    if (pref_5g != 0u) proto->preferred_5g_freq_mhz = pref_5g;
  }
}

NW_AWDL_NOINLINE void nw_awdl_proto_recompute_election(struct nw_awdl_proto *proto, uint64_t now_ms) {
  if (!proto) return;

  struct nw_awdl_election_state best;
  nw_memset(&best, 0, sizeof(best));
  best.dist_to_master = 0u;
  nw_memcpy(best.master_addr, proto->self_mac, 6u);
  nw_memcpy(best.sync_addr, proto->self_mac, 6u);
  best.master_counter = proto->election.self_counter;
  best.self_counter = proto->election.self_counter;
  best.master_metric = proto->election.self_metric;
  best.self_metric = proto->election.self_metric;

  const struct nw_awdl_peer *best_peer = NULL;
  for (size_t i = 0u; i < NW_AWDL_MAX_PEERS; ++i) {
    const struct nw_awdl_peer *p = &proto->peers[i];
    if (!p->in_use || !p->has_election) continue;
    if (p->rssi_dbm < NW_AWDL_SYNC_MIN_RSSI_DBM) continue;
    if (!nw_p2p_mac_is_valid_unicast(p->election.master_addr)) continue;

    struct nw_awdl_election_state cand = p->election;
    cand.dist_to_master = (uint16_t)(p->election.dist_to_master + 1u);
    nw_memcpy(cand.sync_addr, p->mac, 6u);
    cand.self_counter = proto->election.self_counter;
    cand.self_metric = proto->election.self_metric;

    int cmp = nw_awdl_election_compare(&cand, &best);
    if (cmp > 0 || (cmp == 0 && cand.dist_to_master < best.dist_to_master)) {
      best = cand;
      best_peer = p;
    }
  }

  bool master_changed = nw_memcmp(proto->election.master_addr, best.master_addr, 6u) != 0;
  bool parent_changed = master_changed ||
                        nw_memcmp(proto->election.sync_addr, best.sync_addr, 6u) != 0;
  if (parent_changed) proto->stats.elections_changed++;
  if (master_changed) proto->has_master_sync = false;
  proto->election = best;

  if (best_peer) {
    if (best_peer->has_sync) {
      uint32_t raw_delay_us = (uint32_t)(best_peer->last_sync_phy_tx_us - best_peer->last_sync_target_tx_us);
      uint64_t delay_us = (uint64_t)raw_delay_us;
      bool delay_clamped = false;
      if (delay_us > NW_AWDL_MAX_VALID_TX_DELAY_US) {
        delay_us = 0u;
        delay_clamped = true;
      }
      uint64_t target_us = best_peer->last_sync_rx_ts_us >= delay_us ? best_peer->last_sync_rx_ts_us - delay_us : 0u;
      uint64_t down_us = (uint64_t)best_peer->tx_down_tu * 1024u;
      if (down_us > NW_AWDL_SLOT_US) down_us = NW_AWDL_SLOT_US;
      uint64_t slot_start_us = target_us + down_us >= NW_AWDL_SLOT_US ? target_us + down_us - NW_AWDL_SLOT_US : 0u;
      uint64_t aw_start_us = slot_start_us + (uint64_t)(best_peer->aw_seq % NW_AWDL_SLOT_AWS) * NW_AWDL_AW_US;
      int64_t our_pos = (int64_t)proto->aw_base * (int64_t)NW_AWDL_AW_US +
                        ((int64_t)aw_start_us - (int64_t)proto->aw_epoch_us);
      int64_t their_pos = (int64_t)best_peer->aw_seq * (int64_t)NW_AWDL_AW_US;
      const int64_t wrap = (int64_t)65536 * (int64_t)NW_AWDL_AW_US;
      int64_t diff = (our_pos - their_pos) % wrap;
      if (diff < 0) diff += wrap;
      if (diff > wrap / 2) diff -= wrap;

      bool fresh = best_peer->last_sync_seq > proto->last_diff_sync_seq;
      const int64_t hyst = (int64_t)NW_AWDL_RESYNC_HYSTERESIS_US;
      if (master_changed || !proto->has_master_sync) {
        proto->last_diff_rx_ts_us = best_peer->last_sync_rx_ts_us;
        proto->last_diff_sync_seq = best_peer->last_sync_seq;
        proto->has_master_sync = true;
        proto->aw_epoch_us = aw_start_us;
        proto->aw_base = best_peer->aw_seq;
        proto->ahead_win_n = 0u;
        proto->lag_win_n = 0u;
        proto->stats.last_sync_delay_us = raw_delay_us;
        if (raw_delay_us > proto->stats.max_sync_delay_us) proto->stats.max_sync_delay_us = raw_delay_us;
        if (delay_clamped) proto->stats.sync_delay_clamped++;
        proto->stats.resync_count++;
      } else if (fresh) {
        proto->last_diff_rx_ts_us = best_peer->last_sync_rx_ts_us;
        proto->last_diff_sync_seq = best_peer->last_sync_seq;
        proto->stats.last_sync_delay_us = raw_delay_us;
        if (raw_delay_us > proto->stats.max_sync_delay_us) proto->stats.max_sync_delay_us = raw_delay_us;
        if (delay_clamped) proto->stats.sync_delay_clamped++;
        uint64_t mag64 = (uint64_t)(diff < 0 ? -diff : diff);
        if (mag64 > (uint64_t)NW_AWDL_MAX_SAME_MASTER_DIFF_US) {
          proto->stats.resync_suppressed++;
        } else {
          uint32_t mag = (uint32_t)mag64;
          proto->stats.resync_last_diff_us = (int32_t)diff;
          if (mag > proto->stats.resync_max_abs_us) proto->stats.resync_max_abs_us = mag;
          if (mag > 8192u) proto->stats.resync_over_8ms++;
          if (diff < -hyst) {
            proto->ahead_win_n = 0u;
            if (diff < -(int64_t)NW_AWDL_AW_US) {
              if (proto->lag_win_n < 0xffffu) proto->lag_win_n++;
              if (proto->lag_win_n >= 2u) {
                proto->aw_epoch_us = aw_start_us;
                proto->aw_base = best_peer->aw_seq;
                proto->lag_win_n = 0u;
                proto->stats.resync_count++;
              } else {
                proto->stats.resync_suppressed++;
              }
            } else {
              proto->aw_epoch_us = aw_start_us;
              proto->aw_base = best_peer->aw_seq;
              proto->lag_win_n = 0u;
              proto->stats.resync_count++;
            }
          } else if (diff > hyst) {
            proto->lag_win_n = 0u;
            proto->stats.resync_late_held++;
            if (proto->ahead_win_n == 0u) {
              proto->ahead_win_start_ms = now_ms;
              proto->ahead_win_min_us = mag;
            } else if (mag < proto->ahead_win_min_us) {
              proto->ahead_win_min_us = mag;
            }
            if (proto->ahead_win_n < 0xffffu) proto->ahead_win_n++;
            if (proto->ahead_win_n >= NW_AWDL_RESYNC_AHEAD_MIN_FRAMES && now_ms >= proto->ahead_win_start_ms &&
                now_ms - proto->ahead_win_start_ms >= NW_AWDL_RESYNC_AHEAD_WINDOW_MS) {
              proto->aw_epoch_us += proto->ahead_win_min_us;
              proto->ahead_win_n = 0u;
              proto->stats.resync_count++;
              proto->stats.resync_ahead_shift++;
            }
          } else {
            proto->ahead_win_n = 0u;
            proto->lag_win_n = 0u;
            proto->stats.resync_suppressed++;
          }
        }
      }
    }

    if (proto->country_code[0] == 'X' && proto->country_code[1] == 'X' &&
        best_peer->country_code[0] >= 'A' && best_peer->country_code[0] <= 'Z' &&
        best_peer->country_code[1] >= 'A' && best_peer->country_code[1] <= 'Z' &&
        !(best_peer->country_code[0] == 'X' && best_peer->country_code[1] == 'X')) {
      proto->country_code[0] = best_peer->country_code[0];
      proto->country_code[1] = best_peer->country_code[1];
    }

    if (best_peer->has_chanseq) {
      adopt_master_chanseq(proto, best_peer);
    }
  } else if (parent_changed) {
    proto->has_master_sync = false;
    proto->ahead_win_n = 0u;
    proto->lag_win_n = 0u;
    if (proto->custom_chanseq) {
      nw_memcpy(proto->idle_chanseq, proto->configured_idle_chanseq, sizeof(proto->idle_chanseq));
      nw_memcpy(proto->active_chanseq, proto->configured_active_chanseq, sizeof(proto->active_chanseq));
      if (proto->configured_5g_freq_mhz != 0u) proto->preferred_5g_freq_mhz = proto->configured_5g_freq_mhz;
    } else {
      reset_default_schedules(proto);
    }
  }
}

NW_AWDL_NOINLINE int nw_awdl_proto_ingest_rx(struct nw_awdl_proto *proto, const struct nw_awdl_rx_meta *meta,
                                             const uint8_t *frame, size_t len, uint64_t now_ms) {
  if (!proto || !proto->enabled || !meta || !frame) return -1;
  if ((size_t)meta->tlv_offset + (size_t)meta->tlv_len > len) {
    proto->stats.rx_malformed++;
    return -1;
  }
  if (nw_memcmp(meta->sa, proto->self_mac, 6u) == 0) return 0;

  if (meta->awdl_subtype == NW_AWDL_SUBTYPE_PSF) proto->stats.rx_psf++;
  else if (meta->awdl_subtype == NW_AWDL_SUBTYPE_MIF) proto->stats.rx_mif++;
  else proto->stats.rx_action++;

  struct nw_awdl_peer *peer = find_or_alloc_peer(proto, meta->sa, now_ms);
  peer->rssi_dbm = meta->rssi_dbm;
  peer->last_freq_mhz = meta->freq_mhz;
  peer->last_seen_ms = now_ms;
  peer->last_rx_ts_us = meta->rx_ts_us;
  peer->last_phy_tx_us = meta->phy_tx_time_us;
  peer->last_target_tx_us = meta->target_tx_time_us;
  bool got_sync = parse_peer_tlvs(proto, peer, frame + meta->tlv_offset, meta->tlv_len);
  if (got_sync) {
    peer->last_sync_seq = ++proto->sync_rx_seq;
    peer->last_sync_rx_ts_us = meta->rx_ts_us;
    peer->last_sync_phy_tx_us = meta->phy_tx_time_us;
    peer->last_sync_target_tx_us = meta->target_tx_time_us;
  }
  note_rx_alignment(proto, peer, meta);
  if (got_sync) {
    uint16_t next_aw = (uint16_t)(peer->aw_seq + 1u);
    proto->stats.last_rx_aw_seq = peer->aw_seq;
    proto->stats.last_rx_tx_down = peer->tx_down_tu;
    proto->stats.last_rx_next_ch = peer->last_next_ch;
    proto->stats.last_rx_c4 = peer->has_chanseq ? peer->chanseq[(next_aw / NW_AWDL_SLOT_AWS) % NW_AWDL_CHANSEQ_LEN] : 0u;
    proto->stats.last_rx_c1 = peer->has_chanseq ? peer->chanseq[next_aw % NW_AWDL_CHANSEQ_LEN] : 0u;
  }

  nw_awdl_proto_recompute_election(proto, now_ms);
  if (peer->has_sync) {
    uint32_t f = nw_awdl_proto_current_freq_mhz(proto, now_ms);
    proto->stats.last_rx_our_ch = f ? nw_awdl_freq_to_chan(f) : 0u;
  }
  return 0;
}

uint32_t nw_awdl_proto_expire_peers(struct nw_awdl_proto *proto, uint64_t now_ms) {
  if (!proto) return 0u;
  uint32_t expired = 0u;
  for (size_t i = 0u; i < NW_AWDL_MAX_PEERS; ++i) {
    if (!proto->peers[i].in_use) continue;
    if (now_ms >= proto->peers[i].last_seen_ms &&
        (now_ms - proto->peers[i].last_seen_ms) >= NW_AWDL_PEER_EXPIRY_MS) {
      nw_memset(&proto->peers[i], 0, sizeof(proto->peers[i]));
      if (proto->peer_count > 0u) proto->peer_count--;
      proto->stats.peers_expired++;
      expired++;
    }
  }
  if (expired > 0u) nw_awdl_proto_recompute_election(proto, now_ms);
  return expired;
}

enum nw_awdl_sync_kind nw_awdl_proto_sync_due(const struct nw_awdl_proto *proto, uint64_t now_ms) {
  if (!proto || !proto->enabled || !proto->sync_enabled) return NW_AWDL_SYNC_NONE;
  const bool psf_due = (proto->last_psf_ms == 0u || now_ms >= proto->last_psf_ms + NW_AWDL_PSF_PERIOD_MS);
  if (psf_due) return NW_AWDL_SYNC_PSF;
  const bool fast_mif = nw_awdl_proto_is_master(proto) || nw_awdl_proto_is_escalated(proto, now_ms);
  const uint32_t mif_period = fast_mif ? NW_AWDL_MIF_PERIOD_MS : NW_AWDL_SLAVE_MIF_PERIOD_MS;
  const bool mif_due = (proto->last_mif_ms == 0u || now_ms >= proto->last_mif_ms + mif_period);
  if (mif_due) return NW_AWDL_SYNC_MIF;
  return NW_AWDL_SYNC_NONE;
}

/* ---- Sync Action Frame Builder (110ms PSF / 16ms MIF) ---- */

static int append_tlv(uint8_t *buf, size_t cap, size_t *pos, uint8_t type, const uint8_t *val, uint16_t len) {
  if (*pos + NW_AWDL_TLV_HDR_LEN + len > cap) return -1;
  buf[*pos] = type;
  put_le16(buf + *pos + 1u, len);
  if (len > 0u && val) nw_memcpy(buf + *pos + NW_AWDL_TLV_HDR_LEN, val, len);
  *pos += NW_AWDL_TLV_HDR_LEN + len;
  return 0;
}

static bool tlvs_find_type(const uint8_t *tlvs, size_t len, uint8_t target_type,
                           const uint8_t **out_rec, size_t *out_rec_len) {
  size_t pos = 0u;
  while (pos + NW_AWDL_TLV_HDR_LEN <= len) {
    uint8_t t = tlvs[pos];
    uint16_t l = get_le16(tlvs + pos + 1u);
    size_t rlen = NW_AWDL_TLV_HDR_LEN + (size_t)l;
    if (rlen > len - pos) break;
    if (t == target_type) {
      if (out_rec) *out_rec = tlvs + pos;
      if (out_rec_len) *out_rec_len = rlen;
      return true;
    }
    pos += rlen;
  }
  return false;
}

static void encode_chanseq_body(const uint8_t seq[NW_AWDL_CHANSEQ_LEN], bool use_vht80_opclass,
                                uint8_t out[6u + NW_AWDL_CHANSEQ_LEN * 2u]) {
  nw_memset(out, 0, 6u + NW_AWDL_CHANSEQ_LEN * 2u);
  out[0] = (uint8_t)(NW_AWDL_CHANSEQ_LEN - 1u);
  out[1] = NW_AWDL_CHANSEQ_ENC_OPCLASS;
  out[2] = 0u;
  out[3] = 3u;
  put_le16(out + 4u, 0xffffu);
  for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
    uint8_t ch = seq[i];
    out[6u + i * 2u] = ch;
    uint32_t freq = ch ? nw_awdl_chan_to_freq(ch) : 0u;
    uint8_t opc = 0u;
    if (freq >= 5000u && use_vht80_opclass) {
      opc = NW_AWDL_OPCLASS_80MHZ;
    } else if (freq != 0u) {
      opc = nw_awdl_freq_to_opclass(freq);
    }
    out[6u + i * 2u + 1u] = opc;
  }
}

int nw_awdl_build_vht_caps_tlv(uint8_t out_val[NW_AWDL_VHT_CAPS_LEN]) {
  if (!out_val) return -1;
  nw_memset(out_val, 0, NW_AWDL_VHT_CAPS_LEN);
  /* IEEE 802.11 VHT Capabilities IE header: Element ID 191 (0xBF), Length 12 (0x0C). */
  out_val[0] = 0xbfu;
  out_val[1] = 0x0cu;
  put_le32(out_val + 2u, NW_AWDL_VHT_CAPS_INFO_2SS);
  put_le16(out_val + 6u, NW_AWDL_VHT_MCS_MAP_2SS_MCS9);
  put_le16(out_val + 8u, NW_AWDL_VHT_MAX_RATE_867);
  put_le16(out_val + 10u, NW_AWDL_VHT_MCS_MAP_2SS_MCS9);
  put_le16(out_val + 12u, NW_AWDL_VHT_MAX_RATE_867);
  return 0;
}

void nw_awdl_proto_set_vht80(struct nw_awdl_proto *proto, bool advertise_vht80) {
  if (!proto) return;
  proto->advertise_vht80 = advertise_vht80;
}

void nw_awdl_proto_set_hwdp_chan(struct nw_awdl_proto *proto, uint8_t chan) {
  if (!proto) return;
  proto->hwdp_chan = chan;
  proto->hwdp_chan_mode = 0u;
}

void nw_awdl_proto_set_hwdp_chan_mode(struct nw_awdl_proto *proto, uint8_t chan, uint8_t mode) {
  if (!proto) return;
  proto->hwdp_chan = chan;
  proto->hwdp_chan_mode = mode;
}

void nw_awdl_proto_set_infra_info(struct nw_awdl_proto *proto, bool enabled, const uint8_t bssid[6], uint16_t chan) {
  if (!proto) return;
  proto->infra_dp_enabled = enabled && bssid != NULL && chan != 0u;
  if (proto->infra_dp_enabled) {
    nw_memcpy(proto->infra_bssid, bssid, 6u);
    proto->infra_chan = chan;
  } else {
    nw_memset(proto->infra_bssid, 0, sizeof(proto->infra_bssid));
    proto->infra_chan = 0u;
  }
}

void nw_awdl_proto_set_infra_dp_flags(struct nw_awdl_proto *proto, uint16_t flags) {
  if (!proto) return;
  proto->infra_dp_flags = flags;
}

void nw_awdl_proto_set_fast_mode(struct nw_awdl_proto *proto, bool fast_mode, bool suppress_ch6_active) {
  if (!proto) return;
  proto->fast_mode = fast_mode;
  proto->suppress_ch6_active = suppress_ch6_active;
  if (!proto->custom_chanseq) reset_default_schedules(proto);
}

const struct nw_awdl_peer *nw_awdl_proto_find_peer(const struct nw_awdl_proto *proto, const uint8_t mac[6]) {
  if (!proto || !mac) return NULL;
  for (size_t i = 0u; i < NW_AWDL_MAX_PEERS; ++i) {
    if (proto->peers[i].in_use && nw_memcmp(proto->peers[i].mac, mac, 6u) == 0) return &proto->peers[i];
  }
  return NULL;
}

uint32_t nw_awdl_proto_peer_best_5g_freq_mhz(const struct nw_awdl_proto *proto, const uint8_t mac[6]) {
  const struct nw_awdl_peer *p = nw_awdl_proto_find_peer(proto, mac);
  if (!p || !p->has_chanseq) return 0u;
  uint8_t best_ch = 0u;
  uint8_t best_cnt = 0u;
  for (size_t i = 0u; i < NW_AWDL_CHANSEQ_LEN; ++i) {
    uint8_t ch = p->chanseq[i];
    uint32_t f = ch ? nw_awdl_chan_to_freq(ch) : 0u;
    if (f < 5180u || !nw_awdl_is_supported_channel(f)) continue;
    uint8_t cnt = 0u;
    for (size_t j = 0u; j < NW_AWDL_CHANSEQ_LEN; ++j) {
      if (p->chanseq[j] == ch) ++cnt;
    }
    if (cnt > best_cnt) {
      best_cnt = cnt;
      best_ch = ch;
    }
  }
  return (best_ch && best_cnt >= 8u) ? nw_awdl_chan_to_freq(best_ch) : 0u;
}

static NW_AWDL_NOINLINE int append_core_tlvs(struct nw_awdl_proto *proto, uint8_t subtype, uint64_t now_us,
                                             uint8_t *tlvs, size_t tlv_cap, size_t *tlen_io) {
  uint64_t now_ms = now_us / 1000ULL;
  size_t tlen = *tlen_io;
  uint8_t hwdp_seq[NW_AWDL_CHANSEQ_LEN];
  const uint8_t *seq = nw_awdl_proto_is_escalated(proto, now_ms) ? proto->active_chanseq : proto->idle_chanseq;
  uint8_t master_ch = nw_awdl_proto_master_channel(proto);
  if (proto->advertise_vht80) {
    uint8_t p5 = proto->hwdp_chan ? proto->hwdp_chan : country_primary_5g_channel(proto);
    nw_memset(hwdp_seq, p5, sizeof(hwdp_seq));
    if (proto->hwdp_chan_mode == 1u) {
      /* Social-preserving data schedule: keep slot 0 on social 5 GHz and slot 8 on ch 6, all other 14 slots on p5. */
      hwdp_seq[0] = country_primary_5g_channel(proto);
      hwdp_seq[8] = 6u;
    } else if (proto->hwdp_chan_mode == 2u && proto->hwdp_chan != 0u) {
      master_ch = proto->hwdp_chan;
    }
    seq = hwdp_seq;
  }

  /* 1. SyncParams (0x04, 71B) + 2. ChanSeq (0x12, 38B) */
  uint8_t sync_v[33u + 6u + NW_AWDL_CHANSEQ_LEN * 2u];
  nw_memset(sync_v, 0, sizeof(sync_v));
  uint8_t *cs_v = sync_v + 33u;
  encode_chanseq_body(seq, proto->advertise_vht80, cs_v);

  uint64_t cur_aw = nw_awdl_proto_aw_index(proto, now_us);
  uint64_t into_aw_us = (now_us >= proto->aw_epoch_us ? now_us - proto->aw_epoch_us : 0u) % NW_AWDL_AW_US;
  uint64_t into_slot_us = (cur_aw % NW_AWDL_SLOT_AWS) * NW_AWDL_AW_US + into_aw_us;
  uint16_t tx_down = (uint16_t)((NW_AWDL_SLOT_US - into_slot_us + 1023u) / 1024u);
  uint8_t next_ch = seq[((cur_aw / NW_AWDL_SLOT_AWS) + 1u) % NW_AWDL_CHANSEQ_LEN];
  proto->aw_seq = (uint16_t)cur_aw;

  sync_v[0] = next_ch ? next_ch : master_ch;
  put_le16(sync_v + 1u, tx_down);
  sync_v[3] = master_ch;
  sync_v[4] = 0u;
  put_le16(sync_v + 5u, NW_AWDL_AW_PERIOD_TU);
  put_le16(sync_v + 7u, 110u);
  put_le16(sync_v + 9u, 0x1800u);
  put_le16(sync_v + 11u, NW_AWDL_AW_PERIOD_TU);
  put_le16(sync_v + 13u, NW_AWDL_AW_PERIOD_TU);
  put_le16(sync_v + 15u, NW_AWDL_AW_PERIOD_TU);
  sync_v[17] = 3u;
  sync_v[18] = 3u;
  sync_v[19] = 3u;
  sync_v[20] = 3u;
  nw_memcpy(sync_v + 21u, proto->election.master_addr, 6u);
  sync_v[27] = proto->presence_mode;
  sync_v[28] = 0u;
  put_le16(sync_v + 29u, proto->aw_seq);
  put_le16(sync_v + 31u, 0u);
  if (append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_SYNCPARAMS, sync_v, (uint16_t)sizeof(sync_v)) != 0) return -1;

  if (!(proto->omit_mask & NW_AWDL_OMIT_CHANSEQ) &&
      append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_CHANSEQ, cs_v, 38u) != 0) return -1;

  /* 3. Election v1 (0x05, 21B) */
  if (!(proto->omit_mask & NW_AWDL_OMIT_ELECTION)) {
    uint8_t el1[21];
    nw_memset(el1, 0, sizeof(el1));
    el1[0] = proto->election.flags;
    put_le16(el1 + 1u, proto->election.id);
    el1[3] = (uint8_t)(proto->election.dist_to_master & 0xffu);
    nw_memcpy(el1 + 5u, proto->election.master_addr, 6u);
    put_le32(el1 + 11u, proto->election.master_metric);
    put_le32(el1 + 15u, proto->election.self_metric);
    if (append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_ELECTION, el1, sizeof(el1)) != 0) return -1;
  }

  /* 4. Election v2 (0x18, 40B) */
  if (!(proto->omit_mask & NW_AWDL_OMIT_ELECTION_V2)) {
    uint8_t el2[40];
    nw_memset(el2, 0, sizeof(el2));
    nw_memcpy(el2 + 0u, proto->election.master_addr, 6u);
    nw_memcpy(el2 + 6u, proto->election.sync_addr, 6u);
    put_le32(el2 + 12u, proto->election.master_counter);
    put_le32(el2 + 16u, (uint32_t)proto->election.dist_to_master);
    put_le32(el2 + 20u, proto->election.master_metric);
    put_le32(el2 + 24u, proto->election.self_metric);
    put_le32(el2 + 36u, proto->election.self_counter);
    if (append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_ELECTION_V2, el2, sizeof(el2)) != 0) return -1;
  }

  /* 5. Data Path State (0x0C, 13B base or 23B matching macOS 27.3 live wire layout when infra_dp_enabled):
   *    base (0x0b22, 13B): flags(2) | cc(3) | social(2) | awdl_addr(6)
   *    infra (0x0b23, 23B): flags(2) | cc(3) | social(2) | infra_bssid(6=0s) | infra_ch(2) | awdl_addr(6) | ext(2=0x0004)
   */
  if (!(proto->omit_mask & NW_AWDL_OMIT_DATA_PATH)) {
    uint8_t dp[24];
    nw_memset(dp, 0, sizeof(dp));
    const bool use_infra = proto->infra_dp_enabled && proto->infra_chan != 0u;
    const bool ext24 = use_infra && (proto->infra_dp_flags == 0x9f23u);
    uint16_t dp_flags = use_infra ? (proto->infra_dp_flags ? proto->infra_dp_flags : 0x0b23u) : 0x0b22u;
    put_le16(dp + 0u, dp_flags);
    dp[2] = (uint8_t)proto->country_code[0];
    dp[3] = (uint8_t)proto->country_code[1];
    dp[4] = 0u;
    uint16_t social_map = is_country_cn(proto->country_code) ? 0x0005u
                        : (is_country_ch44_primary_only(proto->country_code) ? 0x0003u : 0x0007u);
    put_le16(dp + 5u, social_map);
    uint16_t dp_len = 13u;
    if (use_infra) {
      /* bytes 7..12 = zeroed infra_bssid (matches macOS 27.3 privacy-masked DataPathState TLV),
       * bytes 13..14 = infra_chan (LE16, e.g. 0x0024 for ch 36), bytes 15..20 = self_mac, bytes 21..22 = 0x0004. */
      put_le16(dp + 13u, proto->infra_chan);
      nw_memcpy(dp + 15u, proto->self_mac, 6u);
      put_le16(dp + 21u, 0x0004u);
      dp_len = ext24 ? 24u : 23u;
    } else {
      nw_memcpy(dp + 7u, proto->self_mac, 6u);
    }
    if (append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_DATA_PATH_STATE, dp, dp_len) != 0) return -1;
  }

  /* 5b. Enhanced Data Rate / HT Capabilities (0x07, 20B) — real 2SS HT capabilities (0x006e, MCS 0..15) */
  if (!(proto->omit_mask & NW_AWDL_OMIT_HT_CAPS)) {
    uint8_t ht[20];
    nw_memset(ht, 0, sizeof(ht));
    put_le16(ht + 2u, NW_AWDL_HT_CAPS_2SS);
    ht[4] = 0x1bu;  /* AMPDU params: max 64K + 4us spacing */
    ht[5] = 0xffu;  /* MCS 0..7 (SS1) */
    ht[6] = 0xffu;  /* MCS 8..15 (SS2) */
    if (append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_ENH_DATA_RATE_CAPS, ht, sizeof(ht)) != 0) return -1;
  }

  /* 5c. VHT Capabilities (0x11, 14B) — only emitted when 80 MHz HWDP is active (avoids 20/80 MHz RX mismatch). */
  if (proto->advertise_vht80) {
    uint8_t vht[NW_AWDL_VHT_CAPS_LEN];
    nw_awdl_build_vht_caps_tlv(vht);
    if (append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_VHT_CAPS, vht, sizeof(vht)) != 0) return -1;
  }

  /* 6. Service Parameters (0x06) */
  const uint8_t *caller_sp = NULL;
  size_t caller_sp_len = 0u;
  if (proto->omit_mask & NW_AWDL_OMIT_SERVICE_PARAMS) {
    /* omitted */
  } else if (proto->service_tlv_len > 0u &&
             tlvs_find_type(proto->service_tlvs, proto->service_tlv_len, NW_AWDL_TLV_SERVICE_PARAMS,
                            &caller_sp, &caller_sp_len)) {
    if (caller_sp_len > tlv_cap - tlen) return -1;
    nw_memcpy(tlvs + tlen, caller_sp, caller_sp_len);
    tlen += caller_sp_len;
  } else {
    size_t sp_len = 0u;
    if (nw_awdl_build_service_params_tlv(proto->service_sui, 0u, NULL,
                                         tlvs + tlen, tlv_cap - tlen, &sp_len) != 0)
      return -1;
    tlen += sp_len;
  }

  /* 7. ARPA (0x10) on MIF frames */
  if (subtype == NW_AWDL_SUBTYPE_MIF && proto->hostname[0] != '\0' && !proto->omit_arpa) {
    size_t hlen = 0u;
    while (hlen + 1u < sizeof(proto->hostname) && proto->hostname[hlen] != '\0') hlen++;
    uint8_t arpa[4u + sizeof(proto->hostname)];
    arpa[0] = 0x03u;
    arpa[1] = (uint8_t)hlen;
    nw_memcpy(arpa + 2u, proto->hostname, hlen);
    arpa[2u + hlen] = 0xc0u;
    arpa[3u + hlen] = 0x0cu;
    if (append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_ARPA, arpa, (uint16_t)(4u + hlen)) != 0) return -1;
  }

  /* 8. Version (0x15, 2B: 0xa2, 0x01) */
  if (!(proto->omit_mask & NW_AWDL_OMIT_VERSION)) {
    uint8_t ver[2] = { NW_AWDL_TLV_VERSION_VALUE, NW_AWDL_DEVCLASS_MACOS };
    if (append_tlv(tlvs, tlv_cap, &tlen, NW_AWDL_TLV_VERSION, ver, sizeof(ver)) != 0) return -1;
  }

  *tlen_io = tlen;
  return 0;
}

static NW_AWDL_NOINLINE int build_sync_action(struct nw_awdl_proto *proto, uint8_t subtype, uint64_t now_us,
                                              uint8_t *out_frame, size_t out_cap, size_t *out_len) {
  if (!proto || !out_frame || !out_len) return -1;
  if (out_cap < NW_AWDL_MIN_ACTION_FRAME_LEN) return -1;

  uint64_t now_ms = now_us / 1000ULL;
  size_t max_frame = out_cap < NW_AWDL_MAX_FRAME_LEN ? out_cap : NW_AWDL_MAX_FRAME_LEN;
  uint8_t *tlvs = out_frame + NW_AWDL_MIN_ACTION_FRAME_LEN;
  size_t tlv_cap = max_frame - NW_AWDL_MIN_ACTION_FRAME_LEN;
  size_t tlen = 0u;

  if (append_core_tlvs(proto, subtype, now_us, tlvs, tlv_cap, &tlen) != 0) return -1;

  /* 9. Rotating caller DNS-SD / Service TLVs (0x01/0x02) */
  if (proto->service_tlv_len > 0u && !(proto->omit_mask & NW_AWDL_OMIT_SERVICE_TLVS)) {
    size_t slen = proto->service_tlv_len;
    size_t start = proto->service_tlv_cursor;
    if (start >= slen) start = 0u;
    size_t pos = start;
    bool packed_any = false;
    bool wrapped = false;
    while (pos + NW_AWDL_TLV_HDR_LEN <= slen) {
      uint8_t tt = proto->service_tlvs[pos];
      uint16_t tl = get_le16(proto->service_tlvs + pos + 1u);
      size_t rlen = NW_AWDL_TLV_HDR_LEN + (size_t)tl;
      if (rlen > slen - pos) {
        pos = slen;
        break;
      }
      if (tt == NW_AWDL_TLV_SERVICE_PARAMS) {
        pos += rlen;
        continue;
      }
      if (rlen <= tlv_cap - tlen) {
        nw_memcpy(tlvs + tlen, proto->service_tlvs + pos, rlen);
        tlen += rlen;
        packed_any = true;
        pos += rlen;
      } else {
        if (!packed_any && start != 0u && !wrapped) {
          pos = 0u;
          start = 0u;
          wrapped = true;
          continue;
        }
        break;
      }
    }
    proto->service_tlv_cursor = (pos >= slen) ? 0u : (uint16_t)pos;
  }

  struct nw_awdl_action_tx_params params;
  nw_memset(&params, 0, sizeof(params));
  nw_memset(params.da, 0xff, 6u);
  nw_memcpy(params.sa, proto->self_mac, 6u);
  nw_memcpy(params.bssid, nw_awdl_default_bssid, 6u);
  params.seq_num = proto->action_seq++ & 0x0fffu;
  params.version = NW_AWDL_VERSION_1_0;
  params.subtype = subtype;
  params.phy_tx_time_us = (uint32_t)now_us;
  params.target_tx_time_us = (uint32_t)now_us;
  params.tlv_payload = tlvs;
  params.tlv_len = tlen;

  int rc = nw_awdl_build_action_frame(&params, out_frame, out_cap, out_len);
  if (rc == 0) {
    if (subtype == NW_AWDL_SUBTYPE_PSF) {
      proto->stats.tx_psf++;
      proto->last_psf_ms = now_ms;
    } else {
      proto->stats.tx_mif++;
      proto->last_mif_ms = now_ms;
    }
  }
  return rc;
}

int nw_awdl_proto_build_psf(struct nw_awdl_proto *proto, uint64_t now_us,
                            uint8_t *out_frame, size_t out_cap, size_t *out_len) {
  return build_sync_action(proto, NW_AWDL_SUBTYPE_PSF, now_us, out_frame, out_cap, out_len);
}

int nw_awdl_proto_build_mif(struct nw_awdl_proto *proto, uint64_t now_us,
                            uint8_t *out_frame, size_t out_cap, size_t *out_len) {
  return build_sync_action(proto, NW_AWDL_SUBTYPE_MIF, now_us, out_frame, out_cap, out_len);
}

/* ---- Apple 8-byte AWDL Data Frame Encap / Decap ---- */

int nw_awdl_data_encap(struct nw_awdl_proto *proto, const uint8_t *eth_frame, size_t eth_len,
                       uint8_t *out_dot11, size_t out_cap, size_t *out_len) {
  if (!proto || !eth_frame || !out_dot11 || !out_len) return -1;
  if (eth_len < 14u || eth_len > NW_AWDL_MAX_ETH_FRAME) return -1;

  size_t payload_len = eth_len - 14u;
  size_t total = NW_IEEE80211_HDR_LEN + NW_AWDL_LLC_LEN + NW_AWDL_DATA_SUBHDR_LEN + payload_len;
  if (total > out_cap) return -1;

  uint16_t ethertype = get_be16(eth_frame + 12u);

  put_le16(out_dot11 + 0u, NW_IEEE80211_FC_DATA);
  put_le16(out_dot11 + 2u, 0u);
  nw_memcpy(out_dot11 + 4u, eth_frame + 0u, 6u);
  nw_memcpy(out_dot11 + 10u, proto->self_mac, 6u);
  nw_memcpy(out_dot11 + 16u, nw_awdl_default_bssid, 6u);
  put_le16(out_dot11 + 22u, (uint16_t)((proto->data_seq & 0x0fffu) << 4));

  uint8_t *llc = out_dot11 + NW_IEEE80211_HDR_LEN;
  llc[0] = 0xaau;
  llc[1] = 0xaau;
  llc[2] = 0x03u;
  llc[3] = NW_AWDL_OUI_0;
  llc[4] = NW_AWDL_OUI_1;
  llc[5] = NW_AWDL_OUI_2;
  llc[6] = NW_AWDL_ACTION_TYPE;
  llc[7] = 0x00u;

  uint8_t *sub = llc + NW_AWDL_LLC_LEN;
  sub[0] = 0x03u;
  sub[1] = 0x04u;
  put_le16(sub + 2u, proto->data_seq++);
  sub[4] = 0x00u;
  sub[5] = 0x00u;
  put_be16(sub + 6u, ethertype);

  if (payload_len > 0u) nw_memcpy(sub + NW_AWDL_DATA_SUBHDR_LEN, eth_frame + 14u, payload_len);
  *out_len = total;
  proto->stats.tx_data++;
  return 0;
}

int nw_awdl_data_decap(const uint8_t *dot11_frame, size_t dot11_len,
                       uint8_t *out_eth, size_t out_cap, size_t *out_len) {
  if (!dot11_frame || !out_eth || !out_len) return -1;
  if (dot11_len < NW_IEEE80211_HDR_LEN + NW_AWDL_LLC_LEN) return -1;

  uint16_t fc = get_le16(dot11_frame);
  if ((fc & NW_IEEE80211_FCTL_FTYPE_MASK) != NW_IEEE80211_FCTL_FTYPE_DATA) return -1;
  if ((fc & NW_IEEE80211_FCTL_PROTECTED) != 0u) return -1;
  if ((fc & 0x0300u) != 0u) return -1;

  size_t hdr_len = NW_IEEE80211_HDR_LEN;
  if ((fc & NW_IEEE80211_STYPE_QOS_DATA) != 0u) {
    hdr_len += 2u;
    if ((fc & NW_IEEE80211_FCTL_ORDER) != 0u) hdr_len += 4u;
  }
  if (dot11_len < hdr_len + NW_AWDL_LLC_LEN) return -1;
  if (nw_memcmp(dot11_frame + 16u, nw_awdl_default_bssid, 6u) != 0) return -1;

  const uint8_t *llc = dot11_frame + hdr_len;
  if (llc[0] != 0xaau || llc[1] != 0xaau || llc[2] != 0x03u) return -1;

  uint16_t ethertype = 0u;
  const uint8_t *payload = NULL;
  size_t payload_len = 0u;

  if (llc[3] == NW_AWDL_OUI_0 && llc[4] == NW_AWDL_OUI_1 && llc[5] == NW_AWDL_OUI_2 &&
      llc[6] == NW_AWDL_ACTION_TYPE && llc[7] == 0x00u) {
    if (dot11_len < hdr_len + NW_AWDL_LLC_LEN + NW_AWDL_DATA_SUBHDR_LEN) return -1;
    const uint8_t *sub = llc + NW_AWDL_LLC_LEN;
    ethertype = get_be16(sub + 6u);
    payload = sub + NW_AWDL_DATA_SUBHDR_LEN;
    payload_len = dot11_len - (hdr_len + NW_AWDL_LLC_LEN + NW_AWDL_DATA_SUBHDR_LEN);
  } else if (llc[3] == 0x00u && llc[4] == 0x00u && llc[5] == 0x00u) {
    ethertype = get_be16(llc + 6u);
    payload = llc + NW_AWDL_LLC_LEN;
    payload_len = dot11_len - (hdr_len + NW_AWDL_LLC_LEN);
  } else {
    return -1;
  }

  if (ethertype == 0x86ddu && payload_len >= 40u && (payload[0] >> 4u) == 6u) {
    size_t ip6_len = 40u + (size_t)get_be16(payload + 4u);
    if (ip6_len <= payload_len) payload_len = ip6_len;
  } else if (ethertype == 0x0800u && payload_len >= 20u && (payload[0] >> 4u) == 4u) {
    size_t ip4_len = (size_t)get_be16(payload + 2u);
    if (ip4_len >= 20u && ip4_len <= payload_len) payload_len = ip4_len;
  }

  if (payload_len > NW_AWDL_MAX_MTU) return -1;
  size_t eth_total = 14u + payload_len;
  if (eth_total > out_cap) return -1;

  nw_memcpy(out_eth + 0u, dot11_frame + 4u, 6u);
  nw_memcpy(out_eth + 6u, dot11_frame + 10u, 6u);
  put_be16(out_eth + 12u, ethertype);
  if (payload_len > 0u) nw_memcpy(out_eth + 14u, payload, payload_len);
  *out_len = eth_total;
  return 0;
}

/* ---- STA-safe ROC Pacing Policy ---- */

struct nw_awdl_roc_pacing_plan nw_awdl_compute_roc_pacing(const struct nw_awdl_roc_pacing_input *in) {
  struct nw_awdl_roc_pacing_plan plan;
  plan.gap_ms = NW_AWDL_ROC_DISCOVERY_GAP_MS;
  plan.dwell_ms = NW_AWDL_ROC_MAX_DWELL_MS;
  if (!in) return plan;

  if (in->escalated) {
    plan.gap_ms = NW_AWDL_ROC_ESCALATED_GAP_MS;
  } else if (in->has_pending_tx || in->has_active_peers) {
    plan.gap_ms = NW_AWDL_ROC_ACTIVE_GAP_MS;
  } else if (in->discovery_boost || !in->sta_associated) {
    plan.gap_ms = NW_AWDL_ROC_DISCOVERY_GAP_MS;
  } else {
    plan.gap_ms = NW_AWDL_ROC_QUIET_GAP_MS;
  }

  /* Protect primary STA en0 during heavy/bulk traffic unless AWDL is explicitly escalated
   * or sharing the exact same channel as STA (zero off-channel switch cost). */
  if (in->sta_associated && !in->same_channel_as_sta && !in->escalated) {
    if (in->sta_bulk_transfer) {
      if (plan.gap_ms < NW_AWDL_ROC_STA_BULK_GAP_MS) plan.gap_ms = NW_AWDL_ROC_STA_BULK_GAP_MS;
    } else if (in->sta_high_throughput) {
      if (plan.gap_ms < NW_AWDL_ROC_STA_HIGH_GAP_MS) plan.gap_ms = NW_AWDL_ROC_STA_HIGH_GAP_MS;
    }
  }

  uint32_t max_dwell = in->escalated ? NW_AWDL_ROC_FAST_MAX_DWELL_MS : NW_AWDL_ROC_MAX_DWELL_MS;
  uint32_t dwell = in->slot_dwell_ms ? in->slot_dwell_ms : NW_AWDL_ROC_MAX_DWELL_MS;
  if (dwell < NW_AWDL_ROC_MIN_DWELL_MS) dwell = NW_AWDL_ROC_MIN_DWELL_MS;
  if (dwell > max_dwell) dwell = max_dwell;
  plan.dwell_ms = dwell;
  return plan;
}

/* SPDX-License-Identifier: MIT */
#ifndef _NET_MAC80211_H
#define _NET_MAC80211_H

#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/skbuff.h>
#include <linux/etherdevice.h>
#include <linux/workqueue.h>
#include <linux/nl80211.h>
#include <linux/bitfield.h>

/* IEEE 802.11 constants */
#define FCS_LEN 4
#define IEEE80211_MAX_FRAME_LEN 2352
#define IEEE80211_MAX_MPDU_LEN_VHT_3895  3895
#define IEEE80211_MAX_MPDU_LEN_VHT_7991  7991
#define IEEE80211_MAX_MPDU_LEN_VHT_11454 11454
#define IEEE80211_NUM_TIDS 16
#define IEEE80211_NUM_ACS  4
#define IEEE80211_TX_MAX_RATES 4
#define IEEE80211_MAX_AMPDU_BUF_HT 0x40
#define IEEE80211_MAX_AMPDU_BUF_HE 0x100
#define IEEE80211_SN_MASK 0x0fff
#define IEEE80211_MAX_SN  0x0fff
#define IEEE80211_SN_MODULO 4096
#define IEEE80211_SEQ_TO_SN(seq) (((seq) & 0xfff0) >> 4)
#define IEEE80211_SN_TO_SEQ(sn)  (((sn) << 4) & 0xfff0)
#define IEEE80211_SCTL_FRAG 0x000f
#define IEEE80211_SCTL_SEQ  0xfff0

/* Frame control */
#define IEEE80211_FCTL_VERS       0x0003
#define IEEE80211_FCTL_FTYPE      0x000c
#define IEEE80211_FCTL_STYPE      0x00f0
#define IEEE80211_FCTL_TODS       0x0100
#define IEEE80211_FCTL_FROMDS     0x0200
#define IEEE80211_FCTL_MOREFRAGS  0x0400
#define IEEE80211_FCTL_RETRY      0x0800
#define IEEE80211_FCTL_PM         0x1000
#define IEEE80211_FCTL_MOREDATA   0x2000
#define IEEE80211_FCTL_PROTECTED  0x4000
#define IEEE80211_FCTL_ORDER      0x8000

#define IEEE80211_FTYPE_MGMT      0x0000
#define IEEE80211_FTYPE_CTL       0x0004
#define IEEE80211_FTYPE_DATA      0x0008
#define IEEE80211_FTYPE_EXT       0x000c

#define IEEE80211_STYPE_ASSOC_REQ    0x0000
#define IEEE80211_STYPE_ASSOC_RESP   0x0010
#define IEEE80211_STYPE_REASSOC_REQ  0x0020
#define IEEE80211_STYPE_REASSOC_RESP 0x0030
#define IEEE80211_STYPE_PROBE_REQ    0x0040
#define IEEE80211_STYPE_PROBE_RESP   0x0050
#define IEEE80211_STYPE_BEACON       0x0080
#define IEEE80211_STYPE_ATIM         0x0090
#define IEEE80211_STYPE_DISASSOC     0x00a0
#define IEEE80211_STYPE_AUTH         0x00b0
#define IEEE80211_STYPE_DEAUTH       0x00c0
#define IEEE80211_STYPE_ACTION       0x00d0

#define IEEE80211_STYPE_BACK_REQ     0x0080
#define IEEE80211_STYPE_BACK         0x0090
#define IEEE80211_STYPE_PSPOLL       0x00a0
#define IEEE80211_STYPE_RTS          0x00b0
#define IEEE80211_STYPE_CTS          0x00c0
#define IEEE80211_STYPE_ACK          0x00d0
#define IEEE80211_STYPE_CFEND        0x00e0
#define IEEE80211_STYPE_CFENDACK     0x00f0

#define IEEE80211_STYPE_DATA         0x0000
#define IEEE80211_STYPE_NULLFUNC     0x0040
#define IEEE80211_STYPE_QOS_DATA     0x0080
#define IEEE80211_STYPE_QOS_NULLFUNC 0x00c0

#define IEEE80211_QOS_CTL_TID_MASK   0x000f
#define IEEE80211_QOS_CTL_EOSP       0x0010
#define IEEE80211_QOS_CTL_ACK_POLICY_MASK 0x0060
#define IEEE80211_QOS_CTL_A_MSDU_PRESENT 0x0080

/* Access categories */
enum ieee80211_ac_numbers {
	IEEE80211_AC_VO = 0,
	IEEE80211_AC_VI = 1,
	IEEE80211_AC_BE = 2,
	IEEE80211_AC_BK = 3,
};

/* Cipher suites */
#define WLAN_CIPHER_SUITE_WEP40   0x000FAC01
#define WLAN_CIPHER_SUITE_TKIP    0x000FAC02
#define WLAN_CIPHER_SUITE_CCMP    0x000FAC04
#define WLAN_CIPHER_SUITE_WEP104  0x000FAC05
#define WLAN_CIPHER_SUITE_AES_CMAC 0x000FAC06
#define WLAN_CIPHER_SUITE_GCMP    0x000FAC08
#define WLAN_CIPHER_SUITE_GCMP_256 0x000FAC09
#define WLAN_CIPHER_SUITE_CCMP_256 0x000FAC0A

#define WLAN_EID_SSID 0
#define WLAN_EID_TIM  5
#define WLAN_EID_DS_PARAMS 3
#define WLAN_EID_HT_OPERATION 61
#define WLAN_EID_VHT_OPERATION 192
#define WLAN_EID_CHANNEL_SWITCH 37
#define WLAN_EID_EXT_CHANSWITCH_ANN 60
#define WLAN_EID_WIDE_BW_CHANNEL_SWITCH 194

#define WLAN_MAX_KEY_LEN 32

/* HT / VHT capabilities */
#define IEEE80211_HT_MCS_MASK_LEN 10
#define IEEE80211_HT_MCS_TX_DEFINED        0x01
#define IEEE80211_HT_MCS_TX_RX_DIFF        0x02
#define IEEE80211_HT_MCS_TX_MAX_STREAMS_SHIFT 2
#define IEEE80211_HT_MCS_TX_MAX_STREAMS_MASK  0x0c

#define IEEE80211_HT_CAP_LDPC_CODING       0x0001
#define IEEE80211_HT_CAP_SUP_WIDTH_20_40   0x0002
#define IEEE80211_HT_CAP_SM_PS             0x000c
#define IEEE80211_HT_CAP_SM_PS_SHIFT       2
#define WLAN_HT_CAP_SM_PS_STATIC           0x00
#define WLAN_HT_CAP_SM_PS_DYNAMIC          0x01
#define WLAN_HT_CAP_SM_PS_INVALID          0x02
#define WLAN_HT_CAP_SM_PS_DISABLED         0x03
#define IEEE80211_HT_CAP_GRN_FLD           0x0010
#define IEEE80211_HT_CAP_SGI_20            0x0020
#define IEEE80211_HT_CAP_SGI_40            0x0040
#define IEEE80211_HT_CAP_TX_STBC           0x0080
#define IEEE80211_HT_CAP_RX_STBC           0x0300
#define IEEE80211_HT_CAP_RX_STBC_SHIFT     8
#define IEEE80211_HT_CAP_MAX_AMSDU         0x0800
#define IEEE80211_HT_CAP_DSSSCCK40         0x1000
#define IEEE80211_HT_MAX_AMPDU_FACTOR      13
#define IEEE80211_HT_MAX_AMPDU_64K         3
#define IEEE80211_HT_MPDU_DENSITY_4        5
#define IEEE80211_HT_MPDU_DENSITY_8        6
#define IEEE80211_HT_OP_MODE_PROTECTION    0x0003
#define IEEE80211_HT_OP_MODE_PROTECTION_NONE 0
#define IEEE80211_HT_OP_MODE_PROTECTION_NONMEMBER 1
#define IEEE80211_HT_OP_MODE_PROTECTION_20MHZ 2
#define IEEE80211_HT_OP_MODE_PROTECTION_NONHT_MIXED 3

#define IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_3895  0x00000000
#define IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_7991  0x00000001
#define IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_11454 0x00000002
#define IEEE80211_VHT_CAP_RXLDPC                0x00000010
#define IEEE80211_VHT_CAP_SHORT_GI_80           0x00000020
#define IEEE80211_VHT_CAP_TXSTBC                0x00000080
#define IEEE80211_VHT_CAP_RXSTBC_1              0x00000100
#define IEEE80211_VHT_CAP_SU_BEAMFORMER_CAPABLE 0x00000800
#define IEEE80211_VHT_CAP_SU_BEAMFORMEE_CAPABLE 0x00001000
#define IEEE80211_VHT_CAP_BEAMFORMEE_STS_SHIFT  13
#define IEEE80211_VHT_CAP_SOUNDING_DIMENSIONS_SHIFT 16
#define IEEE80211_VHT_CAP_SOUNDING_DIMENSIONS_MASK  0x00070000
#define IEEE80211_VHT_CAP_MAX_A_MPDU_LENGTH_EXPONENT_SHIFT 23
#define IEEE80211_VHT_CAP_MAX_A_MPDU_LENGTH_EXPONENT_MASK  (7 << 23)

#define IEEE80211_VHT_MCS_SUPPORT_0_7   0
#define IEEE80211_VHT_MCS_SUPPORT_0_8   1
#define IEEE80211_VHT_MCS_SUPPORT_0_9   2
#define IEEE80211_VHT_MCS_NOT_SUPPORTED 3

/* Channel flags */
#define IEEE80211_CHAN_DISABLED  BIT(0)
#define IEEE80211_CHAN_NO_IR     BIT(1)
#define IEEE80211_CHAN_RADAR     BIT(3)
#define IEEE80211_CHAN_NO_HT40PLUS  BIT(4)
#define IEEE80211_CHAN_NO_HT40MINUS BIT(5)

/* Rate flags */
#define IEEE80211_RATE_SHORT_PREAMBLE BIT(0)
#define IEEE80211_RATE_MANDATORY_A    BIT(1)
#define IEEE80211_RATE_MANDATORY_B    BIT(2)
#define IEEE80211_RATE_MANDATORY_G    BIT(3)
#define IEEE80211_RATE_ERP_G          BIT(4)

/* HW flags */
enum ieee80211_hw_flags {
	IEEE80211_HW_HAS_RATE_CONTROL = 0,
	IEEE80211_HW_RX_INCLUDES_FCS,
	IEEE80211_HW_HOST_BROADCAST_PS_BUFFERING,
	IEEE80211_HW_SIGNAL_UNSPEC,
	IEEE80211_HW_SIGNAL_DBM,
	IEEE80211_HW_NEED_DTIM_BEFORE_ASSOC,
	IEEE80211_HW_SPECTRUM_MGMT,
	IEEE80211_HW_AMPDU_AGGREGATION,
	IEEE80211_HW_SUPPORTS_PS,
	IEEE80211_HW_PS_NULLFUNC_STACK,
	IEEE80211_HW_SUPPORTS_DYNAMIC_PS,
	IEEE80211_HW_MFP_CAPABLE,
	IEEE80211_HW_WANT_MONITOR_VIF,
	IEEE80211_HW_NO_AUTO_VIF,
	IEEE80211_HW_SW_CRYPTO_CONTROL,
	IEEE80211_HW_SUPPORT_FAST_XMIT,
	IEEE80211_HW_TX_AMPDU_SETUP_IN_HW,
	IEEE80211_HW_TX_FRAG_LIST,
	IEEE80211_HW_TX_AMSDU,
	IEEE80211_HW_SUPPORTS_TX_FRAG,
	IEEE80211_HW_SUPPORTS_PER_STA_GTK,
	IEEE80211_HW_REPORTS_TX_ACK_STATUS,
	IEEE80211_HW_SUPPORTS_RC_TABLE,
	NUM_IEEE80211_HW_FLAGS
};

/* Wiphy flags */
#define WIPHY_FLAG_IBSS_RSN            BIT(10)
#define WIPHY_FLAG_PS_ON_BY_DEFAULT    BIT(11)
#define WIPHY_FLAG_HAS_CHANNEL_SWITCH  BIT(19)
#define WIPHY_FLAG_4ADDR_AP            BIT(5)
#define WIPHY_FLAG_4ADDR_STATION       BIT(6)

/* Conf flags & change bits */
#define IEEE80211_CONF_MONITOR    BIT(0)
#define IEEE80211_CONF_PS         BIT(1)
#define IEEE80211_CONF_IDLE       BIT(2)
#define IEEE80211_CONF_OFFCHANNEL BIT(3)

#define IEEE80211_CONF_CHANGE_LISTEN_INTERVAL BIT(2)
#define IEEE80211_CONF_CHANGE_MONITOR         BIT(3)
#define IEEE80211_CONF_CHANGE_PS              BIT(4)
#define IEEE80211_CONF_CHANGE_POWER           BIT(5)
#define IEEE80211_CONF_CHANGE_CHANNEL         BIT(6)
#define IEEE80211_CONF_CHANGE_RETRY_LIMITS    BIT(7)
#define IEEE80211_CONF_CHANGE_IDLE            BIT(8)

/* BSS changed flags */
#define BSS_CHANGED_ASSOC           BIT_ULL(0)
#define BSS_CHANGED_ERP_CTS_PROT    BIT_ULL(1)
#define BSS_CHANGED_ERP_PREAMBLE    BIT_ULL(2)
#define BSS_CHANGED_ERP_SLOT        BIT_ULL(3)
#define BSS_CHANGED_HT              BIT_ULL(4)
#define BSS_CHANGED_BASIC_RATES     BIT_ULL(5)
#define BSS_CHANGED_BEACON_INT      BIT_ULL(6)
#define BSS_CHANGED_BSSID           BIT_ULL(7)
#define BSS_CHANGED_BEACON          BIT_ULL(8)
#define BSS_CHANGED_BEACON_ENABLED  BIT_ULL(9)
#define BSS_CHANGED_CQM             BIT_ULL(10)
#define BSS_CHANGED_IBSS            BIT_ULL(11)
#define BSS_CHANGED_ARP_FILTER      BIT_ULL(12)
#define BSS_CHANGED_QOS             BIT_ULL(13)
#define BSS_CHANGED_IDLE            BIT_ULL(14)
#define BSS_CHANGED_SSID            BIT_ULL(15)
#define BSS_CHANGED_AP_PROBE_RESP   BIT_ULL(16)
#define BSS_CHANGED_PS              BIT_ULL(17)
#define BSS_CHANGED_TXPOWER         BIT_ULL(18)
#define BSS_CHANGED_P2P_PS          BIT_ULL(19)
#define BSS_CHANGED_BEACON_INFO     BIT_ULL(20)

/* Filter flags */
#define FIF_ALLMULTI        BIT(1)
#define FIF_FCSFAIL         BIT(2)
#define FIF_PLCPFAIL        BIT(3)
#define FIF_BCN_PRBRESP_PROMISC BIT(4)
#define FIF_CONTROL         BIT(5)
#define FIF_OTHER_BSS       BIT(6)
#define FIF_PSPOLL          BIT(7)
#define FIF_PROBE_REQ       BIT(8)
#define FIF_PROMISC_IN_BSS  BIT(9)

/* RX flags */
#define RX_FLAG_MMIC_ERROR      BIT(0)
#define RX_FLAG_DECRYPTED       BIT(1)
#define RX_FLAG_MACTIME_PLCP_START BIT(2)
#define RX_FLAG_MMIC_STRIPPED   BIT(3)
#define RX_FLAG_IV_STRIPPED     BIT(4)
#define RX_FLAG_FAILED_FCS_CRC  BIT(5)
#define RX_FLAG_FAILED_PLCP_CRC BIT(6)
#define RX_FLAG_MACTIME_START   BIT(7)
#define RX_FLAG_NO_SIGNAL_VAL   BIT(8)
#define RX_FLAG_AMPDU_DETAILS   BIT(9)
#define RX_FLAG_PN_VALIDATED    BIT(10)
#define RX_FLAG_DUP_VALIDATED   BIT(11)
#define RX_FLAG_AMPDU_LAST_KNOWN BIT(12)
#define RX_FLAG_AMPDU_IS_LAST   BIT(13)
#define RX_FLAG_LDPC            BIT(14)
#define RX_FLAG_STBC_MASK       (3 << 15)
#define RX_FLAG_STBC_SHIFT      15

enum mac80211_rx_encoding {
	RX_ENC_LEGACY = 0,
	RX_ENC_HT,
	RX_ENC_VHT,
	RX_ENC_HE,
};

enum rate_info_bw {
	RATE_INFO_BW_20 = 0,
	RATE_INFO_BW_5,
	RATE_INFO_BW_10,
	RATE_INFO_BW_40,
	RATE_INFO_BW_80,
	RATE_INFO_BW_160,
};

enum mac80211_rx_encoding_flags {
	RX_ENC_FLAG_SHORTPRE = BIT(0),
	RX_ENC_FLAG_SHORT_GI = BIT(2),
	RX_ENC_FLAG_HT_GF    = BIT(3),
	RX_ENC_FLAG_LDPC     = BIT(4),
	RX_ENC_FLAG_STBC_MASK = 3 << 5,
	RX_ENC_FLAG_STBC_SHIFT = 5,
};

/* TX control/status flags */
#define IEEE80211_TX_CTL_REQ_TX_STATUS    BIT(0)
#define IEEE80211_TX_CTL_ASSIGN_SEQ       BIT(1)
#define IEEE80211_TX_CTL_NO_ACK           BIT(2)
#define IEEE80211_TX_CTL_CLEAR_PS_FILT    BIT(3)
#define IEEE80211_TX_CTL_FIRST_FRAGMENT   BIT(4)
#define IEEE80211_TX_CTL_SEND_AFTER_DTIM  BIT(5)
#define IEEE80211_TX_CTL_AMPDU            BIT(6)
#define IEEE80211_TX_CTL_INJECTED         BIT(7)
#define IEEE80211_TX_STAT_TX_FILTERED     BIT(8)
#define IEEE80211_TX_STAT_ACK             BIT(9)
#define IEEE80211_TX_STAT_AMPDU           BIT(10)
#define IEEE80211_TX_STAT_AMPDU_NO_BACK   BIT(11)
#define IEEE80211_TX_CTL_RATE_CTRL_PROBE  BIT(12)
#define IEEE80211_TX_CTL_NO_PS_BUFFER     BIT(14)
#define IEEE80211_TX_CTL_MORE_FRAMES      BIT(15)
#define IEEE80211_TX_CTL_LDPC             BIT(16)
#define IEEE80211_TX_CTL_STBC             (3 << 17)
#define IEEE80211_TX_CTL_TX_OFFCHAN       BIT(19)
#define IEEE80211_TX_CTL_USE_MINRATE      BIT(20)
#define IEEE80211_TX_STATUS_EOSP          BIT(21)
#define IEEE80211_TX_CTL_DONTFRAG         BIT(22)

#define IEEE80211_TX_CTRL_PORT_CTRL_PROTO BIT(0)
#define IEEE80211_TX_CTRL_PS_RESPONSE     BIT(1)
#define IEEE80211_TX_CTRL_RATE_INJECT     BIT(2)
#define IEEE80211_TX_CTRL_AMSDU           BIT(3)
#define IEEE80211_TX_CTRL_FAST_XMIT       BIT(4)

/* TX rate flags */
#define IEEE80211_TX_RC_USE_RTS_CTS        BIT(0)
#define IEEE80211_TX_RC_USE_CTS_PROTECT    BIT(1)
#define IEEE80211_TX_RC_USE_SHORT_PREAMBLE BIT(2)
#define IEEE80211_TX_RC_MCS                BIT(3)
#define IEEE80211_TX_RC_GREEN_FIELD        BIT(4)
#define IEEE80211_TX_RC_40_MHZ_WIDTH       BIT(5)
#define IEEE80211_TX_RC_DUP_DATA           BIT(6)
#define IEEE80211_TX_RC_SHORT_GI           BIT(7)
#define IEEE80211_TX_RC_VHT_MCS            BIT(8)
#define IEEE80211_TX_RC_80_MHZ_WIDTH       BIT(9)
#define IEEE80211_TX_RC_160_MHZ_WIDTH      BIT(10)

/* Key flags */
#define IEEE80211_KEY_FLAG_GENERATE_IV_MGMT BIT(0)
#define IEEE80211_KEY_FLAG_GENERATE_IV      BIT(1)
#define IEEE80211_KEY_FLAG_GENERATE_MMIC    BIT(2)
#define IEEE80211_KEY_FLAG_PAIRWISE         BIT(3)
#define IEEE80211_KEY_FLAG_SW_MGMT_TX       BIT(4)
#define IEEE80211_KEY_FLAG_PUT_IV_SPACE     BIT(5)
#define IEEE80211_KEY_FLAG_RX_MGMT          BIT(6)

enum set_key_cmd {
	SET_KEY = 0,
	DISABLE_KEY,
};

enum ieee80211_tkip_key_type {
	IEEE80211_TKIP_P1_KEY = 0,
	IEEE80211_TKIP_P2_KEY,
};

enum ieee80211_sta_state {
	IEEE80211_STA_NOTEXIST = 0,
	IEEE80211_STA_NONE,
	IEEE80211_STA_AUTH,
	IEEE80211_STA_ASSOC,
	IEEE80211_STA_AUTHORIZED,
};

enum sta_notify_cmd {
	STA_NOTIFY_SLEEP = 0,
	STA_NOTIFY_AWAKE,
};

enum ieee80211_frame_release_type {
	IEEE80211_FRAME_RELEASE_PSPOLL = 0,
	IEEE80211_FRAME_RELEASE_UAPSD,
};

#define IEEE80211_AMPDU_TX_START_IMMEDIATE 1

enum ieee80211_ampdu_mlme_action {
	IEEE80211_AMPDU_RX_START = 0,
	IEEE80211_AMPDU_RX_STOP,
	IEEE80211_AMPDU_TX_START,
	IEEE80211_AMPDU_TX_STOP_CONT,
	IEEE80211_AMPDU_TX_STOP_FLUSH,
	IEEE80211_AMPDU_TX_STOP_FLUSH_CONT,
	IEEE80211_AMPDU_TX_OPERATIONAL,
};

/* 802.11 frame headers */
struct ieee80211_hdr {
	__le16 frame_control;
	__le16 duration_id;
	u8 addr1[ETH_ALEN];
	u8 addr2[ETH_ALEN];
	u8 addr3[ETH_ALEN];
	__le16 seq_ctrl;
	u8 addr4[ETH_ALEN];
} __packed;

struct ieee80211_hdr_3addr {
	__le16 frame_control;
	__le16 duration_id;
	u8 addr1[ETH_ALEN];
	u8 addr2[ETH_ALEN];
	u8 addr3[ETH_ALEN];
	__le16 seq_ctrl;
} __packed;

struct ieee80211_rts {
	__le16 frame_control;
	__le16 duration;
	u8 ra[ETH_ALEN];
	u8 ta[ETH_ALEN];
} __packed;

struct ieee80211_cts {
	__le16 frame_control;
	__le16 duration;
	u8 ra[ETH_ALEN];
} __packed;

struct ieee80211_mgmt {
	__le16 frame_control;
	__le16 duration;
	u8 da[ETH_ALEN];
	u8 sa[ETH_ALEN];
	u8 bssid[ETH_ALEN];
	__le16 seq_ctrl;
	union {
		struct {
			__le64 timestamp;
			__le16 beacon_int;
			__le16 capab_info;
			u8 variable[];
		} __packed beacon;
		struct {
			__le64 timestamp;
			__le16 beacon_int;
			__le16 capab_info;
			u8 variable[];
		} __packed probe_resp;
	} u;
} __packed;

struct element {
	u8 id;
	u8 datalen;
	u8 data[];
} __packed;

struct ieee80211_tim_ie {
	u8 dtim_count;
	u8 dtim_period;
	u8 bitmap_ctrl;
	u8 virtual_map[1];
} __packed;

/* Frame control inline helpers */
static inline bool ieee80211_is_mgmt(__le16 fc) { return (fc & cpu_to_le16(IEEE80211_FCTL_FTYPE)) == cpu_to_le16(IEEE80211_FTYPE_MGMT); }
static inline bool ieee80211_is_ctl(__le16 fc)  { return (fc & cpu_to_le16(IEEE80211_FCTL_FTYPE)) == cpu_to_le16(IEEE80211_FTYPE_CTL); }
static inline bool ieee80211_is_data(__le16 fc) { return (fc & cpu_to_le16(IEEE80211_FCTL_FTYPE)) == cpu_to_le16(IEEE80211_FTYPE_DATA); }
static inline bool ieee80211_is_data_qos(__le16 fc)
{
	return (fc & cpu_to_le16(IEEE80211_FCTL_FTYPE | IEEE80211_STYPE_QOS_DATA)) ==
	       cpu_to_le16(IEEE80211_FTYPE_DATA | IEEE80211_STYPE_QOS_DATA);
}
static inline bool ieee80211_is_beacon(__le16 fc)
{
	return (fc & cpu_to_le16(IEEE80211_FCTL_FTYPE | IEEE80211_FCTL_STYPE)) ==
	       cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_BEACON);
}
static inline bool ieee80211_is_pspoll(__le16 fc)
{
	return (fc & cpu_to_le16(IEEE80211_FCTL_FTYPE | IEEE80211_FCTL_STYPE)) ==
	       cpu_to_le16(IEEE80211_FTYPE_CTL | IEEE80211_STYPE_PSPOLL);
}
static inline bool ieee80211_is_nullfunc(__le16 fc)
{
	return (fc & cpu_to_le16(IEEE80211_FCTL_FTYPE | IEEE80211_FCTL_STYPE)) ==
	       cpu_to_le16(IEEE80211_FTYPE_DATA | IEEE80211_STYPE_NULLFUNC);
}
static inline bool ieee80211_is_qos_nullfunc(__le16 fc)
{
	return (fc & cpu_to_le16(IEEE80211_FCTL_FTYPE | IEEE80211_FCTL_STYPE)) ==
	       cpu_to_le16(IEEE80211_FTYPE_DATA | IEEE80211_STYPE_QOS_NULLFUNC);
}
static inline bool ieee80211_is_any_nullfunc(__le16 fc)
{
	return ieee80211_is_nullfunc(fc) || ieee80211_is_qos_nullfunc(fc);
}
static inline bool ieee80211_has_tods(__le16 fc)     { return (fc & cpu_to_le16(IEEE80211_FCTL_TODS)) != 0; }
static inline bool ieee80211_has_fromds(__le16 fc)   { return (fc & cpu_to_le16(IEEE80211_FCTL_FROMDS)) != 0; }
static inline bool ieee80211_has_a4(__le16 fc)       { return (fc & cpu_to_le16(IEEE80211_FCTL_TODS | IEEE80211_FCTL_FROMDS)) == cpu_to_le16(IEEE80211_FCTL_TODS | IEEE80211_FCTL_FROMDS); }
static inline bool ieee80211_has_morefrags(__le16 fc){ return (fc & cpu_to_le16(IEEE80211_FCTL_MOREFRAGS)) != 0; }
static inline bool ieee80211_has_retry(__le16 fc)    { return (fc & cpu_to_le16(IEEE80211_FCTL_RETRY)) != 0; }
static inline bool ieee80211_has_pm(__le16 fc)       { return (fc & cpu_to_le16(IEEE80211_FCTL_PM)) != 0; }
static inline bool ieee80211_has_moredata(__le16 fc) { return (fc & cpu_to_le16(IEEE80211_FCTL_MOREDATA)) != 0; }
static inline bool ieee80211_has_protected(__le16 fc){ return (fc & cpu_to_le16(IEEE80211_FCTL_PROTECTED)) != 0; }
static inline bool ieee80211_has_order(__le16 fc)    { return (fc & cpu_to_le16(IEEE80211_FCTL_ORDER)) != 0; }

static inline unsigned int ieee80211_hdrlen(__le16 fc)
{
	unsigned int hdrlen = 24;
	if (ieee80211_is_data(fc)) {
		if (ieee80211_has_a4(fc))
			hdrlen = 30;
		if (ieee80211_is_data_qos(fc)) {
			hdrlen += 2;
			if (ieee80211_has_order(fc))
				hdrlen += 4;
		}
		return hdrlen;
	}
	if (ieee80211_is_mgmt(fc)) {
		if (ieee80211_has_order(fc))
			hdrlen += 4;
		return hdrlen;
	}
	if (ieee80211_is_ctl(fc)) {
		if ((fc & cpu_to_le16(0x00e0)) == cpu_to_le16(0x00c0))
			return 10;
		return 16;
	}
	return hdrlen;
}

static inline u8 *ieee80211_get_qos_ctl(struct ieee80211_hdr *hdr)
{
	if (ieee80211_has_a4(hdr->frame_control))
		return (u8 *)hdr + 30;
	return (u8 *)hdr + 24;
}

static inline u8 ieee80211_get_tid(struct ieee80211_hdr *hdr)
{
	return *ieee80211_get_qos_ctl(hdr) & IEEE80211_QOS_CTL_TID_MASK;
}

static inline u16 ieee80211_sn_inc(u16 sn) { return (sn + 1) & IEEE80211_SN_MASK; }
static inline u16 ieee80211_sn_add(u16 sn1, u16 sn2) { return (sn1 + sn2) & IEEE80211_SN_MASK; }
static inline u16 ieee80211_sn_sub(u16 sn1, u16 sn2) { return (sn1 - sn2) & IEEE80211_SN_MASK; }
static inline bool ieee80211_sn_less(u16 sn1, u16 sn2) { return ((sn1 - sn2) & IEEE80211_SN_MASK) > (IEEE80211_SN_MODULO >> 1); }
static inline bool ieee80211_sn_less_eq(u16 sn1, u16 sn2) { return sn1 == sn2 || ieee80211_sn_less(sn1, sn2); }
static inline u16 ieee80211_get_sn(const struct ieee80211_hdr *hdr) { return IEEE80211_SEQ_TO_SN(le16_to_cpu(hdr->seq_ctrl)); }

static inline unsigned long ieee80211_tu_to_usec(unsigned long tu) { return 1024 * tu; }

/* Channels, bands, rates */
struct ieee80211_rate {
	u32 flags;
	u16 bitrate;
	u16 hw_value;
	u16 hw_value_short;
};

struct ieee80211_channel {
	enum nl80211_band band;
	u32 center_freq;
	u16 freq_offset;
	u16 hw_value;
	u32 flags;
	int max_antenna_gain;
	int max_power;
	int max_reg_power;
	bool beacon_found;
	u32 orig_flags;
	int orig_mag;
	int orig_mpwr;
	int dfs_state;
};

struct cfg80211_chan_def {
	struct ieee80211_channel *chan;
	enum nl80211_chan_width width;
	u32 center_freq1;
	u32 center_freq2;
};

static inline bool cfg80211_chandef_identical(const struct cfg80211_chan_def *c1,
					      const struct cfg80211_chan_def *c2)
{
	return c1->chan == c2->chan && c1->width == c2->width &&
	       c1->center_freq1 == c2->center_freq1 &&
	       c1->center_freq2 == c2->center_freq2;
}

struct ieee80211_mcs_info {
	u8 rx_mask[IEEE80211_HT_MCS_MASK_LEN];
	__le16 rx_highest;
	u8 tx_params;
	u8 reserved[3];
} __packed;

struct ieee80211_sta_ht_cap {
	u16 cap;
	bool ht_supported;
	u8 ampdu_factor;
	u8 ampdu_density;
	struct ieee80211_mcs_info mcs;
};

struct ieee80211_vht_mcs_info {
	__le16 rx_mcs_map;
	__le16 rx_highest;
	__le16 tx_mcs_map;
	__le16 tx_highest;
} __packed;

struct ieee80211_sta_vht_cap {
	bool vht_supported;
	u32 cap;
	struct ieee80211_vht_mcs_info vht_mcs;
};

struct ieee80211_supported_band {
	struct ieee80211_channel *channels;
	struct ieee80211_rate *bitrates;
	enum nl80211_band band;
	int n_channels;
	int n_bitrates;
	struct ieee80211_sta_ht_cap ht_cap;
	struct ieee80211_sta_vht_cap vht_cap;
};

struct mac_address {
	u8 addr[ETH_ALEN];
};

struct ieee80211_iface_limit {
	u16 max;
	u16 types;
};

struct ieee80211_iface_combination {
	const struct ieee80211_iface_limit *limits;
	u32 num_different_channels;
	u16 max_interfaces;
	u8 n_limits;
	bool beacon_int_infra_match;
	u32 radar_detect_widths;
	u32 radar_detect_regions;
};

struct regulatory_request {
	char alpha2[2];
	enum nl80211_dfs_regions dfs_region;
};

struct wiphy {
	struct device *dev;
	u16 interface_modes;
	u32 flags;
	u32 available_antennas_tx;
	u32 available_antennas_rx;
	u8 perm_addr[ETH_ALEN];
	const struct mac_address *addresses;
	int n_addresses;
	struct ieee80211_supported_band *bands[NUM_NL80211_BANDS];
	const struct ieee80211_iface_combination *iface_combinations;
	int n_iface_combinations;
	void (*reg_notifier)(struct wiphy *wiphy, struct regulatory_request *request);
	u8 ext_features[4];
	char fw_version[32];
	u32 hw_version;
	void *priv;
};

static inline void wiphy_ext_feature_set(struct wiphy *wiphy, enum nl80211_ext_feature_index ftidx)
{
	(void)wiphy; (void)ftidx;
}

static inline struct device *wiphy_dev(struct wiphy *wiphy) { return wiphy ? wiphy->dev : NULL; }
static inline const char *wiphy_name(const struct wiphy *wiphy) { return (wiphy && wiphy->dev) ? dev_name(wiphy->dev) : "phy0"; }
static inline struct ieee80211_hw *wiphy_to_ieee80211_hw(struct wiphy *wiphy) { return wiphy ? (struct ieee80211_hw *)wiphy->priv : NULL; }

#define wiphy_printk(level, wiphy, fmt, ...) b43ac_printk("b43ac: " fmt, ##__VA_ARGS__)
#define wiphy_info(wiphy, fmt, ...)          b43ac_printk("b43ac: " fmt, ##__VA_ARGS__)
#define wiphy_warn(wiphy, fmt, ...)          b43ac_printk("b43ac: " fmt, ##__VA_ARGS__)
#define wiphy_err(wiphy, fmt, ...)           b43ac_printk("b43ac: " fmt, ##__VA_ARGS__)

static inline void wiphy_rfkill_set_hw_state(struct wiphy *wiphy, bool blocked) { (void)wiphy; (void)blocked; }
static inline void wiphy_rfkill_start_polling(struct wiphy *wiphy) { (void)wiphy; }

/* Forward declarations */
struct ieee80211_hw;
struct ieee80211_vif;
struct ieee80211_sta;
struct ieee80211_txq;
struct ieee80211_ops;

struct wireless_dev {
	struct wiphy *wiphy;
	enum nl80211_iftype iftype;
	int ps_timeout;
};

struct ieee80211_chan_req {
	struct cfg80211_chan_def oper;
};

struct ieee80211_chanctx_conf {
	struct cfg80211_chan_def def;
	struct cfg80211_chan_def min_def;
	bool radar_enabled;
	u8 rx_chains_static;
	u8 rx_chains_dynamic;
};

struct ieee80211_bss_conf {
	const u8 *bssid;
	u8 addr[ETH_ALEN];
	bool use_short_preamble;
	bool use_short_slot;
	bool use_cts_prot;
	bool enable_beacon;
	u16 beacon_int;
	u8 dtim_period;
	u32 basic_rates;
	u16 ht_operation_mode;
	int txpower;
	int transmit_power;
	struct ieee80211_chan_req chanreq;
	struct ieee80211_chanctx_conf __rcu *chanctx_conf;
	bool qos;
	bool hidden_ssid;
	bool csa_active;
	u8 sync_dtim_count;
};

struct ieee80211_vif_cfg {
	bool assoc;
	bool ibss_joined;
	bool idle;
	bool ps;
	u16 aid;
	u8 ssid[32];
	size_t ssid_len;
	u8 ap_addr[ETH_ALEN];
};

struct ieee80211_vif {
	enum nl80211_iftype type;
	struct ieee80211_bss_conf bss_conf;
	struct ieee80211_vif_cfg cfg;
	u8 addr[ETH_ALEN];
	bool p2p;
	struct ieee80211_txq *txq;
	struct wireless_dev wdev;
	u8 drv_priv[] __aligned(8);
};

static inline struct wireless_dev *ieee80211_vif_to_wdev(struct ieee80211_vif *vif)
{
	return &vif->wdev;
}

struct ieee80211_link_sta {
	u8 addr[ETH_ALEN];
	struct ieee80211_sta_ht_cap ht_cap;
	struct ieee80211_sta_vht_cap vht_cap;
	u8 rx_nss;
	u8 bandwidth;
	u8 smps_mode;
	u32 supp_rates[NUM_NL80211_BANDS];
};

struct ieee80211_sta {
	u8 addr[ETH_ALEN];
	u16 aid;
	bool wme;
	u8 uapsd_queues;
	u8 max_sp;
	u16 max_amsdu_len;
	u16 max_rc_amsdu_len;
	bool mfp;
	struct ieee80211_link_sta deflink;
	struct ieee80211_txq *txq[IEEE80211_NUM_TIDS];
	u8 drv_priv[] __aligned(8);
};

struct ieee80211_txq {
	struct ieee80211_vif *vif;
	struct ieee80211_sta *sta;
	u8 tid;
	u8 ac;
	struct sk_buff_head queue;
};

struct ieee80211_conf {
	u32 flags;
	int power_level;
	int dynamic_ps_timeout;
	u16 listen_interval;
	u8 ps_dtim_period;
	u8 long_frame_max_tx_count;
	u8 short_frame_max_tx_count;
	struct cfg80211_chan_def chandef;
	bool radar_enabled;
};

struct ieee80211_tx_rate {
	s8 idx;
	u16 count:5,
	    flags:11;
};

static inline u8 ieee80211_rate_get_vht_mcs(const struct ieee80211_tx_rate *rate)
{
	return rate->idx & 0xf;
}

static inline u8 ieee80211_rate_get_vht_nss(const struct ieee80211_tx_rate *rate)
{
	return ((rate->idx >> 4) & 0xf) + 1;
}

static inline void ieee80211_rate_set_vht(struct ieee80211_tx_rate *rate, u8 mcs, u8 nss)
{
	rate->idx = ((nss - 1) << 4) | mcs;
}

struct ieee80211_key_conf {
	u32 cipher;
	u8 icv_len;
	u8 iv_len;
	u8 hw_key_idx;
	s8 keyidx;
	u16 flags;
	u8 keylen;
	u8 key[];
};

struct ieee80211_tx_info {
	u32 flags;
	u32 band;
	u8 hw_queue;
	u8 ack_frame_id;
	union {
		struct {
			struct ieee80211_tx_rate rates[IEEE80211_TX_MAX_RATES];
			s8 rts_cts_rate_idx;
			u8 use_rts:1;
			u8 use_cts_prot:1;
			u8 short_preamble:1;
			u8 skip_table:1;
			struct ieee80211_vif *vif;
			struct ieee80211_key_conf *hw_key;
			u32 flags;
		} control;
		struct {
			struct ieee80211_tx_rate rates[IEEE80211_TX_MAX_RATES];
			int ack_signal;
			u8 ampdu_ack_len;
			u8 ampdu_len;
			u8 antenna;
			u16 tx_time;
			bool is_valid_ack_signal;
		} status;
		struct {
			void *driver_data[4];
		};
	};
};

#define IEEE80211_SKB_CB(skb) ((struct ieee80211_tx_info *)((skb)->cb))

struct ieee80211_rx_status {
	u64 mactime;
	u32 flag;
	u16 freq;
	u8 band;
	u8 encoding;
	u8 bw;
	u8 enc_flags;
	u8 rate_idx;
	u8 nss;
	s8 signal;
	u8 chains;
	s8 chain_signal[4];
	u8 antenna;
	u32 ampdu_reference;
};

#define IEEE80211_SKB_RXCB(skb) ((struct ieee80211_rx_status *)((skb)->cb))

struct ieee80211_tx_control {
	struct ieee80211_sta *sta;
};

struct ieee80211_tx_queue_params {
	u16 txop;
	u16 cw_min;
	u16 cw_max;
	u8 aifs;
	bool acm;
	bool uapsd;
};

struct ieee80211_low_level_stats {
	unsigned int dot11ACKFailureCount;
	unsigned int dot11RTSFailureCount;
	unsigned int dot11FCSErrorCount;
	unsigned int dot11RTSSuccessCount;
};

struct survey_info {
	struct ieee80211_channel *channel;
	u64 time;
	u64 time_busy;
	u64 time_rx;
	u64 time_tx;
	u32 filled;
	s8 noise;
};

#define SURVEY_INFO_NOISE_DBM BIT(0)
#define SURVEY_INFO_IN_USE    BIT(1)

struct ieee80211_ampdu_params {
	enum ieee80211_ampdu_mlme_action action;
	struct ieee80211_sta *sta;
	u16 tid;
	u16 ssn;
	u16 buf_size;
	bool amsdu;
	u16 timeout;
};

struct rate_info {
	u8 flags;
	u8 mcs;
	u16 legacy;
	u8 nss;
	u8 bw;
};

#define RATE_INFO_FLAGS_MCS             BIT(0)
#define RATE_INFO_FLAGS_VHT_MCS         BIT(1)
#define RATE_INFO_FLAGS_SHORT_GI        BIT(2)
#define RATE_INFO_FLAGS_60G             BIT(3)

struct ieee80211_hw {
	struct ieee80211_conf conf;
	struct wiphy *wiphy;
	const char *rate_control_algorithm;
	void *priv;
	unsigned long flags[BITS_TO_LONGS(NUM_IEEE80211_HW_FLAGS)];
	unsigned int extra_tx_headroom;
	unsigned int extra_beacon_tailroom;
	int vif_data_size;
	int sta_data_size;
	int chanctx_data_size;
	int txq_data_size;
	u16 queues;
	u16 max_listen_interval;
	s8 max_signal;
	u8 max_rates;
	u8 max_report_rates;
	u8 max_rate_tries;
	u8 max_rx_aggregation_subframes;
	u8 max_tx_aggregation_subframes;
	u8 offchannel_tx_hw_queue;
	u8 radiotap_mcs_details;
	u16 radiotap_vht_details;
	u8 max_tx_fragments;
	const struct ieee80211_ops *ops;
	void *haiku_hw_ctx;
};

static inline void _ieee80211_hw_set(struct ieee80211_hw *hw, enum ieee80211_hw_flags flg)
{
	__set_bit(flg, hw->flags);
}
#define ieee80211_hw_set(hw, flg) _ieee80211_hw_set((hw), IEEE80211_HW_##flg)

static inline bool _ieee80211_hw_check(struct ieee80211_hw *hw, enum ieee80211_hw_flags flg)
{
	return test_bit(flg, hw->flags);
}
#define ieee80211_hw_check(hw, flg) _ieee80211_hw_check((hw), IEEE80211_HW_##flg)

static inline void SET_IEEE80211_DEV(struct ieee80211_hw *hw, struct device *dev)
{
	hw->wiphy->dev = dev;
}

static inline void SET_IEEE80211_PERM_ADDR(struct ieee80211_hw *hw, const u8 *addr)
{
	ether_addr_copy(hw->wiphy->perm_addr, addr);
}

struct ieee80211_ops {
	void (*tx)(struct ieee80211_hw *hw, struct ieee80211_tx_control *control, struct sk_buff *skb);
	void (*wake_tx_queue)(struct ieee80211_hw *hw, struct ieee80211_txq *txq);
	bool (*can_aggregate_in_amsdu)(struct ieee80211_hw *hw, struct sk_buff *head, struct sk_buff *skb);
	int  (*start)(struct ieee80211_hw *hw);
	void (*stop)(struct ieee80211_hw *hw, bool suspend);
	int  (*add_interface)(struct ieee80211_hw *hw, struct ieee80211_vif *vif);
	void (*remove_interface)(struct ieee80211_hw *hw, struct ieee80211_vif *vif);
	int  (*config)(struct ieee80211_hw *hw, int radio_idx, u32 changed);
	void (*bss_info_changed)(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			struct ieee80211_bss_conf *info, u64 changed);
	void (*configure_filter)(struct ieee80211_hw *hw, unsigned int changed_flags,
			unsigned int *total_flags, u64 multicast);
	int  (*set_key)(struct ieee80211_hw *hw, enum set_key_cmd cmd,
			struct ieee80211_vif *vif, struct ieee80211_sta *sta,
			struct ieee80211_key_conf *key);
	void (*update_tkip_key)(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			struct ieee80211_key_conf *conf, struct ieee80211_sta *sta,
			u32 iv32, u16 *phase1key);
	int  (*conf_tx)(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			unsigned int link_id, u16 ac,
			const struct ieee80211_tx_queue_params *params);
	int  (*get_stats)(struct ieee80211_hw *hw, struct ieee80211_low_level_stats *stats);
	u64  (*get_tsf)(struct ieee80211_hw *hw, struct ieee80211_vif *vif);
	void (*set_tsf)(struct ieee80211_hw *hw, struct ieee80211_vif *vif, u64 tsf);
	int  (*set_tim)(struct ieee80211_hw *hw, struct ieee80211_sta *sta, bool set);
	void (*sta_notify)(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			enum sta_notify_cmd cmd, struct ieee80211_sta *sta);
	void (*release_buffered_frames)(struct ieee80211_hw *hw, struct ieee80211_sta *sta,
			u16 tids, int num_frames, enum ieee80211_frame_release_type reason,
			bool more_data);
	void (*sta_pre_rcu_remove)(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			struct ieee80211_sta *sta);
	int  (*sta_state)(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			struct ieee80211_sta *sta, enum ieee80211_sta_state old_state,
			enum ieee80211_sta_state new_state);
	void (*sw_scan_start)(struct ieee80211_hw *hw, struct ieee80211_vif *vif, const u8 *mac_addr);
	void (*sw_scan_complete)(struct ieee80211_hw *hw, struct ieee80211_vif *vif);
	void (*flush)(struct ieee80211_hw *hw, struct ieee80211_vif *vif, u32 queues, bool drop);
	int  (*get_survey)(struct ieee80211_hw *hw, int idx, struct survey_info *survey);
	int  (*ampdu_action)(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			struct ieee80211_ampdu_params *params);
	int  (*set_antenna)(struct ieee80211_hw *hw, int radio_idx, u32 tx_ant, u32 rx_ant);
	int  (*get_antenna)(struct ieee80211_hw *hw, int radio_idx, u32 *tx_ant, u32 *rx_ant);
	void (*rfkill_poll)(struct ieee80211_hw *hw);
	int  (*add_chanctx)(struct ieee80211_hw *hw, struct ieee80211_chanctx_conf *ctx);
	void (*remove_chanctx)(struct ieee80211_hw *hw, struct ieee80211_chanctx_conf *ctx);
	void (*change_chanctx)(struct ieee80211_hw *hw, struct ieee80211_chanctx_conf *ctx, u32 changed);
	int  (*assign_vif_chanctx)(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			struct ieee80211_bss_conf *link_conf, struct ieee80211_chanctx_conf *ctx);
	void (*unassign_vif_chanctx)(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			struct ieee80211_bss_conf *link_conf, struct ieee80211_chanctx_conf *ctx);
	int  (*switch_vif_chanctx)(struct ieee80211_hw *hw, void *vifs, int n_vifs, int mode);
};

/* mac80211 runtime functions implemented in mac80211_compat.c */
struct ieee80211_hw *ieee80211_alloc_hw(size_t priv_data_len, const struct ieee80211_ops *ops);
int  ieee80211_register_hw(struct ieee80211_hw *hw);
void ieee80211_unregister_hw(struct ieee80211_hw *hw);
void ieee80211_free_hw(struct ieee80211_hw *hw);

void ieee80211_rx_list(struct ieee80211_hw *hw, struct ieee80211_sta *sta,
		struct sk_buff *skb, struct list_head *list);
void ieee80211_rx_irqsafe(struct ieee80211_hw *hw, struct sk_buff *skb);
void ieee80211_tx_status_skb(struct ieee80211_hw *hw, struct sk_buff *skb);
void ieee80211_tx_status_irqsafe(struct ieee80211_hw *hw, struct sk_buff *skb);
void ieee80211_free_txskb(struct ieee80211_hw *hw, struct sk_buff *skb);
void ieee80211_tx_info_clear_status(struct ieee80211_tx_info *info);
void ieee80211_purge_tx_queue(struct ieee80211_hw *hw, struct sk_buff_head *skbs);

void ieee80211_wake_queue(struct ieee80211_hw *hw, int queue);
void ieee80211_stop_queue(struct ieee80211_hw *hw, int queue);
void ieee80211_wake_queues(struct ieee80211_hw *hw);
void ieee80211_stop_queues(struct ieee80211_hw *hw);

void ieee80211_queue_work(struct ieee80211_hw *hw, struct work_struct *work);
void ieee80211_queue_delayed_work(struct ieee80211_hw *hw, struct delayed_work *dwork,
		unsigned long delay);

struct ieee80211_rate *ieee80211_get_tx_rate(const struct ieee80211_hw *hw,
		const struct ieee80211_tx_info *c);
struct ieee80211_rate *ieee80211_get_rts_cts_rate(const struct ieee80211_hw *hw,
		const struct ieee80211_tx_info *c);
struct ieee80211_rate *ieee80211_get_response_rate(struct ieee80211_supported_band *sband,
		u32 basic_rates, int bitrate);
void ieee80211_get_tx_rates(struct ieee80211_vif *vif, struct ieee80211_sta *sta,
		struct sk_buff *skb, struct ieee80211_tx_rate *dest, int max_rates);
__le16 ieee80211_generic_frame_duration(struct ieee80211_hw *hw,
		struct ieee80211_vif *vif, enum nl80211_band band,
		size_t frame_len, struct ieee80211_rate *rate);
__le16 ieee80211_rts_duration(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		size_t frame_len, const struct ieee80211_tx_info *frame_txctl);
__le16 ieee80211_ctstoself_duration(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		size_t frame_len, const struct ieee80211_tx_info *frame_txctl);
void ieee80211_rts_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		const void *frame, size_t frame_len,
		const struct ieee80211_tx_info *frame_txctl,
		struct ieee80211_rts *rts);
void ieee80211_ctstoself_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		const void *frame, size_t frame_len,
		const struct ieee80211_tx_info *frame_txctl,
		struct ieee80211_cts *cts);

int ieee80211_channel_to_frequency(int chan, enum nl80211_band band);
int ieee80211_frequency_to_channel(int freq);
struct ieee80211_channel *ieee80211_get_channel(struct wiphy *wiphy, int freq);
u32 cfg80211_calculate_bitrate(struct rate_info *rate);
const struct element *cfg80211_find_elem(u8 eid, const u8 *ies, int len);
const u8 *cfg80211_find_ie(u8 eid, const u8 *ies, int len);

struct ieee80211_sta *ieee80211_find_sta(struct ieee80211_vif *vif, const u8 *addr);
struct ieee80211_sta *ieee80211_find_sta_by_ifaddr(struct ieee80211_hw *hw,
		const u8 *addr, const u8 *localaddr);
void ieee80211_iterate_stations_atomic(struct ieee80211_hw *hw,
		void (*iterator)(void *data, struct ieee80211_sta *sta), void *data);

/* TXQ / AMPDU / Beacon / PS / TKIP helpers */
void ieee80211_txq_schedule_start(struct ieee80211_hw *hw, u8 ac);
void ieee80211_txq_schedule_end(struct ieee80211_hw *hw, u8 ac);
struct ieee80211_txq *ieee80211_next_txq(struct ieee80211_hw *hw, u8 ac);
void ieee80211_return_txq(struct ieee80211_hw *hw, struct ieee80211_txq *txq, bool force);
void ieee80211_schedule_txq(struct ieee80211_hw *hw, struct ieee80211_txq *txq);
struct sk_buff *ieee80211_tx_dequeue(struct ieee80211_hw *hw, struct ieee80211_txq *txq);
void ieee80211_txq_get_depth(struct ieee80211_txq *txq, unsigned long *frame_cnt, unsigned long *byte_cnt);
void ieee80211_handle_wake_tx_queue(struct ieee80211_hw *hw, struct ieee80211_txq *txq);
struct sk_buff *ieee80211_tx_prepare_skb(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		struct sk_buff *skb, int band, struct ieee80211_sta **sta);

struct sk_buff *ieee80211_beacon_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif, unsigned int link_id);
struct sk_buff *ieee80211_pspoll_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif);
struct sk_buff *ieee80211_nullfunc_get(struct ieee80211_hw *hw, struct ieee80211_vif *vif, int link_id, bool qos_ok);
bool ieee80211_beacon_cntdwn_is_complete(struct ieee80211_vif *vif, unsigned int link_id);
void ieee80211_csa_finish(struct ieee80211_vif *vif, unsigned int link_id);
bool ieee80211_check_tim(const struct ieee80211_tim_ie *tim, u8 tim_len, u16 aid, bool check_mcast);

void ieee80211_sta_eosp(struct ieee80211_sta *sta);
void ieee80211_sta_set_buffered(struct ieee80211_sta *sta, u8 tid, bool buffered);
#define ieee80211_send_bar b43ac_ieee80211_send_bar
void b43ac_ieee80211_send_bar(struct ieee80211_vif *vif, u8 *ra, u16 tid, u16 ssn);
void ieee80211_stop_tx_ba_cb_irqsafe(struct ieee80211_vif *vif, const u8 *ra, u16 tid);
void ieee80211_get_tkip_p1k(struct ieee80211_key_conf *keyconf, struct sk_buff *skb, u16 *p1k);
void ieee80211_get_tkip_rx_p1k(struct ieee80211_key_conf *keyconf, const u8 *ta, u32 iv32, u16 *p1k);
void ieee80211_get_tkip_p2k(struct ieee80211_key_conf *keyconf, struct sk_buff *skb, u8 *p2k);
void ieee80211_radar_detected(struct ieee80211_hw *hw, struct ieee80211_chanctx_conf *chanctx_conf);
void ieee80211_recalc_radar_chanctx(struct ieee80211_hw *hw, struct ieee80211_chanctx_conf *chanctx_conf);
void ieee80211_tx_rate_update(struct ieee80211_hw *hw, struct ieee80211_sta *sta, struct ieee80211_tx_info *info);

int  ieee80211_emulate_add_chanctx(struct ieee80211_hw *hw, struct ieee80211_chanctx_conf *ctx);
void ieee80211_emulate_remove_chanctx(struct ieee80211_hw *hw, struct ieee80211_chanctx_conf *ctx);
void ieee80211_emulate_change_chanctx(struct ieee80211_hw *hw, struct ieee80211_chanctx_conf *ctx, u32 changed);
int  ieee80211_emulate_switch_vif_chanctx(struct ieee80211_hw *hw, void *vifs, int n_vifs, int mode);

#endif /* _NET_MAC80211_H */

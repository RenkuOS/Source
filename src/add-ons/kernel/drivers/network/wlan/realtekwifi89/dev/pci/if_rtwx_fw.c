/*
 * Copyright(c) 2019-2020  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Firmware of the RTL8852B: selecting the image from the multi-firmware
 * file, parsing its header (version 0), downloading it over the firmware
 * command channel, listing the firmware elements, and the first message
 * exchange with the running firmware over the H2C/C2H registers. Ported
 * from Linux v7.3.9 (commit d88db0afbbce) drivers/net/wireless/realtek/
 * rtw89: fw.c, fw.h, mac.c and rtw8852b.c. Those files are licensed
 * GPL-2.0 OR BSD-3-Clause; they are used here under BSD-3-Clause. The
 * comments give the file and line each function comes from.
 */


/* The compat headers need this order; it is the one mediatekwifi uses. */
#include <sys/param.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/rwlock.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/systm.h>
#include <sys/endian.h>

#include <sys/refcnt.h>
#include <sys/task.h>
#include <machine/bus.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include "if_rtwxvar.h"


/* Multi-firmware container (fw.h:4348-4372) */
#define RTW89_MFW_SIG				0xFF
#define RTW89_MFW_HDR_SIZE			16
#define RTW89_MFW_INFO_SIZE			16

/* enum rtw89_fw_type (core.h) */
#define RTW89_FW_NORMAL				1
#define RTW89_FW_NORMAL_CE			5

/* Firmware header version 0 (fw.h:575-634, 285-287) */
#define FW_HDR_SIZE					32
#define FW_HDR_SECTION_SIZE			16
#define FW_HDR_W1_MAJOR_VERSION		GENMASK(7, 0)
#define FW_HDR_W1_MINOR_VERSION		GENMASK(15, 8)
#define FW_HDR_W1_SUBVERSION		GENMASK(23, 16)
#define FW_HDR_W1_SUBINDEX			GENMASK(31, 24)
#define FW_HDR_W3_LEN				GENMASK(23, 16)
#define FW_HDR_W3_HDR_VER			GENMASK(31, 24)
#define FW_HDR_W6_SEC_NUM			GENMASK(15, 8)
#define FW_HDR_W7_PART_SIZE			GENMASK(15, 0)
#define FW_HDR_W7_DYN_HDR			BIT(16)
#define FW_HDR_W7_CMD_VERSERION		GENMASK(31, 24)
#define FWSECTION_HDR_W0_DL_ADDR	GENMASK(31, 0)
#define FWSECTION_HDR_W1_SECTIONTYPE	GENMASK(27, 24)
#define FWSECTION_HDR_W1_SEC_SIZE	GENMASK(23, 0)
#define FWSECTION_HDR_W1_CHECKSUM	BIT(28)
#define FWSECTION_HDR_W1_REDL		BIT(29)
#define FWDL_SECTION_MAX_NUM		10
#define FWDL_SECTION_CHKSUM_LEN		8
#define FWDL_SECTION_PER_PKT_LEN	2020
#define FWDL_SECURITY_SECTION_TYPE	9
#define FWDL_SECURITY_SIGLEN		512
#define FORMATTED_MSSC_MASK			GENMASK(7, 0)
#define FORMATTED_MSSC				0xFF

/* H2C header (fw.h:4673-4741) */
#define H2C_HEADER_LEN				8
#define H2C_HDR_CAT					GENMASK(1, 0)
#define H2C_HDR_CLASS				GENMASK(7, 2)
#define H2C_HDR_FUNC				GENMASK(15, 8)
#define H2C_HDR_DEL_TYPE			GENMASK(19, 16)
#define H2C_HDR_H2C_SEQ				GENMASK(31, 24)
#define H2C_HDR_TOTAL_LEN			GENMASK(13, 0)
#define H2C_HDR_REC_ACK				BIT(14)
#define H2C_HDR_DONE_ACK			BIT(15)
#define FWCMD_TYPE_H2C				0
#define H2C_CAT_MAC					0x1
#define H2C_CL_MAC_FWDL				0x3
#define H2C_FUNC_MAC_FWHDR_DL		0x0
#define H2C_CL_MAC_FW_OFLD			0x9
#define H2C_FUNC_OFLD_CFG			0x14
#define H2C_OFLD_CFG_LEN			8		// fw.c:5351
#define H2C_CAT_OUTSRC				0x2
#define H2C_CL_OUTSRC_RF_REG_A		0x8
#define H2C_CL_OUTSRC_RF_REG_B		0x9
#define RTWX_H2C_MAX_LEN			2000	// payload of one H2C slot

/* Firmware elements (fw.h:4380-4445, 4475-4482, 4570-4578) */
#define RTW89_FW_ELEMENT_ALIGN		16
#define RTW89_FW_ELEMENT_HDR_SIZE	32
#define RTW89_FW_ELEMENT_AID		12	// le16 aid
#define RTW89_FW_ELEMENT_REG2_IDX	24	// u.reg2.idx
#define RTW89_FW_ELEMENT_TXPWR_RFE	26	// u.txpwr.rfe_type
#define RTW89_FW_ELEMENT_TXPWR_ENT_SZ	27	// u.txpwr.ent_sz
#define RTW89_FW_ELEMENT_TXPWR_NUM	28	// le32 u.txpwr.num_ents
#define RTW89_TXPWR_CONF_DFLT_RFE_TYPE	0x0	// core.h:5355
#define RTW89_FW_ELEMENT_ID_NUM		RTWX_FW_ELEMENT_ID_NUM
#define RTW89_FW_ELEMENT_ID_BB_REG	2
#define RTW89_FW_ELEMENT_ID_BB_GAIN	3
#define RTW89_FW_ELEMENT_ID_RADIO_A	4
#define RTW89_FW_ELEMENT_ID_RADIO_B	5
#define RTW89_FW_ELEMENT_ID_RF_NCTL	8
#define RTW8852B_NEEDED_FW_ELEMENTS	(BIT(2) | BIT(4) | BIT(5) | BIT(8) \
	| BIT(9) | BIT(10) | BIT(11) | BIT(13) | BIT(14) | BIT(16) | BIT(17) \
	| BIT(18))

/* H2C and C2H registers (fw.h:25-166, rtw8852b.c:121-129, 1060-1064) */
#define RTW89_H2CREG_MAX			4
#define RTW89_C2HREG_MAX			4
#define RTW89_H2CREG_HDR_LEN		2
#define RTW89_C2HREG_HDR_LEN		2
#define RTW89_H2CREG_HDR_FUNC_MASK	GENMASK(6, 0)
#define RTW89_H2CREG_HDR_LEN_MASK	GENMASK(11, 8)
#define RTW89_H2CREG_GET_FEATURE_PART_NUM	GENMASK(23, 16)
#define RTW89_C2HREG_HDR_FUNC_MASK	GENMASK(6, 0)
#define RTW89_C2HREG_HDR_LEN_MASK	GENMASK(11, 8)
#define RTW89_FWCMD_H2CREG_FUNC_GET_FEATURE	3
#define RTW89_FWCMD_C2HREG_FUNC_PHY_CAP		3
#define RTW89_FWCMD_H2CREG_FUNC_SCH_TX_EN	5
#define RTW89_FWCMD_C2HREG_FUNC_TX_PAUSE_RPT	4
#define RTW89_H2CREG_SCH_TX_EN_W0_EN	GENMASK(31, 16)
#define RTW89_H2CREG_SCH_TX_EN_W1_MASK	GENMASK(15, 0)
#define RTW89_H2CREG_SCH_TX_EN_W1_BAND	BIT(16)
#define RTW89_H2CREG_SCH_TX_EN_SIZE	8		// struct rtw89_h2creg_sch_tx_en
#define RTW89_C2H_TIMEOUT			1000000
#define RTW89_C2HREG_PHYCAP_W0_RX_NSS	GENMASK(23, 16)
#define RTW89_C2HREG_PHYCAP_W0_BW	GENMASK(31, 24)
#define RTW89_C2HREG_PHYCAP_W1_TX_NSS	GENMASK(7, 0)
#define RTW89_C2HREG_PHYCAP_W1_PROT	GENMASK(15, 8)
#define RTW89_C2HREG_PHYCAP_W1_NIC	GENMASK(23, 16)
#define RTW89_C2HREG_PHYCAP_W1_WL_FUNC	GENMASK(31, 24)
#define RTW89_C2HREG_PHYCAP_W2_HW_TYPE	GENMASK(7, 0)
#define RTW89_C2HREG_PHYCAP_W3_ANT_TX_NUM	GENMASK(15, 8)
#define RTW89_C2HREG_PHYCAP_W3_ANT_RX_NUM	GENMASK(23, 16)
#define RTW89_C2HREG_PHYCAP_W3_BAND_SEL	GENMASK(31, 24)
#define H2C_COUNTER_REG				(R_AX_UDM1 + 1)
#define H2C_COUNTER_MASK			(B_AX_UDM1_HALMAC_H2C_DEQ_CNT_MASK >> 8)
#define C2H_COUNTER_MASK			(B_AX_UDM1_HALMAC_C2H_ENQ_CNT_MASK >> 8)

#define RTWX_FW_DOWNLOAD_RETRIES	5		// fw.c:2080


struct rtwx_fw_section {
	const uint8_t*	data;
	uint32_t		length;
	uint32_t		type;
	uint32_t		address;
};

struct rtwx_fw_bin_info {
	uint32_t				section_count;
	uint32_t				header_length;
	uint32_t				dynamic_header_length;
	uint32_t				part_size;
	struct rtwx_fw_section	sections[FWDL_SECTION_MAX_NUM];
};


static uint32_t
rtwx_le32(const uint8_t* data)
{
	return data[0] | (data[1] << 8) | (data[2] << 16)
		| ((uint32_t)data[3] << 24);
}


//	#pragma mark - recognize (fw.c:593-800)


/*!	rtw89_mfw_recognize(): the entry of \a type with the greatest cv not
	above the chip's, not an MP image.
*/
static status_t
rtwx_mfw_recognize(struct rtwx_softc* sc, const uint8_t* data, size_t size,
	uint8_t type, struct rtwx_firmware* firmware)
{
	if (size < RTW89_MFW_HDR_SIZE || data[0] != RTW89_MFW_SIG) {
		RTWX_LOG("fw: not a multi-firmware file");
		return B_BAD_DATA;
	}

	uint8_t count = data[1];
	if (count == 0
		|| (size_t)(RTW89_MFW_HDR_SIZE + count * RTW89_MFW_INFO_SIZE) > size) {
		RTWX_LOG("fw: bad multi-firmware header (%u entries)", count);
		return B_BAD_DATA;
	}

	const uint8_t* found = NULL;
	for (int i = 0; i < count; i++) {
		const uint8_t* info = data + RTW89_MFW_HDR_SIZE
			+ i * RTW89_MFW_INFO_SIZE;
		if (info[1] != type || info[0] > sc->sc_cv || info[2] != 0)
			continue;
		if (found == NULL || found[0] < info[0])
			found = info;
	}
	if (found == NULL)
		return B_ENTRY_NOT_FOUND;

	uint32_t shift = rtwx_le32(found + 4);
	uint32_t length = rtwx_le32(found + 8);
	if ((uint64_t)shift + length > size || length < FW_HDR_SIZE) {
		RTWX_LOG("fw: type %u out of the file", type);
		return B_BAD_DATA;
	}

	firmware->data = data + shift;
	firmware->size = length;
	firmware->type = type;
	firmware->cv = found[0];
	return B_OK;
}


/*!	rtw89_fw_recognize() for the normal firmware: the CE image first
	(try_ce_fw, rtw8852b.c:941), then the normal one; with
	rtw89_fw_update_ver() and its log line. Only header version 0 is
	supported.
*/
status_t
rtwx_fw_recognize(struct rtwx_softc* sc, const uint8_t* data, size_t size,
	struct rtwx_firmware* firmware)
{
	status_t status = rtwx_mfw_recognize(sc, data, size, RTW89_FW_NORMAL_CE,
		firmware);
	if (status == B_ENTRY_NOT_FOUND) {
		status = rtwx_mfw_recognize(sc, data, size, RTW89_FW_NORMAL,
			firmware);
	}
	if (status != B_OK) {
		if (status == B_ENTRY_NOT_FOUND)
			RTWX_LOG("fw: no suitable firmware found");
		return status;
	}

	uint32_t w1 = rtwx_le32(firmware->data + 4);
	uint32_t w3 = rtwx_le32(firmware->data + 12);
	uint32_t w7 = rtwx_le32(firmware->data + 28);
	if (FIELD_GET(FW_HDR_W3_HDR_VER, w3) != 0) {
		RTWX_LOG("fw: header version %u is not supported",
			FIELD_GET(FW_HDR_W3_HDR_VER, w3));
		return B_NOT_SUPPORTED;
	}

	firmware->major = FIELD_GET(FW_HDR_W1_MAJOR_VERSION, w1);
	firmware->minor = FIELD_GET(FW_HDR_W1_MINOR_VERSION, w1);
	firmware->sub = FIELD_GET(FW_HDR_W1_SUBVERSION, w1);
	firmware->index = FIELD_GET(FW_HDR_W1_SUBINDEX, w1);
	firmware->commit = rtwx_le32(firmware->data + 8);
	firmware->cmd_version = FIELD_GET(FW_HDR_W7_CMD_VERSERION, w7);

	RTWX_LOG("Firmware version %u.%u.%u.%u (%08x), cmd version %u, type %u, "
		"cv %u, %zu bytes", firmware->major, firmware->minor, firmware->sub,
		firmware->index, firmware->commit, firmware->cmd_version,
		firmware->type, firmware->cv, firmware->size);
	return B_OK;
}


//	#pragma mark - header (fw.c:140-216, 571-591)


/*!	rtw89_fw_hdr_parser_v0(). A security section is skipped over with its
	signatures (mssc * FWDL_SECURITY_SIGLEN bytes); the formatted MSSC pool
	and secure boot, which this chip does not use (efuse "secure boot no"),
	are not supported.
*/
static status_t
rtwx_fw_hdr_parser_v0(struct rtwx_softc* sc,
	const struct rtwx_firmware* firmware, struct rtwx_fw_bin_info* info)
{
	const uint8_t* fw = firmware->data;
	const uint8_t* end = fw + firmware->size;

	info->section_count = FIELD_GET(FW_HDR_W6_SEC_NUM, rtwx_le32(fw + 24));
	if (info->section_count == 0
		|| info->section_count > FWDL_SECTION_MAX_NUM) {
		RTWX_LOG("fw: invalid section count %u", info->section_count);
		return B_BAD_DATA;
	}

	uint32_t baseLength = FW_HDR_SIZE
		+ info->section_count * FW_HDR_SECTION_SIZE;
	if (baseLength > firmware->size) {
		RTWX_LOG("fw: header truncated");
		return B_BAD_DATA;
	}

	uint32_t w7 = rtwx_le32(fw + 28);
	info->part_size = FWDL_SECTION_PER_PKT_LEN;
	if ((w7 & FW_HDR_W7_DYN_HDR) != 0) {
		info->header_length = FIELD_GET(FW_HDR_W3_LEN, rtwx_le32(fw + 12));
		info->dynamic_header_length = info->header_length - baseLength;
		if (info->header_length < baseLength + 4
			|| info->header_length > firmware->size
			|| rtwx_le32(fw + baseLength) != info->dynamic_header_length) {
			RTWX_LOG("fw: invalid dynamic header length");
			return B_BAD_DATA;
		}
	} else {
		info->header_length = baseLength;
		info->dynamic_header_length = 0;
	}

	const uint8_t* bin = fw + info->header_length;
	for (uint32_t i = 0; i < info->section_count; i++) {
		const uint8_t* section = fw + FW_HDR_SIZE + i * FW_HDR_SECTION_SIZE;
		uint32_t w0 = rtwx_le32(section);
		uint32_t w1 = rtwx_le32(section + 4);
		uint32_t mssc = rtwx_le32(section + 8);
		struct rtwx_fw_section* info_section = &info->sections[i];

		info_section->type = FIELD_GET(FWSECTION_HDR_W1_SECTIONTYPE, w1);
		info_section->length = FIELD_GET(FWSECTION_HDR_W1_SEC_SIZE, w1);
		if ((w1 & FWSECTION_HDR_W1_CHECKSUM) != 0)
			info_section->length += FWDL_SECTION_CHKSUM_LEN;
		info_section->address = w0 & 0x1fffffff;
		info_section->data = bin;

		uint32_t signatureLength = 0;
		if (info_section->type == FWDL_SECURITY_SECTION_TYPE) {
			if ((mssc & FORMATTED_MSSC_MASK) == FORMATTED_MSSC) {
				RTWX_LOG("fw: formatted MSSC section is not supported");
				return B_NOT_SUPPORTED;
			}
			signatureLength = mssc * FWDL_SECURITY_SIGLEN;
		}

		RTWX_LOG("fw: section %u type %u length 0x%x address 0x%08x redl %d "
			"mssc %u", i, info_section->type, info_section->length,
			info_section->address, (w1 & FWSECTION_HDR_W1_REDL) != 0, mssc);

		if ((uint64_t)(bin - fw) + info_section->length + signatureLength
				> firmware->size) {
			RTWX_LOG("fw: section %u beyond the image", i);
			return B_BAD_DATA;
		}
		bin += info_section->length + signatureLength;
	}

	if (bin != end) {
		RTWX_LOG("fw: bin size mismatch");
		return B_BAD_DATA;
	}
	return B_OK;
}


//	#pragma mark - download (fw.c:1689-2088)


/*!	__rtw89_fw_download_hdr() with __rtw89_fw_download_tweak_hdr_v0() and
	rtw89_h2c_pkt_set_hdr_fwdl(): the header without its dynamic part, the
	part size set in w7, behind an 8-byte H2C header, sent without the
	download flag.
*/
static status_t
rtwx_fw_download_hdr(struct rtwx_softc* sc,
	const struct rtwx_firmware* firmware,
	const struct rtwx_fw_bin_info* info)
{
	uint8_t packet[H2C_HEADER_LEN + FW_HDR_SIZE
		+ FWDL_SECTION_MAX_NUM * FW_HDR_SECTION_SIZE];
	uint32_t length = info->header_length - info->dynamic_header_length;
	if (length > sizeof(packet) - H2C_HEADER_LEN)
		return B_BAD_DATA;

	memcpy(packet + H2C_HEADER_LEN, firmware->data, length);

	uint32_t* w7 = (uint32_t*)(packet + H2C_HEADER_LEN + 28);
	*w7 = htole32((le32toh(*w7) & ~FW_HDR_W7_PART_SIZE)
		| FIELD_PREP(FW_HDR_W7_PART_SIZE, info->part_size));

	uint32_t* header = (uint32_t*)packet;
	header[0] = htole32(FIELD_PREP(H2C_HDR_DEL_TYPE, FWCMD_TYPE_H2C)
		| FIELD_PREP(H2C_HDR_CAT, H2C_CAT_MAC)
		| FIELD_PREP(H2C_HDR_CLASS, H2C_CL_MAC_FWDL)
		| FIELD_PREP(H2C_HDR_FUNC, H2C_FUNC_MAC_FWHDR_DL)
		| FIELD_PREP(H2C_HDR_H2C_SEQ, 0));
	header[1] = htole32(FIELD_PREP(H2C_HDR_TOTAL_LEN,
		length + H2C_HEADER_LEN));

	RTWX_LOG("H2C: cat %u class %u func %u len %u: %02x %02x %02x %02x "
		"%02x %02x %02x %02x", H2C_CAT_MAC, H2C_CL_MAC_FWDL,
		H2C_FUNC_MAC_FWHDR_DL, length + H2C_HEADER_LEN, packet[8], packet[9],
		packet[10], packet[11], packet[12], packet[13], packet[14],
		packet[15]);

	status_t status = rtwx_pci_fwcmd_tx(sc, packet, length + H2C_HEADER_LEN,
		false);
	if (status != B_OK) {
		RTWX_LOG("fw: failed to send the header");
		return status;
	}

	// rtw89_fw_download_hdr() (fw.c:1817-1840)
	status = rtwx_fwdl_check_path_ready(sc, false);
	if (status != B_OK)
		return status;

	rtwx_write32(sc, R_AX_HALT_H2C_CTRL, 0);
	rtwx_write32(sc, R_AX_HALT_C2H_CTRL, 0);
	return B_OK;
}


/*!	rtw89_fw_download_main() and __rtw89_fw_download_main(): every section
	in packets of part_size bytes with the download flag, no H2C header.
	The AX generation checks for ready only after all of them.
*/
static status_t
rtwx_fw_download_main(struct rtwx_softc* sc,
	const struct rtwx_fw_bin_info* info)
{
	for (uint32_t i = 0; i < info->section_count; i++) {
		const struct rtwx_fw_section* section = &info->sections[i];
		const uint8_t* data = section->data;
		uint32_t residue = section->length;
		uint32_t packets = 0;

		while (residue > 0) {
			uint32_t length = min_c(residue, info->part_size);
			status_t status = rtwx_pci_fwcmd_tx(sc, data, length, true);
			if (status != B_OK) {
				RTWX_LOG("fw: failed to send section %u", i);
				return status;
			}
			data += length;
			residue -= length;
			packets++;
		}
		RTWX_LOG("fw: section %u sent in %u packets", i, packets);
	}
	return B_OK;
}


/*!	__rtw89_fw_download() (fw.c:2025-2073) for the normal firmware: WCPU
	off, WCPU on in download mode, H2C path ready, header, download path
	ready, sections, 5 ms, firmware ready.
*/
static status_t
rtwx_fw_download_once(struct rtwx_softc* sc,
	const struct rtwx_firmware* firmware)
{
	struct rtwx_fw_bin_info info;
	memset(&info, 0, sizeof(info));

	rtwx_mac_disable_cpu(sc);
	status_t status = rtwx_mac_enable_cpu(sc, 0, true);
	if (status != B_OK) {
		RTWX_LOG("fw: cannot enable the WCPU");
		return status;
	}

	// rtw89_fw_download_suit() (fw.c:1989-2022);
	// rtw89_fwdl_secure_idmem_share_mode_ax() does nothing without secure
	// boot (mac.c:7437-7447)
	status = rtwx_fw_hdr_parser_v0(sc, firmware, &info);
	if (status == B_OK) {
		status = rtwx_fwdl_check_path_ready(sc, true);
		if (status != B_OK)
			RTWX_LOG("fw: H2C path ready failed");
	}
	if (status == B_OK)
		status = rtwx_fw_download_hdr(sc, firmware, &info);
	if (status == B_OK)
		status = rtwx_fw_download_main(sc, &info);

	if (status == B_OK) {
		sc->sc_h2c_counter = 0;
		sc->sc_c2h_counter = 0;
		sc->sc_h2c_seq = 0;
		rtwx_delay(5000);
		status = rtwx_fw_check_rdy(sc);
		if (status != B_OK)
			RTWX_LOG("fw: download firmware fail");
	}

	if (status != B_OK && !sc->sc_gone)
		rtwx_fw_dl_fail_dump(sc);
	return status;
}


/*!	rtw89_fw_download() (fw.c:2075-2088): up to five tries. */
status_t
rtwx_fw_download(struct rtwx_softc* sc, const struct rtwx_firmware* firmware)
{
	if (sc->sc_efuse.secure_boot) {
		RTWX_LOG("fw: secure boot is not supported");
		return B_NOT_SUPPORTED;
	}

	status_t status = B_ERROR;
	for (int retry = 0; retry < RTWX_FW_DOWNLOAD_RETRIES; retry++) {
		status = rtwx_fw_download_once(sc, firmware);
		if (status == B_OK || sc->sc_gone)
			break;
		RTWX_LOG("fw: download try %d failed: %s", retry + 1,
			strerror(status));
	}
	return status;
}


//	#pragma mark - elements (fw.c:1592-1662)


static const char* const kElementNames[RTW89_FW_ELEMENT_ID_NUM] = {
	"BBMCU0", "BBMCU1", "BB_REG", "BB_GAIN", "RADIO_A", "RADIO_B",
	"RADIO_C", "RADIO_D", "RF_NCTL", "TXPWR_BYRATE", "TXPWR_LMT_2GHZ",
	"TXPWR_LMT_5GHZ", "TXPWR_LMT_6GHZ", "TXPWR_LMT_RU_2GHZ",
	"TXPWR_LMT_RU_5GHZ", "TXPWR_LMT_RU_6GHZ", "TX_SHAPE_LMT",
	"TX_SHAPE_LMT_RU", "TXPWR_TRK", "RFKLOG_FMT", "REGD",
	"TXPWR_DA_LMT_2GHZ", "TXPWR_DA_LMT_5GHZ", "TXPWR_DA_LMT_6GHZ",
	"TXPWR_DA_LMT_RU_2GHZ", "TXPWR_DA_LMT_RU_5GHZ", "TXPWR_DA_LMT_RU_6GHZ",
	"AFE_PWR_SEQ", "DIAG_MAC", "TX_COMP",
};


/*!	rtw89_build_phy_tbl_from_elm() (fw.c:1130-1203) for the BB, BB gain,
	radio A/B and NCTL tables: the first element of each kind is taken,
	unless its aid is set (the 8852B has no aid, hal->aid stays 0,
	core.c:7136-7151). A radio table goes to the slot of its u.reg2.idx and
	is for the path of its element ID.
*/
static void
rtwx_fw_record_phy_table(struct rtwx_softc* sc, const uint8_t* header,
	uint32_t id, uint32_t length)
{
	struct rtwx_phy_table* table;
	uint8_t path = 0;

	switch (id) {
		case RTW89_FW_ELEMENT_ID_BB_REG:
			table = &sc->sc_bb_table;
			break;
		case RTW89_FW_ELEMENT_ID_BB_GAIN:
			table = &sc->sc_bb_gain_table;
			break;
		case RTW89_FW_ELEMENT_ID_RADIO_A:
		case RTW89_FW_ELEMENT_ID_RADIO_B:
		{
			uint8_t index = header[RTW89_FW_ELEMENT_REG2_IDX];
			if (index >= RTWX_RF_PATH_NUM) {
				RTWX_LOG("fw: radio element for path %u ignored", index);
				return;
			}
			table = &sc->sc_rf_table[index];
			path = id - RTW89_FW_ELEMENT_ID_RADIO_A;
			break;
		}
		case RTW89_FW_ELEMENT_ID_RF_NCTL:
			table = &sc->sc_nctl_table;
			break;
		default:
			return;
	}

	uint16_t aid = header[RTW89_FW_ELEMENT_AID]
		| (header[RTW89_FW_ELEMENT_AID + 1] << 8);
	if (aid != 0 || table->regs != NULL)
		return;

	table->regs = header + RTW89_FW_ELEMENT_HDR_SIZE;
	table->count = length / 8;
	table->rf_path = path;
}


/*!	rtw89_fw_recognize_txpwr_from_elm() (fw.c:1206-1250): of the TX power
	elements of one kind, the last one for the card's RFE type is taken;
	without one, the default (RFE type 0) one.
*/
static void
rtwx_fw_record_txpwr(struct rtwx_softc* sc, const uint8_t* header,
	uint32_t id)
{
	uint16_t aid = header[RTW89_FW_ELEMENT_AID]
		| (header[RTW89_FW_ELEMENT_AID + 1] << 8);
	if (aid != 0)
		return;

	struct rtwx_txpwr_conf* conf = &sc->sc_txpwr[id];
	uint8_t rfe = header[RTW89_FW_ELEMENT_TXPWR_RFE];
	if (rfe != sc->sc_efuse.rfe_type
		&& (rfe != RTW89_TXPWR_CONF_DFLT_RFE_TYPE || (conf->data != NULL
			&& conf->rfe_type != RTW89_TXPWR_CONF_DFLT_RFE_TYPE)))
		return;

	conf->rfe_type = rfe;
	conf->ent_sz = header[RTW89_FW_ELEMENT_TXPWR_ENT_SZ];
	conf->num_ents = rtwx_le32(header + RTW89_FW_ELEMENT_TXPWR_NUM);
	conf->data = header + RTW89_FW_ELEMENT_HDR_SIZE;
}


/*!	The walk of rtw89_fw_recognize_elements(): the elements follow the last
	multi-firmware image, 16-byte aligned, each a 32-byte header and its
	contents. Every element is listed; the PHY tables and the TX power
	tables for this card are recorded (they point into \a data, which must
	stay loaded while they are used). For the TX power tables the RFE type
	each instance is for is shown. The 8852B accepts the absence of
	elements ("transition", rtw8852b.c:945-946).
*/
void
rtwx_fw_recognize_elements(struct rtwx_softc* sc, const uint8_t* data,
	size_t size)
{
	uint8_t count = data[1];
	const uint8_t* last = data + RTW89_MFW_HDR_SIZE
		+ (count - 1) * RTW89_MFW_INFO_SIZE;
	uint64_t offset = (uint64_t)rtwx_le32(last + 4) + rtwx_le32(last + 8);
	offset = roundup(offset, RTW89_FW_ELEMENT_ALIGN);

	uint32_t present = 0;
	int elements = 0;
	while (offset + RTW89_FW_ELEMENT_HDR_SIZE < size) {
		const uint8_t* header = data + offset;
		uint32_t id = rtwx_le32(header);
		uint32_t length = rtwx_le32(header + 4);
		if (offset + RTW89_FW_ELEMENT_HDR_SIZE + length > size) {
			RTWX_LOG("fw: element size exceeds the file");
			break;
		}

		const char* name = id < RTW89_FW_ELEMENT_ID_NUM
			? kElementNames[id] : "unknown";
		if (id >= 9 && id <= 17) {
			uint8_t rfe = header[RTW89_FW_ELEMENT_TXPWR_RFE];
			RTWX_LOG("fw: element %s (%u) version %02x%02x%02x%02x, %u bytes, "
				"RFE type %u%s", name, id, header[8], header[9], header[10],
				header[11], length, rfe,
				rfe == sc->sc_efuse.rfe_type ? " (this card)"
					: rfe == RTW89_TXPWR_CONF_DFLT_RFE_TYPE
						? " (default)" : "");
		} else {
			RTWX_LOG("fw: element %s (%u) version %02x%02x%02x%02x, %u bytes",
				name, id, header[8], header[9], header[10], header[11],
				length);
		}
		if (id < 32)
			present |= BIT(id);
		elements++;

		if (id <= RTW89_FW_ELEMENT_ID_RF_NCTL)
			rtwx_fw_record_phy_table(sc, header, id, length);
		else if ((id >= 9 && id <= 17) || (id >= 21 && id <= 26))
			rtwx_fw_record_txpwr(sc, header, id);

		offset += RTW89_FW_ELEMENT_HDR_SIZE + length;
		offset = roundup(offset, RTW89_FW_ELEMENT_ALIGN);
	}

	uint32_t missing = RTW8852B_NEEDED_FW_ELEMENTS & ~present;
	RTWX_LOG("fw: %d elements, present 0x%08x, needed elements missing "
		"0x%08x", elements, present, missing);

	RTWX_LOG("fw: tables: BB %u, BB gain %u, radio A %u (path %u), radio B "
		"%u (path %u), NCTL %u entries", sc->sc_bb_table.count,
		sc->sc_bb_gain_table.count, sc->sc_rf_table[0].count,
		sc->sc_rf_table[0].rf_path, sc->sc_rf_table[1].count,
		sc->sc_rf_table[1].rf_path, sc->sc_nctl_table.count);
	for (int id = 0; id < RTW89_FW_ELEMENT_ID_NUM; id++) {
		const struct rtwx_txpwr_conf* conf = &sc->sc_txpwr[id];
		if (conf->data == NULL)
			continue;
		RTWX_LOG("fw: txpwr %s for card RFE type %u: element of RFE type %u%s,"
			" %u entries of %u bytes", kElementNames[id],
			sc->sc_efuse.rfe_type, conf->rfe_type,
			conf->rfe_type == sc->sc_efuse.rfe_type ? "" : " (default)",
			conf->num_ents, conf->ent_sz);
	}
}


//	#pragma mark - H2C/C2H registers (fw.c:9210-9312, mac.c:3177-3270)


/* rtw89_fw_write_h2c_reg() */
static status_t
rtwx_fw_write_h2c_reg(struct rtwx_softc* sc, uint8_t function,
	uint32_t contentLength, uint32_t words[RTW89_H2CREG_MAX], bool log)
{
	bigtime_t waited = 0;
	while (rtwx_read8(sc, R_AX_H2CREG_CTRL) != 0) {
		if (sc->sc_gone)
			return B_DEV_NOT_READY;
		if (waited >= 5000) {
			RTWX_LOG("fw: firmware does not process h2c registers");
			return B_TIMED_OUT;
		}
		rtwx_delay(1000);
		waited += 1000;
	}

	uint32_t length = (contentLength + RTW89_H2CREG_HDR_LEN + 3) / 4;
	words[0] = (words[0] & ~(RTW89_H2CREG_HDR_FUNC_MASK
			| RTW89_H2CREG_HDR_LEN_MASK))
		| FIELD_PREP(RTW89_H2CREG_HDR_FUNC_MASK, function)
		| FIELD_PREP(RTW89_H2CREG_HDR_LEN_MASK, length);

	for (int i = 0; i < RTW89_H2CREG_MAX; i++)
		rtwx_write32(sc, R_AX_H2CREG_DATA0 + 4 * i, words[i]);

	sc->sc_h2c_counter++;
	rtwx_write8_mask(sc, H2C_COUNTER_REG, H2C_COUNTER_MASK,
		sc->sc_h2c_counter);
	rtwx_write8(sc, R_AX_H2CREG_CTRL, B_AX_H2CREG_TRIGGER);

	if (log) {
		RTWX_LOG("H2C reg: func %u len %u: %08x %08x %08x %08x", function,
			length, words[0], words[1], words[2], words[3]);
	}
	return B_OK;
}


/* rtw89_fw_read_c2h_reg() */
static status_t
rtwx_fw_read_c2h_reg(struct rtwx_softc* sc, uint8_t* _function,
	uint32_t words[RTW89_C2HREG_MAX], bool log)
{
	bigtime_t waited = 0;
	while (rtwx_read8(sc, R_AX_C2HREG_CTRL) == 0) {
		if (sc->sc_gone)
			return B_DEV_NOT_READY;
		if (waited >= RTW89_C2H_TIMEOUT) {
			RTWX_LOG("fw: c2h reg timeout");
			return B_TIMED_OUT;
		}
		rtwx_delay(1);
		waited++;
	}

	for (int i = 0; i < RTW89_C2HREG_MAX; i++)
		words[i] = rtwx_read32_data(sc, R_AX_C2HREG_DATA0 + 4 * i);
	rtwx_write8(sc, R_AX_C2HREG_CTRL, 0);

	*_function = FIELD_GET(RTW89_C2HREG_HDR_FUNC_MASK, words[0]);
	uint32_t length = (FIELD_GET(RTW89_C2HREG_HDR_LEN_MASK, words[0]) << 2)
		- RTW89_C2HREG_HDR_LEN;

	sc->sc_c2h_counter++;
	rtwx_write8_mask(sc, H2C_COUNTER_REG, C2H_COUNTER_MASK,
		sc->sc_c2h_counter);

	if (log) {
		RTWX_LOG("C2H reg: func %u len %u: %08x %08x %08x %08x", *_function,
			length, words[0], words[1], words[2], words[3]);
	}
	return B_OK;
}


/*!	rtw89_mac_setup_phycap() for the AX generation: part 0 only, read with
	rtw89_mac_read_phycap() (a GET_FEATURE H2C register message answered by
	a PHY_CAP C2H register message). The capabilities are logged.
*/
status_t
rtwx_mac_setup_phycap(struct rtwx_softc* sc)
{
	uint32_t h2c[RTW89_H2CREG_MAX] = {
		FIELD_PREP(RTW89_H2CREG_GET_FEATURE_PART_NUM, 0), 0, 0, 0
	};
	status_t status = rtwx_fw_write_h2c_reg(sc,
		RTW89_FWCMD_H2CREG_FUNC_GET_FEATURE, 0, h2c, true);
	if (status != B_OK)
		return status;

	uint32_t c2h[RTW89_C2HREG_MAX];
	uint8_t function;
	status = rtwx_fw_read_c2h_reg(sc, &function, c2h, true);
	if (status != B_OK)
		return status;
	if (function != RTW89_FWCMD_C2HREG_FUNC_PHY_CAP) {
		RTWX_LOG("fw: expected a PHY_CAP answer, got function %u", function);
		return B_BAD_DATA;
	}

	// rtw89_mac_setup_phycap_part0() (mac.c:3227-3270): RX on path B only
	// if the firmware reports one RX antenna; the chip has two streams
	uint32_t rxNss = FIELD_GET(RTW89_C2HREG_PHYCAP_W0_RX_NSS, c2h[0]);
	sc->sc_rx_nss = rxNss != 0 ? min_c(rxNss, 2) : 2;
	sc->sc_antenna_rx
		= FIELD_GET(RTW89_C2HREG_PHYCAP_W3_ANT_RX_NUM, c2h[3]) == 1 ? 2 : 0;

	RTWX_LOG("phycap: rx nss %u, tx nss %u, bw %u, protocol %u, nic %u, wl "
		"func %u, hw type %u, antennas tx %u rx %u, band sel %u",
		FIELD_GET(RTW89_C2HREG_PHYCAP_W0_RX_NSS, c2h[0]),
		FIELD_GET(RTW89_C2HREG_PHYCAP_W1_TX_NSS, c2h[1]),
		FIELD_GET(RTW89_C2HREG_PHYCAP_W0_BW, c2h[0]),
		FIELD_GET(RTW89_C2HREG_PHYCAP_W1_PROT, c2h[1]),
		FIELD_GET(RTW89_C2HREG_PHYCAP_W1_NIC, c2h[1]),
		FIELD_GET(RTW89_C2HREG_PHYCAP_W1_WL_FUNC, c2h[1]),
		FIELD_GET(RTW89_C2HREG_PHYCAP_W2_HW_TYPE, c2h[2]),
		FIELD_GET(RTW89_C2HREG_PHYCAP_W3_ANT_TX_NUM, c2h[3]),
		FIELD_GET(RTW89_C2HREG_PHYCAP_W3_ANT_RX_NUM, c2h[3]),
		FIELD_GET(RTW89_C2HREG_PHYCAP_W3_BAND_SEL, c2h[3]));
	return B_OK;
}


//	#pragma mark - H2C packets (fw.c:1664-1687, 5352-5381)


/*!	rtw89_h2c_pkt_set_hdr() and rtw89_h2c_tx(): an 8-byte H2C header
	(delivery type, category, class, function, sequence number, total
	length, receive and done ack requests) in front of \a payload, sent
	on the firmware command channel. On the AX generation every fourth
	H2C asks for a receive ack. Every H2C is logged.
*/
status_t
rtwx_fw_h2c_send(struct rtwx_softc* sc, uint8_t category, uint8_t class_,
	uint8_t function, bool recAck, bool doneAck, const void* payload,
	uint32_t length)
{
	if (length > RTWX_H2C_MAX_LEN)
		return B_BAD_VALUE;
	uint8_t* packet = (uint8_t*)malloc(H2C_HEADER_LEN + length, M_DEVBUF,
		M_NOWAIT);
	if (packet == NULL)
		return B_NO_MEMORY;

	if (sc->sc_h2c_seq % 4 == 0)
		recAck = true;

	uint32_t* header = (uint32_t*)packet;
	header[0] = htole32(FIELD_PREP(H2C_HDR_DEL_TYPE, FWCMD_TYPE_H2C)
		| FIELD_PREP(H2C_HDR_CAT, category)
		| FIELD_PREP(H2C_HDR_CLASS, class_)
		| FIELD_PREP(H2C_HDR_FUNC, function)
		| FIELD_PREP(H2C_HDR_H2C_SEQ, sc->sc_h2c_seq));
	header[1] = htole32(FIELD_PREP(H2C_HDR_TOTAL_LEN, length + H2C_HEADER_LEN)
		| (recAck ? H2C_HDR_REC_ACK : 0) | (doneAck ? H2C_HDR_DONE_ACK : 0));
	memcpy(packet + H2C_HEADER_LEN, payload, length);

	RTWX_LOG("H2C: cat %u class %u func %u len %u seq %u rack %d dack %d",
		category, class_, function, length + H2C_HEADER_LEN, sc->sc_h2c_seq,
		recAck, doneAck);
	sc->sc_h2c_seq++;

	status_t status = rtwx_pci_fwcmd_tx(sc, packet, length + H2C_HEADER_LEN,
		false);
	free(packet, M_DEVBUF, H2C_HEADER_LEN + length);
	if (status != B_OK)
		RTWX_LOG("fw: failed to send h2c");
	return status;
}


/*!	rtw89_fw_h2c_set_ofld_cfg() (fw.c:5352-5381), the last H2C of
	rtw89_mac_init() (mac.c:4394). rtw89_fw_send_all_early_h2c() before it
	sends what debugfs queued, nothing here.
*/
status_t
rtwx_fw_h2c_set_ofld_cfg(struct rtwx_softc* sc)
{
	static const uint8_t kConfig[H2C_OFLD_CFG_LEN]
		= { 0x09, 0x00, 0x00, 0x00, 0x5e, 0x00, 0x00, 0x00 };

	return rtwx_fw_h2c_send(sc, H2C_CAT_MAC, H2C_CL_MAC_FW_OFLD,
		H2C_FUNC_OFLD_CFG, false, true, kConfig, sizeof(kConfig));
}


/*!	rtw89_fw_h2c_rf_reg() (fw.c:8122-8153): one page of the RF registers
	rtw89_phy_cofig_rf_reg_store() collected, for the firmware.
*/
status_t
rtwx_fw_h2c_rf_reg(struct rtwx_softc* sc, uint8_t path, uint8_t page,
	const uint32_t* data, uint32_t count)
{
	return rtwx_fw_h2c_send(sc, H2C_CAT_OUTSRC,
		path == 0 ? H2C_CL_OUTSRC_RF_REG_A : H2C_CL_OUTSRC_RF_REG_B, page,
		false, false, data, count * 4);
}


/*!	rtw89_hw_sch_tx_en_h2c() (mac.c:3336-3361): sets the TX enable bits of
	\a mask of band 0 to \a txEnable through the firmware (a SCH_TX_EN H2C
	register message answered by a TX_PAUSE_RPT C2H register message), as
	rtw89 does once the firmware runs. Not logged per message: the RF
	calibrations do this around every step.
*/
status_t
rtwx_fw_sch_tx_en(struct rtwx_softc* sc, uint16_t txEnable, uint16_t mask)
{
	uint32_t h2c[RTW89_H2CREG_MAX] = {
		FIELD_PREP(RTW89_H2CREG_SCH_TX_EN_W0_EN, txEnable),
		FIELD_PREP(RTW89_H2CREG_SCH_TX_EN_W1_MASK, mask)
			| FIELD_PREP(RTW89_H2CREG_SCH_TX_EN_W1_BAND, 0),
		0, 0
	};
	status_t status = rtwx_fw_write_h2c_reg(sc,
		RTW89_FWCMD_H2CREG_FUNC_SCH_TX_EN,
		RTW89_H2CREG_SCH_TX_EN_SIZE - RTW89_H2CREG_HDR_LEN, h2c, false);
	if (status != B_OK)
		return status;

	uint32_t c2h[RTW89_C2HREG_MAX];
	uint8_t function;
	status = rtwx_fw_read_c2h_reg(sc, &function, c2h, false);
	if (status != B_OK)
		return status;
	if (function != RTW89_FWCMD_C2HREG_FUNC_TX_PAUSE_RPT) {
		RTWX_LOG("fw: expected a TX_PAUSE_RPT answer, got function %u",
			function);
		return B_BAD_DATA;
	}
	return B_OK;
}

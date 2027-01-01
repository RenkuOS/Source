/*
 * Copyright 2026 RenkuOS Contributors
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _USB3_LPM_H
#define _USB3_LPM_H


#include <stddef.h>
#include <stdint.h>


// USB 3.2 spec Table 9-5, 9-11, 9-12, 9-14, 9-6, §9.4.12
#define USB_DESCRIPTOR_BOS					0x0f
#define USB_DESCRIPTOR_DEVICE_CAPABILITY	0x10
#define USB_CAP_TYPE_SUPERSPEED				0x03

#define USB_REQUEST_SET_SEL					48
#define USB_FEATURE_U1_ENABLE				48
#define USB_FEATURE_U2_ENABLE				49

#define USB3_MAX_U1_EXIT_LATENCY_US			10U
#define USB3_MAX_U2_EXIT_LATENCY_US			2047U
#define USB3_U1_TIMEOUT_MAX					0x7fU
#define USB3_U2_TIMEOUT_MAX					0xfeU
// Minimum host-initiated U2 inactivity timeout in 256 us units
// (64 * 256 us = 16,384 us, ~16.4 ms) so inter-phase and inter-command gaps
// in active bulk-only storage traffic stay in U0 without thrashing the link.
#define USB3_U2_MIN_TIMEOUT_UNITS			64U
#define USB3_BOS_MAX_LENGTH					512U

// xHCI PORTSC bits checked before programming PORTPMSC U1/U2 timeouts
// (xHCI 1.2 §5.4.8): PED (bit 1) must be set and PR (bit 4) must be clear.
#define XHCI_PORTSC_PED						(1U << 1)
#define XHCI_PORTSC_PR						(1U << 4)

// Conservative host exit latencies when root hub does not advertise smaller
// values via the standard USB 3.0 hub descriptor (USB 3.2 spec Table 9-14 /
// xHCI 1.2 HCSPARAMS3).
#define USB3_U1_DEFAULT_HOST_LATENCY_US		10U
#define USB3_U2_DEFAULT_HOST_LATENCY_US		512U


struct usb3_ss_cap {
	bool		valid;
	uint8_t		u1_dev_exit_lat;
	uint16_t	u2_dev_exit_lat;
};


struct usb3_lpm_timeouts {
	uint8_t		u1_timeout;
	uint8_t		u2_timeout;
};


static inline bool
usb3_parse_bos_ss_cap(const uint8_t* bos, size_t bosLen, usb3_ss_cap* out)
{
	if (out == NULL)
		return false;

	out->valid = false;
	out->u1_dev_exit_lat = 0;
	out->u2_dev_exit_lat = 0;

	if (bos == NULL || bosLen < 5)
		return false;

	uint8_t headerLen = bos[0];
	if (headerLen < 5 || bos[1] != USB_DESCRIPTOR_BOS)
		return false;

	uint16_t totalLen = (uint16_t)bos[2] | ((uint16_t)bos[3] << 8);
	if (totalLen < headerLen || totalLen > bosLen)
		return false;

	size_t offset = headerLen;
	while (offset + 3 <= totalLen) {
		uint8_t capLen = bos[offset];
		if (capLen < 3 || offset + capLen > totalLen)
			break;

		if (bos[offset + 1] == USB_DESCRIPTOR_DEVICE_CAPABILITY
			&& bos[offset + 2] == USB_CAP_TYPE_SUPERSPEED
			&& capLen >= 10) {
			uint8_t u1 = bos[offset + 7];
			uint16_t u2 = (uint16_t)bos[offset + 8]
				| ((uint16_t)bos[offset + 9] << 8);

			if (u1 > USB3_MAX_U1_EXIT_LATENCY_US)
				u1 = 0;
			if (u2 > USB3_MAX_U2_EXIT_LATENCY_US)
				u2 = 0;

			out->valid = true;
			out->u1_dev_exit_lat = u1;
			out->u2_dev_exit_lat = u2;
			return true;
		}

		offset += capLen;
	}

	return false;
}


static inline void
usb3_compute_lpm_timeouts(const usb3_ss_cap* cap, bool hasPeriodicEndpoint,
	usb3_lpm_timeouts* out)
{
	if (out == NULL)
		return;

	out->u1_timeout = 0;
	out->u2_timeout = 0;

	// Skip U1/U2 when any periodic (isochronous or interrupt) endpoint is
	// active, since xHCI Slot Context Max Exit Latency is not yet programmed.
	if (cap == NULL || !cap->valid || hasPeriodicEndpoint)
		return;

	// Leave U1 disabled (u1_timeout = 0) and rely on host-initiated U2
	// directly from U0 (xHCI 1.2 Table 5-28): the maximum U1 timeout is only
	// 127 us, which is shorter than inter-phase/inter-command pauses on
	// bulk-only USB 3.0 storage devices and causes ~30% sequential throughput
	// drops and 2x 4 KiB read latency regressions. A >= 16.4 ms host-initiated
	// U2 timeout keeps active bulk I/O in U0 while putting idle links into
	// deeper U2.
	//
	// Treating 0 exit latency as disabled is a deliberate safety quirk
	// (matching Linux): many buggy USB 3.0 devices report 0 when they do
	// not reliably support U1/U2, even though USB 3.2 Table 9-15 defines 0
	// as "< 1 us".
	if (cap->u2_dev_exit_lat > 0
		&& cap->u2_dev_exit_lat <= USB3_MAX_U2_EXIT_LATENCY_US) {
		uint32_t totalU2Us = (uint32_t)cap->u2_dev_exit_lat
			+ USB3_U2_DEFAULT_HOST_LATENCY_US;
		uint32_t units = (totalU2Us * 2U + 255U) / 256U;
		if (units < USB3_U2_MIN_TIMEOUT_UNITS)
			units = USB3_U2_MIN_TIMEOUT_UNITS;
		if (units > USB3_U2_TIMEOUT_MAX)
			units = USB3_U2_TIMEOUT_MAX;
		out->u2_timeout = (uint8_t)units;
	}
}


// Build the 6-byte SET_SEL payload (USB 3.2 §9.4.12, Table 9-8) for a
// SuperSpeed device directly attached to the root hub (0 intermediate hubs).
static inline void
usb3_build_set_sel_data(const usb3_ss_cap* cap, uint8_t out[6])
{
	uint8_t u1Lat = 0;
	uint16_t u2Lat = 0;
	if (cap != NULL && cap->valid) {
		if (cap->u1_dev_exit_lat > 0
			&& cap->u1_dev_exit_lat <= USB3_MAX_U1_EXIT_LATENCY_US) {
			uint32_t u1 = (uint32_t)cap->u1_dev_exit_lat
				+ USB3_U1_DEFAULT_HOST_LATENCY_US;
			u1Lat = u1 > 0xffU ? 0xffU : (uint8_t)u1;
		}
		if (cap->u2_dev_exit_lat > 0
			&& cap->u2_dev_exit_lat <= USB3_MAX_U2_EXIT_LATENCY_US) {
			uint32_t u2 = (uint32_t)cap->u2_dev_exit_lat
				+ USB3_U2_DEFAULT_HOST_LATENCY_US;
			u2Lat = u2 > 0xffffU ? 0xffffU : (uint16_t)u2;
		}
	}

	// For a root-hub-attached device with no periodic endpoints, PEL == SEL.
	out[0] = u1Lat;
	out[1] = u1Lat;
	out[2] = (uint8_t)(u2Lat & 0xffU);
	out[3] = (uint8_t)((u2Lat >> 8) & 0xffU);
	out[4] = (uint8_t)(u2Lat & 0xffU);
	out[5] = (uint8_t)((u2Lat >> 8) & 0xffU);
}


static inline bool
xhci_portsc_allows_lpm(uint32_t rawPortSc)
{
	return (rawPortSc & XHCI_PORTSC_PED) != 0
		&& (rawPortSc & XHCI_PORTSC_PR) == 0;
}


static inline uint32_t
xhci_portpmsc_set_u1_timeout(uint32_t currentPortPmsc, uint8_t timeout)
{
	return (currentPortPmsc & ~0x000000ffU) | (uint32_t)timeout;
}


static inline uint32_t
xhci_portpmsc_set_u2_timeout(uint32_t currentPortPmsc, uint8_t timeout)
{
	return (currentPortPmsc & ~0x0000ff00U) | ((uint32_t)timeout << 8);
}


#endif	// _USB3_LPM_H

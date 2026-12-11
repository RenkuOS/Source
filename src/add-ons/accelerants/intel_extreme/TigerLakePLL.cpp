/*
 * Copyright 2024, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 */

#include "TigerLakePLL.h"

#include "accelerant.h"

#include <math.h>


#undef TRACE
#define TRACE_PLL
#ifdef TRACE_PLL
#   define TRACE(x...) _sPrintf("intel_extreme: " x)
#else
#   define TRACE(x...)
#endif

#define ERROR(x...) _sPrintf("intel_extreme: " x)
#define CALLED(x...) TRACE("CALLED %s\n", __PRETTY_FUNCTION__)


/**
 * Compute the best PLL parameters for a given symbol clock frequency for a DVI or HDMI port.
 *
 * This is the algorithm documented in Intel Documentation: IHD-OS-TGL-Vol 12-12.21, page 182
 *
 * The clock generation on Tiger Lake is in two steps: first, a DCO generates a fractional
 * multiplication of the reference clock (in the GHz range). Then, 3 dividers bring this back into
 * the symbol clock frequency range.
 *
 * Reference clock (24 or 19.2MHz, as defined in DSSM Reference Frequency register)
 *             ||
 *             vv
 * DCO (multiply by non-integer value defined in DPLL_CFGCR0 register)
 *             ||
 *             vv
 * "DCO frequency" in the range 7998 - 10000 MHz
 *             ||
 *             vv
 * Divide by P, Q, and K
 *             ||
 *             vv
 * AFE clock (PLL output)
 *             ||
 *             vv
 * Divide by 5 (fixed)
 *             ||
 *             vv
 * Symbol clock (same as Pixel clock for 24-bit RGB)
 *
 * The algorithm to configure this is:
 * - Iterate over all allowed values for the divider obtained by P, Q and K
 * - Determine the one that results in the DCO frequency being as close as possible to 8999MHz
 * - Compute the corresponding values for P, Q and K and the DCO multiplier
 *
 * Since the DCO is a fractional multiplier (it can multiply by non-integer values), it will always
 * be possible to set the DCO to a "close enough" value in its available range. The only constraint
 * is getting it as close as possible to the midpoint (8999MHz), and at least have it in the
 * allowed range (7998 to 10000MHz). If this is not possible (too low or too high pixel clock), a
 * different video mode or setup will be needed (for example, enable dual link DVI to divide the
 * clock by two).
 *
 * This also means that this algorithm is independant of the initial reference frequency: there
 * will always be a way to setup the DCO so that it outputs the frequency computed here, no matter
 * what the input clock is.
 *
 * Unlinke in previous hardware generations, there is no need to satisfy multiple constraints at
 * the same time because of several stages of dividers and multipliers each with their own
 * frequency range.
 *
 * DCO multiplier = DCO integer + DCO fraction / 2^15
 * Symbol clock frequency = DCO multiplier * RefFreq in MHz / (5 * Pdiv * Qdiv * Kdiv)
 *
 * The symbol clock is the clock of the DVI/HDMI port. It defines how much time is needed to send
 * one "symbol", which corresponds to 8 bits of useful data for each channel (Red, Green and Blue).
 *
 * In our case (8 bit RGB videomode), the symbol clock is equal to the pixel rate. It would need
 * to be adjusted for 10 and 12-bit modes (more bits per pixel) as well as for YUV420 modes (the U
 * and V parts are sent only for some pixels, reducing the total bandwidth).
 *
 * @param[in] freq Desired symbol clock frequency in kHz
 * @param[out] Pdiv, Qdiv, Kdiv: dividers for the PLL
 * @param[out] bestdco Required DCO frequency, in the range 7998 to 10000 MHz, in kHz (exact, so
 *             that a PLL the BIOS already set up for this clock compares equal)
 */
bool
ComputeHdmiDpll(int freq, int* Pdiv, int* Qdiv, int* Kdiv, uint32* bestdco)
{
	int bestdiv = 0;
	float dco = 0, dcocentrality = 0;
	float bestdcocentrality = 999999;

	// The allowed values for the divider depending on the allowed values for P, Q, and K:
	// - P can be 2, 3, 5 or 7
	// - K can be 1, 2, or 3
	// - Q can be 1 to 255 if K = 2. Otherwise, Q must be 1.
	// Not all possible combinations are listed here, more can be added if needed to reach lower
	// resolutions and refresh rates (probably not so interesting, this already allows to reach
	// frequencies low enough for all practical uses in a standard setup).
	const int dividerlist[] = { 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 24, 28, 30, 32, 36,
		40, 42, 44, 48, 50, 52, 54, 56, 60, 64, 66, 68, 70, 72, 76, 78, 80, 84, 88, 90, 92,
		96, 98, 100, 102, 3, 5, 7, 9, 15, 21 };
	const float dcomin = 7998;
	const float dcomax = 10000;
	const float dcomid = (dcomin + dcomax) / 2;

	// freq is in kHz; keep the fraction (integer division lost up to 0.7% of the pixel clock)
	float afeclk = 5.0f * freq / 1000.0f;

	for (size_t i = 0; i < B_COUNT_OF(dividerlist); i++) {
		int div = dividerlist[i];
		dco = afeclk * div;
		if (dco <= dcomax && dco >= dcomin) {
			dcocentrality = fabs(dco - dcomid);
			if (dcocentrality < bestdcocentrality) {
				bestdcocentrality = dcocentrality;
				bestdiv = div;
				*bestdco = 5 * freq * div;
			}
		}
	}

	if (bestdiv != 0) {
		// Good divider found
		if (bestdiv % 2 == 0) {
			// Divider is even
			if (bestdiv == 2) {
				*Pdiv = 2;
				*Qdiv = 1;
				*Kdiv = 1;
			} else if (bestdiv % 4 == 0) {
				*Pdiv = 2;
				*Qdiv = bestdiv / 4;
				*Kdiv = 2;
			} else if (bestdiv % 6 == 0) {
				*Pdiv = 3;
				*Qdiv = bestdiv / 6;
				*Kdiv = 2;
			} else if (bestdiv % 5 == 0) {
				*Pdiv = 5;
				*Qdiv = bestdiv / 10;
				*Kdiv = 2;
			} else if (bestdiv % 14 == 0) {
				*Pdiv = 7;
				*Qdiv = bestdiv / 14;
				*Kdiv = 2;
			}
		} else {
			// Divider is odd
			if (bestdiv == 3 || bestdiv == 5 || bestdiv == 7) {
				*Pdiv = bestdiv;
				*Qdiv = 1;
				*Kdiv = 1;
			} else {
				// Divider is 9, 15, or 21
				*Pdiv = bestdiv / 3;
				*Qdiv = 1;
				*Kdiv = 3;
			}
		}

		// SUCCESS
		return true;
	} else {
		// No good divider found
		// FAIL, try a different frequency (different video mode)
		return false;
	}
}


/*! In the case of DisplayPort, the interface between the computer and the display is not just a
 * stream of pixels, but instead a packetized link. This means the interface does not need to be
 * running in sync with the pixel clock. Instead, a selection of well-defined frequencies are used.
 *
 * This also would allow to use a "spread spectrum" clock, reducing interferences without degrading
 * picture quality.
 *
 * Here we just set it to the isecond lowest predefined frequency of 2.7GHz, which will be enough
 * for displays up to full HD, and a little more.
 *
 * TODO decide when we have to use one of the higher frequencies. See "DisplayPort Mode PLL values"
 * in IHD-OS-TGL-Vol 12-12.21, page 178. The DCO for 2.7GHz is 8100MHz (Linux
 * icl_dp_combo_pll_*_values). BIOSes with a 38.4MHz reference program half the DCO fraction
 * (display WA #22010492432), which reads back as ~8090MHz; ProgramPLL() applies that WA.
 */
/*!	The link clock a running combo PHY DPLL generates, in kHz (270000 for a
	2.7 Gbit/s DP link), read back from its registers like Linux
	icl_ddi_combo_pll_get_freq(). 0 if the DPLL is not enabled and locked, or
	if its dividers make no sense.
*/
uint32
ComboDpllLinkRate(int which)
{
	uint32 enableRegister;
	uint32 cfgcr0Register;
	uint32 cfgcr1Register;
	switch (which) {
		case 0:
			enableRegister = TGL_DPLL0_ENABLE;
			cfgcr0Register = TGL_DPLL0_CFGCR0;
			cfgcr1Register = TGL_DPLL0_CFGCR1;
			break;
		case 1:
			enableRegister = TGL_DPLL1_ENABLE;
			cfgcr0Register = TGL_DPLL1_CFGCR0;
			cfgcr1Register = TGL_DPLL1_CFGCR1;
			break;
		default:
			return 0;
	}

	uint32 enable = read32(enableRegister);
	if ((enable & TGL_DPLL_ENABLE) == 0 || (enable & TGL_DPLL_LOCK) == 0)
		return 0;

	uint32 cfgcr0 = read32(cfgcr0Register);
	uint32 cfgcr1 = read32(cfgcr1Register);

	uint32 pdiv;
	switch (cfgcr1 & TGL_DPLL_PDIV) {
		case TGL_DPLL_PDIV_2:
			pdiv = 2;
			break;
		case TGL_DPLL_PDIV_3:
			pdiv = 3;
			break;
		case TGL_DPLL_PDIV_5:
			pdiv = 5;
			break;
		case TGL_DPLL_PDIV_7:
			pdiv = 7;
			break;
		default:
			return 0;
	}

	uint32 kdiv;
	switch (cfgcr1 & TGL_DPLL_KDIV) {
		case TGL_DPLL_KDIV_1:
			kdiv = 1;
			break;
		case TGL_DPLL_KDIV_2:
			kdiv = 2;
			break;
		case TGL_DPLL_KDIV_3:
			kdiv = 3;
			break;
		default:
			return 0;
	}

	uint32 qdiv = 1;
	if ((cfgcr1 & TGL_DPLL_QDIV_ENABLE) != 0) {
		qdiv = (cfgcr1 & TGL_DPLL_QDIV_RATIO) >> TGL_DPLL_QDIV_RATIO_SHIFT;
		if (qdiv == 0)
			return 0;
	}

	// The DPLL divides a 38.4 MHz reference by two, and on Gen12 the BIOS
	// programs half the DCO fraction then (see ProgramPLL()).
	uint32 referenceKhz = gInfo->shared_info->pll_info.reference_frequency;
	bool doubleFraction = false;
	if (referenceKhz == 38400) {
		referenceKhz = 19200;
		doubleFraction = gInfo->shared_info->device_type.Generation() >= 12;
	}

	uint64 dcoKhz = (uint64)(cfgcr0 & TGL_DPLL_DCO_INTEGER) * referenceKhz;
	uint64 fraction = (cfgcr0 & TGL_DPLL_DCO_FRACTION) >> TGL_DPLL_DCO_FRACTION_SHIFT;
	if (doubleFraction)
		fraction *= 2;
	dcoKhz += fraction * referenceKhz / 0x8000;

	return dcoKhz / (pdiv * qdiv * kdiv * 5);
}


bool
ComputeDisplayPortDpll(int freq, int* Pdiv, int* Qdiv, int* Kdiv, uint32* bestdco)
{
	*Pdiv = 3;
	*Qdiv = 1;
	*Kdiv = 2;
	*bestdco = 8100000;

	return true;
}


//! Wait up to 5ms (Linux uses 1ms for power and 5ms for lock) for mask to be set or cleared.
static bool
wait_for_pll(uint32 reg, uint32 mask, bool set)
{
	for (int i = 0; i < 50; i++) {
		if (((read32(reg) & mask) != 0) == set)
			return true;
		snooze(100);
	}
	return false;
}


/*! Actually program the computed values (from the functions above) into the PLL, and start it.
 *
 * If the PLL has to be reprogrammed, ddiClockOff (TGL_DPCLKA_CFGCR0 clock-off bits of the ports
 * fed by it) is set first, so no port runs on the PLL while it changes. The caller turns the port
 * clock back on.
 *
 * TODO: detect if the PLL is already running at the right frequency, and in that case, skip
 * reprogramming it altogether. In the case of DisplayPort, most often there is no need to change
 * anything once the clock has been initially set.
 */
status_t
ProgramPLL(int which, int Pdiv, int Qdiv, int Kdiv, uint32 dcoKhz, uint32 ddiClockOff)
{
	// Set up the registers for PLL access for the requested PLL
	uint32 DPLL_CFGCR0;
	uint32 DPLL_CFGCR1;
	uint32 DPLL_ENABLE;
	uint32 DPLL_SPREAD_SPECTRUM;

	switch (which) {
		case 0:
			DPLL_ENABLE = TGL_DPLL0_ENABLE;
			DPLL_SPREAD_SPECTRUM = TGL_DPLL0_SPREAD_SPECTRUM;
			DPLL_CFGCR0 = TGL_DPLL0_CFGCR0;
			DPLL_CFGCR1 = TGL_DPLL0_CFGCR1;
			break;
		case 1:
			DPLL_ENABLE = TGL_DPLL1_ENABLE;
			DPLL_SPREAD_SPECTRUM = TGL_DPLL1_SPREAD_SPECTRUM;
			DPLL_CFGCR0 = TGL_DPLL1_CFGCR0;
			DPLL_CFGCR1 = TGL_DPLL1_CFGCR1;
			break;
		case 4:
			DPLL_ENABLE = TGL_DPLL4_ENABLE;
			DPLL_SPREAD_SPECTRUM = TGL_DPLL4_SPREAD_SPECTRUM;
			DPLL_CFGCR0 = TGL_DPLL4_CFGCR0;
			DPLL_CFGCR1 = TGL_DPLL4_CFGCR1;
			break;
		default:
			return B_BAD_VALUE;
	}

	// Find the reference frequency (24 or 19.2MHz)
	int ref_khz = gInfo->shared_info->pll_info.reference_frequency;

	// There is an automatic divide-by-two in this case
	bool halfFraction = false;
	if (ref_khz == 38400) {
		ref_khz = 19200;
		// Display WA #22010492432 (tgl, adl): program half of the DCO fraction
		// (Linux ehl_combo_pll_div_frac_wa_needed)
		halfFraction = gInfo->shared_info->device_type.Generation() >= 12;
	}

	// Compute the DCO divider integer and fractional parts in integer kHz like Linux
	// (skl_wrpll_params_populate); with floats equal settings may compare unequal
	uint32 dco_int = dcoKhz / ref_khz;
	uint32 dco_frac = (uint64)(dcoKhz - dco_int * ref_khz) * (1 << 15) / ref_khz;
	if (halfFraction)
		dco_frac = (dco_frac + 1) / 2;

	int32 dco_reg = dco_int | (dco_frac << TGL_DPLL_DCO_FRACTION_SHIFT);

	int32 dividers = 0;
	switch (Pdiv) {
		case 2:
			dividers |= TGL_DPLL_PDIV_2;
			break;
		case 3:
			dividers |= TGL_DPLL_PDIV_3;
			break;
		case 5:
			dividers |= TGL_DPLL_PDIV_5;
			break;
		case 7:
			dividers |= TGL_DPLL_PDIV_7;
			break;
		default:
			return B_BAD_VALUE;
	}
	switch (Kdiv) {
		case 1:
			dividers |= TGL_DPLL_KDIV_1;
			break;
		case 2:
			dividers |= TGL_DPLL_KDIV_2;
			break;
		case 3:
			dividers |= TGL_DPLL_KDIV_3;
			break;
		default:
			return B_BAD_VALUE;
	}
	if (Qdiv != 1)
		dividers |= (Qdiv << TGL_DPLL_QDIV_RATIO_SHIFT) | TGL_DPLL_QDIV_ENABLE;

	int32 initialState = read32(DPLL_ENABLE);
	TRACE("DPLL_ENABLE(%" B_PRIx32 ") initial value = %" B_PRIx32 "\n", DPLL_ENABLE, initialState);

	if (initialState & TGL_DPLL_LOCK) {
		int32 oldDCO = read32(DPLL_CFGCR0);
		int32 oldDividers = read32(DPLL_CFGCR1);
		TRACE("DPLL already locked, checking current settings: DCO %" B_PRIx32 " -> %" B_PRIx32
				", dividers %" B_PRIx32 " -> %" B_PRIx32 "\n",
			oldDCO, dco_reg, oldDividers, dividers);

		if ((oldDCO == dco_reg) && (oldDividers == dividers)) {
			TRACE("DPLL already configured at the right frequency, no changes needed\n");
			return B_OK;
		}
	}

	// Stop clocking the ports fed by this PLL, then disable the PLL
	if (ddiClockOff != 0) {
		write32(TGL_DPCLKA_CFGCR0, read32(TGL_DPCLKA_CFGCR0) | ddiClockOff);
		read32(TGL_DPCLKA_CFGCR0);
	}
	write32(DPLL_ENABLE, read32(DPLL_ENABLE) & ~TGL_DPLL_ENABLE);
	if (!wait_for_pll(DPLL_ENABLE, TGL_DPLL_LOCK, false)) {
		ERROR("DPLL %d did not unlock\n", which);
		return B_TIMED_OUT;
	}
	TRACE("PLL is unlocked\n");

	// Enable PLL power
	write32(DPLL_ENABLE, read32(DPLL_ENABLE) | TGL_DPLL_POWER_ENABLE);

	// Wait for PLL to be powered up
	if (!wait_for_pll(DPLL_ENABLE, TGL_DPLL_POWER_STATE, true)) {
		ERROR("DPLL %d did not power up\n", which);
		return B_TIMED_OUT;
	}
	TRACE("PLL is powered on\n");

	// Deactivate spread spectrum
	write32(DPLL_SPREAD_SPECTRUM, read32(DPLL_SPREAD_SPECTRUM) & ~TGL_DPLL_SSC_ENABLE);

	// Configure DCO
	write32(DPLL_CFGCR0, dco_reg);

	// Configure dividers
	write32(DPLL_CFGCR1, dividers);
	TRACE("DFGCR0(%" B_PRIx32 ") = %" B_PRIx32 ", CFGCR1(%" B_PRIx32 ") = %" B_PRIx32
			" (int = %" B_PRId32 ", frac = %" B_PRId32 ")\n", DPLL_CFGCR0, dco_reg,
		DPLL_CFGCR1, dividers, dco_int, dco_frac);

	// Read to make sure all writes are flushed to the hardware
	read32(DPLL_CFGCR1);

	// TODO Display voltage frequency switching?

	// Enable PLL
	write32(DPLL_ENABLE, read32(DPLL_ENABLE) | TGL_DPLL_ENABLE);
	TRACE("DPLL_ENABLE(%" B_PRIx32 ") = %" B_PRIx32 "\n", DPLL_ENABLE, read32(DPLL_ENABLE));

	// Wait for PLL to be enabled
	if (!wait_for_pll(DPLL_ENABLE, TGL_DPLL_LOCK, true)) {
		ERROR("DPLL %d did not lock: DCO %" B_PRIx32 ", dividers %" B_PRIx32 "\n", which,
			dco_reg, dividers);
		return B_TIMED_OUT;
	}
	TRACE("PLL is locked\n");

	// TODO Display voltage frequency switching?

	return B_OK;
}

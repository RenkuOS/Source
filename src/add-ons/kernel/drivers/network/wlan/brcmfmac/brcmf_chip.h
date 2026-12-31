/*
 * Copyright 2026, Bryan Irvine
 * Copyright 2026, RenkuOS Contributors
 * Copyright (c) 2010-2016 Broadcom Corporation
 * Copyright (c) 2016,2017 Patrick Wildt <patrick@blueri.se>
 * SPDX-License-Identifier: ISC
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * The part of the chip handling that does not depend on the bus: finding the
 * cores, resetting them, halting and starting the CPU, and the size and place
 * of the RAM. The bus gives access to the backplane through BrcmfBackplane.
 *
 * Implemented in brcmf.cpp, which follows OpenBSD's bwfm(4) here; see the
 * provenance note there. Hence bwfm's notices above.
 */
#ifndef BRCMF_CHIP_H
#define BRCMF_CHIP_H


#include <OS.h>


struct brcmf_core {
	uint16		id;
	uint8		rev;
	uint32		base;
	uint32		wrap;
};


#define BRCMF_MAX_CORES			32


/*!	Backplane access, as the bus gives it. */
class BrcmfBackplane {
public:
	virtual						~BrcmfBackplane() {}

	virtual	uint32				Read4(uint32 address) = 0;
	virtual	void				Write4(uint32 address, uint32 value) = 0;

	// Called just before the CPU is released: clears pending interrupts of
	// the bus core and, unless vector is 0, writes it to address 0, where
	// an ARM CR4 or CA7 starts. An ARM CM3 passes 0.
	virtual	void				WriteResetVector(uint32 vector) = 0;
};


class BrcmfChip {
public:
								BrcmfChip(BrcmfBackplane* backplane);

			status_t			Attach();

			uint16				Chip() const { return fChip; }
			uint8				ChipRev() const { return fChipRev; }
			uint32				RamBase() const { return fRamBase; }
			uint32				RamSize() const { return fRamSize; }

			brcmf_core*			Core(uint16 id, int index = 0);
			brcmf_core*			Pmu();

			void				SetPassive();
			status_t			SetActive(uint32 resetVector);

private:
			uint32				_Read4(uint32 address)
									{ return fBackplane->Read4(address); }
			void				_Write4(uint32 address, uint32 value)
									{ fBackplane->Write4(address, value); }

			void				_EromScan();
			bool				_EromGetRegAddress(uint32& erom,
									uint32& base, uint32& wrap);
			bool				_CoreIsUp(brcmf_core* core);
			void				_CoreDisable(brcmf_core* core,
									uint32 prereset, uint32 reset);
			void				_CoreReset(brcmf_core* core,
									uint32 prereset, uint32 reset,
									uint32 postreset);

private:
			BrcmfBackplane*		fBackplane;
			uint16				fChip;
			uint8				fChipRev;
			brcmf_core			fCores[BRCMF_MAX_CORES];
			int32				fCoreCount;
			uint32				fRamBase;
			uint32				fRamSize;
			uint32				fCcCaps;
			uint32				fCcCapsExt;
};


#endif	// BRCMF_CHIP_H

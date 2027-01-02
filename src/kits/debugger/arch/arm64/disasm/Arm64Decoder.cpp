/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	A decoder for the A64 instruction set: the base instructions, the common
	extensions a compiler uses for them (LSE atomics, CRC32, pointer
	authentication, BTI) and floating point and Advanced SIMD. SVE and SME are
	not decoded. The text follows LLVM's, including the preferred aliases.
*/


#include "Arm64Decoder.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>


namespace {


static const char* const kConditions[] = {
	"eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc",
	"hi", "ls", "ge", "lt", "gt", "le", "al", "nv"
};
static const char* const kShifts[] = { "lsl", "lsr", "asr", "ror" };
static const char* const kExtends[] = {
	"uxtb", "uxth", "uxtw", "uxtx", "sxtb", "sxth", "sxtw", "sxtx"
};


//!	The value must not be 0. (GCC 2 has no __builtin_clz().)
uint32_t
HighestBit(uint32_t value)
{
	uint32_t bit = 0;
	while ((value >>= 1) != 0)
		bit++;
	return bit;
}


//!	The value must not be 0.
uint32_t
LowestBit(uint32_t value)
{
	uint32_t bit = 0;
	for (; (value & 1) == 0; value >>= 1)
		bit++;
	return bit;
}


struct Register {
	char name[12];
	operator const char*() const { return name; }
};


/*!	General purpose register; number 31 is the stack pointer or zero. */
Register
R(uint32_t number, bool is64, bool stackPointer = false)
{
	Register reg;
	if (number == 31) {
		strcpy(reg.name, stackPointer ? (is64 ? "sp" : "wsp")
			: (is64 ? "xzr" : "wzr"));
	} else
		snprintf(reg.name, sizeof(reg.name), "%c%u", is64 ? 'x' : 'w', number);
	return reg;
}


/*!	Scalar FP/SIMD register; sizes 0 to 4 are b, h, s, d and q. */
Register
F(uint32_t number, uint32_t size)
{
	Register reg;
	snprintf(reg.name, sizeof(reg.name), "%c%u", "bhsdq"[size], number);
	return reg;
}


/*!	Vector register with its arrangement. */
Register
V(uint32_t number, uint32_t size, bool full)
{
	static const char* const kArrangements[] = {
		"8b", "16b", "4h", "8h", "2s", "4s", "1d", "2d", "1q", "1q"
	};
	Register reg;
	snprintf(reg.name, sizeof(reg.name), "v%u.%s", number,
		kArrangements[size * 2 + full]);
	return reg;
}


/*!	One element of a vector register. */
Register
E(uint32_t number, uint32_t size, uint32_t index)
{
	Register reg;
	snprintf(reg.name, sizeof(reg.name), "v%u.%c[%u]", number, "bhsd"[size],
		index);
	return reg;
}


class Decoder {
public:
	Decoder(uint32_t code, uint64_t address, char* buffer, size_t size,
		arm64_instruction& info)
		:
		fCode(code),
		fAddress(address),
		fBuffer(buffer),
		fSize(size),
		fInfo(info)
	{
	}

	bool Decode()
	{
		switch (Bits(28, 25)) {
			case 0x8: case 0x9:
				return _DataImmediate();
			case 0xa: case 0xb:
				return _Branch();
			case 0x4: case 0x6: case 0xc: case 0xe:
				return _LoadStore();
			case 0x5: case 0xd:
				return _DataRegister();
			case 0x7: case 0xf:
				return _FloatAndVector();
			case 0:
				if (Bits(31, 16) == 0)
					return Put("udf #%u", Bits(15, 0));
				return false;
		}
		return false;
	}

private:
	uint32_t Bits(int high, int low) const
	{
		return (fCode >> low) & (0xffffffffu >> (31 - (high - low)));
	}

	bool Bit(int bit) const
	{
		return ((fCode >> bit) & 1) != 0;
	}

	int64_t Signed(int high, int low) const
	{
		int64_t value = Bits(high, low);
		int64_t sign = (int64_t)1 << (high - low);
		return (value ^ sign) - sign;
	}

	__attribute__((format(printf, 2, 3))) bool Put(const char* format, ...)
	{
		va_list args;
		va_start(args, format);
		vsnprintf(fBuffer, fSize, format, args);
		va_end(args);
		return true;
	}

	__attribute__((format(printf, 2, 3))) bool Add(const char* format, ...)
	{
		size_t length = strlen(fBuffer);
		va_list args;
		va_start(args, format);
		vsnprintf(fBuffer + length, fSize - length, format, args);
		va_end(args);
		return true;
	}

	uint64_t Target(int64_t offset)
	{
		fInfo.hasTarget = true;
		return fInfo.target = fAddress + offset;
	}

	bool _BitMask(bool is64, uint64_t& _mask) const;
	bool _DataImmediate();
	bool _Branch();
	bool _System();
	bool _LoadStore();
	bool _LoadStoreExclusive();
	void _PrefetchOperation(uint32_t operation);
	bool _AtomicOperation();
	bool _LoadStoreVector();
	bool _DataRegister();
	bool _DataProcessing2And1Source();
	bool _FloatAndVector();
	bool _FloatScalar();
	bool _FloatConversion(uint32_t size);
	bool _VectorThreeSame(bool scalar);
	bool _VectorTwoMisc(bool scalar);
	bool _VectorAcross();
	bool _VectorCopy(bool scalar);
	bool _VectorShift(bool scalar);
	bool _VectorModifiedImmediate();
	bool _VectorThreeDifferent(bool scalar);
	bool _VectorElement(bool scalar);
	bool _Crypto();

private:
	uint32_t			fCode;
	uint64_t			fAddress;
	char*				fBuffer;
	size_t				fSize;
	arm64_instruction&	fInfo;
};


/*!	The immediate of the logical instructions (DecodeBitMasks()). */
bool
Decoder::_BitMask(bool is64, uint64_t& _mask) const
{
	uint32_t n = Bits(22, 22), immr = Bits(21, 16), imms = Bits(15, 10);
	uint32_t combined = (n << 6) | (~imms & 0x3f);
	if (combined == 0 || (!is64 && n != 0))
		return false;
	int length = HighestBit(combined);
	if (length < 1)
		return false;
	uint32_t size = 1u << length, levels = size - 1;
	uint32_t s = imms & levels, r = immr & levels;
	if (s == levels)
		return false;
	uint64_t element = ((uint64_t)1 << (s + 1)) - 1;
	uint64_t sizeMask = size == 64 ? ~(uint64_t)0 : ((uint64_t)1 << size) - 1;
	if (r != 0)
		element = ((element >> r) | (element << (size - r))) & sizeMask;
	for (uint32_t i = size; i < 64; i *= 2)
		element |= element << i;
	_mask = is64 ? element : (uint32_t)element;
	return true;
}


bool
Decoder::_DataImmediate()
{
	bool is64 = Bit(31);
	uint32_t rd = Bits(4, 0), rn = Bits(9, 5), opc = Bits(30, 29);
	uint32_t bits = is64 ? 64 : 32;

	switch (Bits(25, 23)) {
		case 0: case 1:
		{
			int64_t offset = (int64_t)((uint64_t)Signed(23, 5) << 2)
				| Bits(30, 29);
			uint64_t target = is64
				? (fAddress & ~(uint64_t)0xfff) + ((uint64_t)offset << 12)
				: fAddress + offset;
			return Put("%s %s, 0x%" PRIx64, is64 ? "adrp" : "adr",
				(const char*)R(rd, true), target);
		}

		case 2:
		{
			bool subtract = Bit(30), flags = Bit(29), shifted = Bit(22);
			uint32_t immediate = Bits(21, 10);
			if (flags && rd == 31) {
				Put("%s %s, #0x%x", subtract ? "cmp" : "cmn",
					(const char*)R(rn, is64, true), immediate);
			} else if (!subtract && !flags && !shifted && immediate == 0
				&& (rd == 31 || rn == 31)) {
				return Put("mov %s, %s", (const char*)R(rd, is64, true),
					(const char*)R(rn, is64, true));
			} else {
				Put("%s%s %s, %s, #0x%x", subtract ? "sub" : "add",
					flags ? "s" : "", (const char*)R(rd, is64, !flags),
					(const char*)R(rn, is64, true), immediate);
			}
			return shifted ? Add(", lsl #12") : true;
		}

		case 4:
		{
			uint64_t mask;
			if (!_BitMask(is64, mask))
				return false;
			if (opc == 3 && rd == 31) {
				return Put("tst %s, #0x%" PRIx64, (const char*)R(rn, is64),
					mask);
			}
			if (opc == 1 && rn == 31) {
				// "mov", unless movz or movn could load the same value
				bool moveWide = false;
				for (uint32_t shift = 0; shift < bits; shift += 16) {
					uint64_t all = is64 ? ~(uint64_t)0 : 0xffffffff;
					uint64_t part = (uint64_t)0xffff << shift;
					if ((mask & ~part) == 0 || (~mask & all & ~part) == 0)
						moveWide = true;
				}
				if (!moveWide) {
					return Put("mov %s, #0x%" PRIx64,
						(const char*)R(rd, is64, true), mask);
				}
			}
			static const char* const kNames[] = { "and", "orr", "eor", "ands" };
			return Put("%s %s, %s, #0x%" PRIx64, kNames[opc],
				(const char*)R(rd, is64, opc != 3), (const char*)R(rn, is64),
				mask);
		}

		case 5:
		{
			uint32_t shift = Bits(22, 21) * 16;
			uint64_t immediate = Bits(20, 5);
			if (opc == 1 || shift >= bits)
				return false;
			if (opc != 3 && !(immediate == 0 && shift != 0)
				&& (opc == 2 || is64 || immediate != 0xffff)) {
				uint64_t value = immediate << shift;
				if (opc == 0)
					value = ~value;
				if (!is64)
					value = (int64_t)(int32_t)value;
				if ((int64_t)value < 0) {
					return Put("mov %s, #-0x%" PRIx64,
						(const char*)R(rd, is64), -value);
				}
				return Put("mov %s, #0x%" PRIx64, (const char*)R(rd, is64),
					value);
			}
			Put("%s %s, #0x%" PRIx64,
				opc == 0 ? "movn" : opc == 2 ? "movz" : "movk",
				(const char*)R(rd, is64), immediate);
			return shift != 0 ? Add(", lsl #%u", shift) : true;
		}

		case 6:
		{
			uint32_t immr = Bits(21, 16), imms = Bits(15, 10);
			if (opc == 3 || Bit(22) != is64 || immr >= bits || imms >= bits)
				return false;
			Register d = R(rd, is64), n = R(rn, is64);
			if (opc == 1) {
				if (imms < immr || (rn == 31 && immr == 0)) {
					if (rn == 31) {
						return Put("bfc %s, #%u, #%u", (const char*)d,
							(bits - immr) % bits, imms + 1);
					}
					return Put("bfi %s, %s, #%u, #%u", (const char*)d,
						(const char*)n, bits - immr, imms + 1);
				}
				return Put("bfxil %s, %s, #%u, #%u", (const char*)d,
					(const char*)n, immr, imms - immr + 1);
			}
			char sign = opc == 0 ? 's' : 'u';
			if (imms == bits - 1) {
				return Put("%s %s, %s, #%u", opc == 0 ? "asr" : "lsr",
					(const char*)d, (const char*)n, immr);
			}
			if (opc == 2 && imms + 1 == immr) {
				return Put("lsl %s, %s, #%u", (const char*)d, (const char*)n,
					bits - 1 - imms);
			}
			if (immr == 0 && (imms == 7 || imms == 15 || imms == 31)
				&& (opc == 0 || (!is64 && imms != 31))) {
				return Put("%cxt%c %s, %s", sign,
					imms == 7 ? 'b' : imms == 15 ? 'h' : 'w', (const char*)d,
					(const char*)R(rn, false));
			}
			if (imms < immr) {
				return Put("%cbfiz %s, %s, #%u, #%u", sign, (const char*)d,
					(const char*)n, bits - immr, imms + 1);
			}
			return Put("%cbfx %s, %s, #%u, #%u", sign, (const char*)d,
				(const char*)n, immr, imms - immr + 1);
		}

		case 7:
		{
			uint32_t rm = Bits(20, 16), lsb = Bits(15, 10);
			if (opc != 0 || Bit(21) || Bit(22) != is64 || lsb >= bits)
				return false;
			if (rn == rm) {
				return Put("ror %s, %s, #%u", (const char*)R(rd, is64),
					(const char*)R(rn, is64), lsb);
			}
			return Put("extr %s, %s, %s, #%u", (const char*)R(rd, is64),
				(const char*)R(rn, is64), (const char*)R(rm, is64), lsb);
		}
	}
	return false;
}


bool
Decoder::_Branch()
{
	uint32_t rn = Bits(9, 5);

	if (Bits(30, 26) == 0x05) {
		bool link = Bit(31);
		fInfo.kind = link ? ARM64_INSTRUCTION_CALL : ARM64_INSTRUCTION_JUMP;
		return Put("%s 0x%" PRIx64, link ? "bl" : "b",
			Target(Signed(25, 0) * 4));
	}
	if (Bits(31, 24) == 0x54) {
		return Put("%s.%s 0x%" PRIx64, Bit(4) ? "bc" : "b",
			kConditions[Bits(3, 0)], Target(Signed(23, 5) * 4));
	}
	if (Bits(30, 25) == 0x1a) {
		return Put("%s %s, 0x%" PRIx64, Bit(24) ? "cbnz" : "cbz",
			(const char*)R(Bits(4, 0), Bit(31)), Target(Signed(23, 5) * 4));
	}
	if (Bits(30, 25) == 0x1b) {
		uint32_t bit = (Bits(31, 31) << 5) | Bits(23, 19);
		return Put("%s %s, #%u, 0x%" PRIx64, Bit(24) ? "tbnz" : "tbz",
			(const char*)R(Bits(4, 0), Bit(31)), bit,
			Target(Signed(18, 5) * 4));
	}
	if (Bits(31, 24) == 0xd4) {
		const char* name = NULL;
		switch ((Bits(23, 21) << 5) | Bits(4, 0)) {
			case 0x01: name = "svc"; break;
			case 0x02: name = "hvc"; break;
			case 0x03: name = "smc"; break;
			case 0x20: name = "brk"; break;
			case 0x40: name = "hlt"; break;
			default: return false;
		}
		return Put("%s #0x%x", name, Bits(20, 5));
	}
	if (Bits(31, 22) == 0x354)
		return _System();

	if (Bits(31, 25) == 0x6b && Bits(20, 16) == 0x1f) {
		uint32_t opc = Bits(24, 21), op3 = Bits(15, 10), op4 = Bits(4, 0);
		if (fCode == 0xd69f03e0)
			return Put("eret");
		if (opc == 2 && op3 >= 2 && op3 <= 3 && rn == 31 && op4 == 31)
			return Put("reta%c", op3 == 2 ? 'a' : 'b');
		bool zero = op3 != 0 && opc < 2 && op4 == 31;
		bool modifier = (opc == 8 || opc == 9) && (op3 == 2 || op3 == 3);
		if (op3 == 0 ? (opc > 2 || op4 != 0)
				: !((zero && (op3 == 2 || op3 == 3)) || modifier)) {
			return false;
		}
		if (opc == 2) {
			if (rn == 30)
				return Put("ret");
			return Put("ret %s", (const char*)R(rn, true));
		}
		fInfo.kind = (opc & 1) != 0
			? ARM64_INSTRUCTION_CALL : ARM64_INSTRUCTION_JUMP;
		fInfo.targetRegister = rn;
		Put("%s", (opc & 1) != 0 ? "blr" : "br");
		if (op3 != 0)
			Add("a%c%s", op3 == 2 ? 'a' : 'b', zero ? "z" : "");
		Add(" %s", (const char*)R(rn, true));
		return modifier ? Add(", %s", (const char*)R(op4, true, true)) : true;
	}
	return false;
}


bool
Decoder::_System()
{
	uint32_t op0 = Bits(20, 19), op1 = Bits(18, 16), crn = Bits(15, 12);
	uint32_t crm = Bits(11, 8), op2 = Bits(7, 5), rt = Bits(4, 0);
	bool read = Bit(21);

	if (!read && op0 == 0 && rt == 31) {
		if (op1 == 3 && crn == 2) {
			static const struct { uint32_t number; const char* name; } kHints[] = {
				{ 0, "nop" }, { 1, "yield" }, { 2, "wfe" }, { 3, "wfi" },
				{ 4, "sev" }, { 5, "sevl" }, { 6, "dgh" }, { 7, "xpaclri" },
				{ 8, "pacia1716" }, { 10, "pacib1716" }, { 12, "autia1716" },
				{ 14, "autib1716" }, { 16, "esb" }, { 17, "psb csync" },
				{ 18, "tsb csync" }, { 20, "csdb" }, { 24, "paciaz" },
				{ 25, "paciasp" }, { 26, "pacibz" }, { 27, "pacibsp" },
				{ 28, "autiaz" }, { 29, "autiasp" }, { 30, "autibz" },
				{ 31, "autibsp" }, { 32, "bti" }, { 34, "bti c" },
				{ 36, "bti j" }, { 38, "bti jc" }
			};
			uint32_t number = (crm << 3) | op2;
			for (size_t i = 0; i < sizeof(kHints) / sizeof(kHints[0]); i++) {
				if (kHints[i].number == number)
					return Put("%s", kHints[i].name);
			}
			return Put("hint #%u", number);
		}
		if (op1 == 3 && crn == 3) {
			static const char* const kDomains[] = {
				NULL, "oshld", "oshst", "osh", NULL, "nshld", "nshst", "nsh",
				NULL, "ishld", "ishst", "ish", NULL, "ld", "st", "sy"
			};
			switch (op2) {
				case 2:
					return crm == 15 ? Put("clrex") : Put("clrex #%u", crm);
				case 4:
				case 5:
					if (op2 == 4 && (crm == 0 || crm == 4))
						return Put("%s", crm == 0 ? "ssbb" : "pssbb");
					Put("%s ", op2 == 4 ? "dsb" : "dmb");
					return kDomains[crm] != NULL
						? Add("%s", kDomains[crm]) : Add("#%u", crm);
				case 6:
					return crm == 15 ? Put("isb") : Put("isb #%u", crm);
				case 7:
					return crm == 0 ? Put("sb") : false;
			}
			return false;
		}
		if (crn == 4) {
			switch ((op1 << 3) | op2) {
				case 0x03: return Put("msr uao, #%u", crm);
				case 0x04: return Put("msr pan, #%u", crm);
				case 0x05: return Put("msr spsel, #%u", crm);
				case 0x1a: return Put("msr dit, #%u", crm);
				case 0x1e: return Put("msr daifset, #%u", crm);
				case 0x1f: return Put("msr daifclr, #%u", crm);
			}
		}
		return false;
	}
	if (op0 == 1) {
		// op1, CRn, CRm and op2 of the cache maintenance allowed at EL0
		static const struct { uint32_t code; const char* name; } kOperations[] = {
			{ 0x1ba9, "ic ivau" }, { 0x1ba1, "dc zva" }, { 0x1bd1, "dc cvac" },
			{ 0x1bd9, "dc cvau" }, { 0x1be1, "dc cvap" }, { 0x1bf1, "dc civac" }
		};
		uint32_t code = (op1 << 11) | (crn << 7) | (crm << 3) | op2;
		for (size_t i = 0; !read && i < 6; i++) {
			if (kOperations[i].code == code) {
				return Put("%s, %s", kOperations[i].name,
					(const char*)R(rt, true));
			}
		}
		if (read) {
			return Put("sysl %s, #%u, c%u, c%u, #%u", (const char*)R(rt, true),
				op1, crn, crm, op2);
		}
		Put("sys #%u, c%u, c%u, #%u", op1, crn, crm, op2);
		return rt == 31 ? true : Add(", %s", (const char*)R(rt, true));
	}
	if (op0 < 2)
		return false;

	static const struct { uint16_t code; const char* name; } kRegisters[] = {
		{ 0xde82, "tpidr_el0" }, { 0xde83, "tpidrro_el0" },
		{ 0xda20, "fpcr" }, { 0xda21, "fpsr" }, { 0xda10, "nzcv" },
		{ 0xda11, "daif" }, { 0xd801, "ctr_el0" }, { 0xd807, "dczid_el0" },
		{ 0xdf00, "cntfrq_el0" }, { 0xdf01, "cntpct_el0" },
		{ 0xdf02, "cntvct_el0" }, { 0xc000, "midr_el1" },
		{ 0xc005, "mpidr_el1" }, { 0xc212, "currentel" }
	};
	uint32_t code = Bits(20, 5) | 0x8000;
	char name[32];
	snprintf(name, sizeof(name), "s%u_%u_c%u_c%u_%u", op0, op1, crn, crm, op2);
	for (size_t i = 0; i < sizeof(kRegisters) / sizeof(kRegisters[0]); i++) {
		if (kRegisters[i].code == code)
			strcpy(name, kRegisters[i].name);
	}
	if (read)
		return Put("mrs %s, %s", (const char*)R(rt, true), name);
	return Put("msr %s, %s", name, (const char*)R(rt, true));
}


bool
Decoder::_LoadStoreExclusive()
{
	uint32_t size = Bits(31, 30), rs = Bits(20, 16), rt2 = Bits(14, 10);
	Register base = R(Bits(9, 5), true, true);
	uint32_t rt = Bits(4, 0);
	bool load = Bit(22), ordered = Bit(15), is64 = size == 3;
	const char* suffix = size == 0 ? "b" : size == 1 ? "h" : "";

	if (Bit(23)) {
		if (Bit(21)) {
			if (rt2 != 31)
				return false;
			return Put("cas%s%s%s %s, %s, [%s]", load ? "a" : "",
				ordered ? "l" : "", suffix, (const char*)R(rs, is64),
				(const char*)R(rt, is64), (const char*)base);
		}
		return Put("%s%s%s %s, [%s]", load ? "ld" : "st",
			load ? (ordered ? "ar" : "lar") : (ordered ? "lr" : "llr"), suffix,
			(const char*)R(rt, is64), (const char*)base);
	}
	if (Bit(21)) {
		if (size < 2) {
			if (rt2 != 31 || (rs & 1) != 0 || (rt & 1) != 0)
				return false;
			is64 = size == 1;
			return Put("casp%s%s %s, %s, %s, %s, [%s]", load ? "a" : "",
				ordered ? "l" : "", (const char*)R(rs, is64),
				(const char*)R(rs + 1, is64), (const char*)R(rt, is64),
				(const char*)R(rt + 1, is64), (const char*)base);
		}
		if (load) {
			return Put("ld%sxp %s, %s, [%s]", ordered ? "a" : "",
				(const char*)R(rt, is64), (const char*)R(rt2, is64),
				(const char*)base);
		}
		return Put("st%sxp %s, %s, %s, [%s]", ordered ? "l" : "",
			(const char*)R(rs, false), (const char*)R(rt, is64),
			(const char*)R(rt2, is64), (const char*)base);
	}
	if (load) {
		return Put("ld%sxr%s %s, [%s]", ordered ? "a" : "", suffix,
			(const char*)R(rt, is64), (const char*)base);
	}
	return Put("st%sxr%s %s, %s, [%s]", ordered ? "l" : "", suffix,
		(const char*)R(rs, false), (const char*)R(rt, is64),
		(const char*)base);
}


void
Decoder::_PrefetchOperation(uint32_t operation)
{
	static const char* const kTypes[] = { "pld", "pli", "pst" };
	uint32_t type = operation >> 3, level = (operation >> 1) & 3;
	if (type < 3 && level < 3) {
		Add("%sl%u%s", kTypes[type], level + 1,
			(operation & 1) != 0 ? "strm" : "keep");
	} else
		Add("#%u", operation);
}


bool
Decoder::_AtomicOperation()
{
	static const char* const kNames[] = {
		"add", "clr", "eor", "set", "smax", "smin", "umax", "umin"
	};
	uint32_t size = Bits(31, 30), rs = Bits(20, 16), operation = Bits(14, 12);
	uint32_t rt = Bits(4, 0);
	Register base = R(Bits(9, 5), true, true);
	bool acquire = Bit(23), release = Bit(22), is64 = size == 3;
	const char* suffix = size == 0 ? "b" : size == 1 ? "h" : "";

	if (Bit(15)) {
		if (operation == 4 && acquire && !release) {
			return Put("ldapr%s %s, [%s]", suffix, (const char*)R(rt, is64),
				(const char*)base);
		}
		if (operation != 0)
			return false;
		return Put("swp%s%s%s %s, %s, [%s]", acquire ? "a" : "",
			release ? "l" : "", suffix, (const char*)R(rs, is64),
			(const char*)R(rt, is64), (const char*)base);
	}
	if (rt == 31 && !acquire) {
		return Put("st%s%s%s %s, [%s]", kNames[operation], release ? "l" : "",
			suffix, (const char*)R(rs, is64), (const char*)base);
	}
	return Put("ld%s%s%s%s %s, %s, [%s]", kNames[operation],
		acquire ? "a" : "", release ? "l" : "", suffix,
		(const char*)R(rs, is64), (const char*)R(rt, is64), (const char*)base);
}


/*!	ld1 to ld4 and st1 to st4. */
bool
Decoder::_LoadStoreVector()
{
	bool full = Bit(30), single = Bit(24), postIndex = Bit(23), load = Bit(22);
	uint32_t rm = Bits(20, 16), opcode = Bits(15, 12), size = Bits(11, 10);
	uint32_t rt = Bits(4, 0);
	uint32_t registers, elements, bytes;
	int index = -1;
	bool replicate = false;

	if (!postIndex && rm != 0)
		return false;
	if (single) {
		uint32_t scale = opcode >> 2;
		bool s = (opcode & 1) != 0;
		elements = registers = (((opcode >> 1) & 1) << 1 | Bits(21, 21)) + 1;
		switch (scale) {
			case 0:
				index = (full << 3) | (s << 2) | size;
				size = 0;
				break;
			case 1:
				if ((size & 1) != 0)
					return false;
				index = (full << 2) | (s << 1) | (size >> 1);
				size = 1;
				break;
			case 2:
				if (size == 1) {
					if (s)
						return false;
					index = full;
					size = 3;
				} else if (size == 0) {
					index = (full << 1) | s;
					size = 2;
				} else
					return false;
				break;
			case 3:
				if (!load || s)
					return false;
				replicate = true;
				break;
		}
		bytes = registers << size;
	} else {
		if (Bit(21))
			return false;
		switch (opcode) {
			case 0: registers = elements = 4; break;
			case 2: registers = 4; elements = 1; break;
			case 4: registers = elements = 3; break;
			case 6: registers = 3; elements = 1; break;
			case 7: registers = elements = 1; break;
			case 8: registers = elements = 2; break;
			case 10: registers = 2; elements = 1; break;
			default: return false;
		}
		if (elements != 1 && size == 3 && !full)
			return false;
		bytes = registers * (full ? 16 : 8);
	}

	Put("%s%u%s { ", load ? "ld" : "st", elements, replicate ? "r" : "");
	for (uint32_t i = 0; i < registers; i++) {
		uint32_t number = (rt + i) % 32;
		if (index >= 0)
			Add("%sv%u.%c", i > 0 ? ", " : "", number, "bhsd"[size]);
		else
			Add("%s%s", i > 0 ? ", " : "", (const char*)V(number, size, full));
	}
	Add(" }");
	if (index >= 0)
		Add("[%d]", index);
	Add(", [%s]", (const char*)R(Bits(9, 5), true, true));
	if (!postIndex)
		return true;
	return rm == 31 ? Add(", #%u", bytes)
		: Add(", %s", (const char*)R(rm, true));
}


bool
Decoder::_LoadStore()
{
	uint32_t size = Bits(31, 30), opc = Bits(23, 22), rt = Bits(4, 0);
	bool vector = Bit(26);
	Register base = R(Bits(9, 5), true, true);

	if (Bits(29, 24) == 0x08)
		return _LoadStoreExclusive();
	if (!Bit(31) && Bits(29, 25) == 0x06)
		return _LoadStoreVector();

	if (Bits(29, 27) == 3 && Bits(25, 24) == 0) {
		uint64_t target = fAddress + Signed(23, 5) * 4;
		if (vector) {
			if (size == 3)
				return false;
			return Put("ldr %s, 0x%" PRIx64, (const char*)F(rt, size + 2),
				target);
		}
		if (size == 3) {
			Put("prfm ");
			_PrefetchOperation(rt);
			return Add(", 0x%" PRIx64, target);
		}
		return Put("%s %s, 0x%" PRIx64, size == 2 ? "ldrsw" : "ldr",
			(const char*)R(rt, size != 0), target);
	}

	if (Bits(29, 27) == 5) {
		uint32_t mode = Bits(24, 23), rt2 = Bits(14, 10);
		bool load = Bit(22);
		uint32_t scale;
		Register first, second;
		const char* name = load ? "ldp" : "stp";
		if (vector) {
			if (size == 3)
				return false;
			scale = size + 2;
			first = F(rt, scale);
			second = F(rt2, scale);
		} else {
			if (size == 3 || (size == 1 && (!load || mode == 0)))
				return false;
			if (size == 1)
				name = "ldpsw";
			scale = size == 2 ? 3 : 2;
			first = R(rt, size != 0);
			second = R(rt2, size != 0);
		}
		if (mode == 0)
			name = load ? "ldnp" : "stnp";
		int offset = (int)(Signed(21, 15) * (1 << scale));
		Put("%s %s, %s, [%s", name, (const char*)first, (const char*)second,
			(const char*)base);
		if (mode == 1)
			return Add("], #%d", offset);
		if (offset != 0 || mode == 3)
			Add(", #%d", offset);
		return Add(mode == 3 ? "]!" : "]");
	}

	if (Bits(29, 24) == 0x19 && !Bit(21) && Bits(11, 10) == 0) {
		// load-acquire and store-release with an unscaled offset
		if ((size == 3 && opc > 1) || (size == 2 && opc == 3))
			return false;
		const char* suffix = size == 0 ? "b" : size == 1 ? "h"
			: opc == 2 ? "w" : "";
		Put("%s%s%s %s, [%s", opc == 0 ? "stlur" : "ldapur",
			opc > 1 ? "s" : "", suffix,
			(const char*)R(rt, opc > 1 ? opc == 2 : size == 3),
			(const char*)base);
		if (Signed(20, 12) != 0)
			Add(", #%d", (int)Signed(20, 12));
		return Add("]");
	}

	if (Bits(29, 27) != 7 || Bit(25))
		return false;

	bool unsignedOffset = Bit(24);
	if (!unsignedOffset && Bit(21) && Bits(11, 10) == 0)
		return vector ? false : _AtomicOperation();
	uint32_t mode = Bits(11, 10);
	if (!unsignedOffset && Bit(21) && mode != 2)
		return false;

	// the operation and the register
	bool isRegister = !unsignedOffset && Bit(21);
	bool unscaled = !unsignedOffset && !isRegister && mode == 0;
	bool unprivileged = !unsignedOffset && !isRegister && mode == 2;
	const char* stem = unscaled ? "ur" : unprivileged ? "tr" : "r";
	uint32_t scale = size;
	if (vector) {
		if (unprivileged || (opc > 1 && size != 0))
			return false;
		if (opc > 1)
			scale = 4;
		Put("%s%s %s", (opc & 1) != 0 ? "ld" : "st", stem,
			(const char*)F(rt, scale));
	} else if (size == 3 && opc == 2) {
		if (!unsignedOffset && !isRegister && mode != 0)
			return false;
		Put("%s ", unscaled ? "prfum" : "prfm");
		_PrefetchOperation(rt);
	} else {
		if (opc == 3 && size >= 2)
			return false;
		bool is64 = opc > 1 ? opc == 2 : size == 3;
		Put("%s%s%s%s %s", opc == 0 ? "st" : "ld", stem, opc > 1 ? "s" : "",
			size == 0 ? "b" : size == 1 ? "h" : opc > 1 ? "w" : "",
			(const char*)R(rt, is64));
	}

	// the address
	Add(", [%s", (const char*)base);
	if (unsignedOffset) {
		uint32_t offset = Bits(21, 10) << scale;
		if (offset != 0)
			Add(", #0x%x", offset);
		return Add("]");
	}
	if (isRegister) {
		uint32_t option = Bits(15, 13);
		if ((option & 2) == 0)
			return false;
		Add(", %s", (const char*)R(Bits(20, 16), (option & 1) != 0));
		if (option != 3)
			Add(", %s", kExtends[option]);
		else if (Bit(12))
			Add(", lsl");
		if (Bit(12))
			Add(" #%u", scale);
		return Add("]");
	}
	int offset = (int)Signed(20, 12);
	if (mode == 1)
		return Add("], #%d", offset);
	if (offset != 0 || mode == 3)
		Add(", #%d", offset);
	return Add(mode == 3 ? "]!" : "]");
}


bool
Decoder::_DataProcessing2And1Source()
{
	bool is64 = Bit(31);
	uint32_t rm = Bits(20, 16), opcode = Bits(15, 10), rn = Bits(9, 5);
	uint32_t rd = Bits(4, 0);
	if (Bit(29))
		return false;

	if (!Bit(30)) {
		const char* name = NULL;
		switch (opcode) {
			case 2: name = "udiv"; break;
			case 3: name = "sdiv"; break;
			case 8: name = "lsl"; break;
			case 9: name = "lsr"; break;
			case 10: name = "asr"; break;
			case 11: name = "ror"; break;
			case 12:
				if (!is64)
					return false;
				return Put("pacga %s, %s, %s", (const char*)R(rd, true),
					(const char*)R(rn, true), (const char*)R(rm, true, true));
			default:
				if (opcode < 16 || opcode > 23 || ((opcode & 3) == 3) != is64)
					return false;
				return Put("crc32%s%c %s, %s, %s", opcode >= 20 ? "c" : "",
					"bhwx"[opcode & 3], (const char*)R(rd, false),
					(const char*)R(rn, false), (const char*)R(rm, is64));
		}
		return Put("%s %s, %s, %s", name, (const char*)R(rd, is64),
			(const char*)R(rn, is64), (const char*)R(rm, is64));
	}

	if (rm == 0) {
		const char* name = NULL;
		switch (opcode) {
			case 0: name = "rbit"; break;
			case 1: name = "rev16"; break;
			case 2: name = is64 ? "rev32" : "rev"; break;
			case 3: name = is64 ? "rev" : NULL; break;
			case 4: name = "clz"; break;
			case 5: name = "cls"; break;
		}
		if (name == NULL)
			return false;
		return Put("%s %s, %s", name, (const char*)R(rd, is64),
			(const char*)R(rn, is64));
	}
	if (rm == 1 && is64) {
		static const char* const kNames[] = {
			"pacia", "pacib", "pacda", "pacdb", "autia", "autib", "autda",
			"autdb"
		};
		if (opcode < 8) {
			return Put("%s %s, %s", kNames[opcode], (const char*)R(rd, true),
				(const char*)R(rn, true, true));
		}
		if (rn != 31)
			return false;
		if (opcode < 16) {
			return Put("%.4sz%c %s", kNames[opcode - 8],
				kNames[opcode - 8][4], (const char*)R(rd, true));
		}
		if (opcode < 18) {
			return Put("xpac%c %s", opcode == 16 ? 'i' : 'd',
				(const char*)R(rd, true));
		}
	}
	return false;
}


bool
Decoder::_DataRegister()
{
	bool is64 = Bit(31);
	uint32_t opc = Bits(30, 29), rm = Bits(20, 16), rn = Bits(9, 5);
	uint32_t rd = Bits(4, 0);
	Register d = R(rd, is64), n = R(rn, is64), m = R(rm, is64);

	switch (Bits(28, 24)) {
		case 0x0a:
		{
			static const char* const kNames[] = {
				"and", "bic", "orr", "orn", "eor", "eon", "ands", "bics"
			};
			uint32_t operation = (opc << 1) | Bits(21, 21);
			uint32_t shift = Bits(23, 22), amount = Bits(15, 10);
			if (!is64 && amount > 31)
				return false;
			if (operation == 6 && rd == 31)
				Put("tst %s, %s", (const char*)n, (const char*)m);
			else if (operation == 2 && rn == 31 && amount == 0 && shift == 0)
				return Put("mov %s, %s", (const char*)d, (const char*)m);
			else if (operation == 3 && rn == 31)
				Put("mvn %s, %s", (const char*)d, (const char*)m);
			else {
				Put("%s %s, %s, %s", kNames[operation], (const char*)d,
					(const char*)n, (const char*)m);
			}
			if (amount != 0 || shift != 0)
				Add(", %s #%u", kShifts[shift], amount);
			return true;
		}

		case 0x0b:
		{
			bool subtract = Bit(30), flags = Bit(29);
			uint32_t shift = Bits(23, 22);
			if (Bit(21)) {
				uint32_t option = Bits(15, 13), amount = Bits(12, 10);
				if (shift != 0 || amount > 4)
					return false;
				Register source = R(rm, is64 && (option & 3) == 3);
				Register stack = R(rn, is64, true);
				if (flags && rd == 31) {
					Put("%s %s, %s", subtract ? "cmp" : "cmn",
						(const char*)stack, (const char*)source);
				} else {
					Put("%s%s %s, %s, %s", subtract ? "sub" : "add",
						flags ? "s" : "", (const char*)R(rd, is64, !flags),
						(const char*)stack, (const char*)source);
				}
				if (option == (is64 ? 3u : 2u)
					&& (rn == 31 || (rd == 31 && !flags))) {
					return amount != 0 ? Add(", lsl #%u", amount) : true;
				}
				Add(", %s", kExtends[option]);
				return amount != 0 ? Add(" #%u", amount) : true;
			}
			uint32_t amount = Bits(15, 10);
			if (shift == 3 || (!is64 && amount > 31))
				return false;
			if (flags && rd == 31) {
				Put("%s %s, %s", subtract ? "cmp" : "cmn", (const char*)n,
					(const char*)m);
			} else if (subtract && rn == 31) {
				Put("neg%s %s, %s", flags ? "s" : "", (const char*)d,
					(const char*)m);
			} else {
				Put("%s%s %s, %s, %s", subtract ? "sub" : "add",
					flags ? "s" : "", (const char*)d, (const char*)n,
					(const char*)m);
			}
			if (amount != 0 || shift != 0)
				Add(", %s #%u", kShifts[shift], amount);
			return true;
		}

		case 0x1a:
			switch (Bits(23, 21)) {
				case 0:
					if (Bits(15, 10) != 0)
						return false;
					if (Bit(30) && rn == 31) {
						return Put("ngc%s %s, %s", Bit(29) ? "s" : "",
							(const char*)d, (const char*)m);
					}
					return Put("%s%s %s, %s, %s", Bit(30) ? "sbc" : "adc",
						Bit(29) ? "s" : "", (const char*)d, (const char*)n,
						(const char*)m);

				case 2:
				{
					if (!Bit(29) || Bit(10) || Bit(4))
						return false;
					Put("%s %s, ", Bit(30) ? "ccmp" : "ccmn", (const char*)n);
					if (Bit(11))
						Add("#%u", rm);
					else
						Add("%s", (const char*)m);
					return Add(", #%u, %s", Bits(3, 0),
						kConditions[Bits(15, 12)]);
				}

				case 4:
				{
					uint32_t condition = Bits(15, 12);
					if (Bit(29) || Bit(11))
						return false;
					bool invert = Bit(30), increment = Bit(10);
					const char* opposite = kConditions[condition ^ 1];
					if ((invert || increment) && rn == rm && condition < 14) {
						if (!(invert && increment) && rn == 31) {
							return Put("%s %s, %s", invert ? "csetm" : "cset",
								(const char*)d, opposite);
						}
						return Put("%s %s, %s, %s", invert
								? (increment ? "cneg" : "cinv") : "cinc",
							(const char*)d, (const char*)n, opposite);
					}
					return Put("%s %s, %s, %s, %s", invert
							? (increment ? "csneg" : "csinv")
							: (increment ? "csinc" : "csel"),
						(const char*)d, (const char*)n, (const char*)m,
						kConditions[condition]);
				}

				case 6:
					return _DataProcessing2And1Source();
			}
			return false;

		case 0x1b:
		{
			uint32_t ra = Bits(14, 10), operation = Bits(23, 21);
			bool subtract = Bit(15);
			if (opc != 0)
				return false;
			if (operation == 0) {
				if (ra == 31) {
					return Put("%s %s, %s, %s", subtract ? "mneg" : "mul",
						(const char*)d, (const char*)n, (const char*)m);
				}
				return Put("%s %s, %s, %s, %s", subtract ? "msub" : "madd",
					(const char*)d, (const char*)n, (const char*)m,
					(const char*)R(ra, is64));
			}
			if (!is64)
				return false;
			char sign = operation >= 4 ? 'u' : 's';
			if ((operation & 3) == 2) {
				return subtract ? false : Put("%cmulh %s, %s, %s", sign,
					(const char*)d, (const char*)n, (const char*)m);
			}
			if ((operation & 3) != 1)
				return false;
			Register narrowN = R(rn, false), narrowM = R(rm, false);
			if (ra == 31) {
				return Put("%c%s %s, %s, %s", sign,
					subtract ? "mnegl" : "mull", (const char*)d,
					(const char*)narrowN, (const char*)narrowM);
			}
			return Put("%c%s %s, %s, %s, %s", sign,
				subtract ? "msubl" : "maddl", (const char*)d,
				(const char*)narrowN, (const char*)narrowM,
				(const char*)R(ra, true));
		}
	}
	return false;
}


// #pragma mark - floating point and Advanced SIMD


/*!	The value of an 8 bit floating point immediate (VFPExpandImm()). */
static double
expand_float(uint32_t value)
{
	double result = 16 + (value & 15);
	int exponent = ((value >> 4) & 7) ^ 4;
	for (; exponent < 7; exponent++)
		result /= 2;
	return ((value & 0x80) != 0 ? -result : result);
}


bool
Decoder::_FloatConversion(uint32_t size)
{
	bool is64 = Bit(31);
	uint32_t mode = Bits(20, 19), opcode = Bits(18, 16), type = Bits(23, 22);
	uint32_t rn = Bits(9, 5), rd = Bits(4, 0);

	if (!Bit(21)) {
		// fixed point
		uint32_t fraction = 64 - Bits(15, 10);
		if (type == 2 || (!is64 && fraction > 32))
			return false;
		if (mode == 0 && (opcode == 2 || opcode == 3)) {
			return Put("%ccvtf %s, %s, #%u", opcode == 2 ? 's' : 'u',
				(const char*)F(rd, size), (const char*)R(rn, is64), fraction);
		}
		if (mode == 3 && opcode < 2) {
			return Put("fcvtz%c %s, %s, #%u", opcode == 0 ? 's' : 'u',
				(const char*)R(rd, is64), (const char*)F(rn, size), fraction);
		}
		return false;
	}

	if (opcode >= 6) {
		if (type == 2 && mode == 1 && is64) {
			return opcode == 6
				? Put("fmov %s, v%u.d[1]", (const char*)R(rd, true), rn)
				: Put("fmov v%u.d[1], %s", rd, (const char*)R(rn, true));
		}
		if (type == 1 && mode == 3 && opcode == 6 && !is64) {
			return Put("fjcvtzs %s, %s", (const char*)R(rd, false),
				(const char*)F(rn, 3));
		}
		if (mode != 0 || type == 2 || (type != 3 && (type == 1) != is64))
			return false;
		return opcode == 6
			? Put("fmov %s, %s", (const char*)R(rd, is64),
				(const char*)F(rn, size))
			: Put("fmov %s, %s", (const char*)F(rd, size),
				(const char*)R(rn, is64));
	}
	if (type == 2)
		return false;
	if (opcode == 2 || opcode == 3) {
		if (mode != 0)
			return false;
		return Put("%ccvtf %s, %s", opcode == 2 ? 's' : 'u',
			(const char*)F(rd, size), (const char*)R(rn, is64));
	}
	if (opcode >= 4 && mode != 0)
		return false;
	return Put("fcvt%c%c %s, %s", opcode >= 4 ? 'a' : "npmz"[mode],
		(opcode & 1) != 0 ? 'u' : 's', (const char*)R(rd, is64),
		(const char*)F(rn, size));
}


bool
Decoder::_FloatScalar()
{
	uint32_t type = Bits(23, 22), rm = Bits(20, 16), rn = Bits(9, 5);
	uint32_t rd = Bits(4, 0);
	uint32_t size = type == 0 ? 2 : type == 1 ? 3 : 1;

	if (Bits(30, 29) != 0)
		return false;
	if (Bit(24)) {
		if (Bit(31) || type == 2)
			return false;
		static const char* const kNames[] = {
			"fmadd", "fmsub", "fnmadd", "fnmsub"
		};
		return Put("%s %s, %s, %s, %s",
			kNames[(Bits(21, 21) << 1) | Bits(15, 15)],
			(const char*)F(rd, size), (const char*)F(rn, size),
			(const char*)F(rm, size), (const char*)F(Bits(14, 10), size));
	}
	if (!Bit(21) || Bits(15, 10) == 0)
		return _FloatConversion(size);
	if (Bit(31))
		return false;

	switch (Bits(11, 10)) {
		case 1:
			if (type == 2)
				return false;
			return Put("fccmp%s %s, %s, #%u, %s", Bit(4) ? "e" : "",
				(const char*)F(rn, size), (const char*)F(rm, size),
				Bits(3, 0), kConditions[Bits(15, 12)]);
		case 2:
		{
			static const char* const kNames[] = {
				"fmul", "fdiv", "fadd", "fsub", "fmax", "fmin", "fmaxnm",
				"fminnm", "fnmul"
			};
			uint32_t opcode = Bits(15, 12);
			if (opcode > 8 || type == 2)
				return false;
			return Put("%s %s, %s, %s", kNames[opcode],
				(const char*)F(rd, size), (const char*)F(rn, size),
				(const char*)F(rm, size));
		}
		case 3:
			if (type == 2)
				return false;
			return Put("fcsel %s, %s, %s, %s", (const char*)F(rd, size),
				(const char*)F(rn, size), (const char*)F(rm, size),
				kConditions[Bits(15, 12)]);
	}

	if (Bit(12)) {
		if (rn != 0 || type == 2)
			return false;
		return Put("fmov %s, #%.8f", (const char*)F(rd, size),
			expand_float(Bits(20, 13)));
	}
	if (Bit(13)) {
		if (Bits(15, 14) != 0 || Bits(2, 0) != 0 || type == 2)
			return false;
		Put("fcmp%s %s, ", Bit(4) ? "e" : "", (const char*)F(rn, size));
		if (!Bit(3))
			return Add("%s", (const char*)F(rm, size));
		return Add("#0.0");
	}
	if (!Bit(14))
		return false;

	uint32_t opcode = Bits(20, 15);
	if (opcode >= 4 && opcode < 8) {
		uint32_t target = opcode == 4 ? 2 : opcode == 5 ? 3 : 1;
		if (target == size || opcode == 6 || type == 2)
			return false;
		return Put("fcvt %s, %s", (const char*)F(rd, target),
			(const char*)F(rn, size));
	}
	static const char* const kNames[] = {
		"fmov", "fabs", "fneg", "fsqrt", NULL, NULL, NULL, NULL, "frintn",
		"frintp", "frintm", "frintz", "frinta", NULL, "frintx", "frinti"
	};
	if (opcode > 15 || kNames[opcode] == NULL || type == 2)
		return false;
	return Put("%s %s, %s", kNames[opcode], (const char*)F(rd, size),
		(const char*)F(rn, size));
}


bool
Decoder::_VectorThreeSame(bool scalar)
{
	bool full = Bit(30), u = Bit(29);
	uint32_t size = Bits(23, 22), opcode = Bits(15, 11);
	uint32_t rm = Bits(20, 16), rn = Bits(9, 5), rd = Bits(4, 0);
	const char* name = NULL;

	if (opcode == 3) {
		static const char* const kNames[] = {
			"and", "bic", "orr", "orn", "eor", "bsl", "bit", "bif"
		};
		if (scalar)
			return false;
		uint32_t operation = (u << 2) | size;
		if (operation == 2 && rm == rn) {
			return Put("mov %s, %s", (const char*)V(rd, 0, full),
				(const char*)V(rn, 0, full));
		}
		name = kNames[operation];
		size = 0;
	} else if (opcode < 24) {
		// a table by opcode: the signed and the unsigned instruction and the
		// element sizes: 'a' all, 'n' not 64 bits, '8' bytes, 'h' 16 and 32
		static const struct {
			const char* names[2];
			char sizes[2];
			bool scalar;
		} kTable[24] = {
			{ { "shadd", "uhadd" }, { 'n', 'n' }, false },
			{ { "sqadd", "uqadd" }, { 'a', 'a' }, true },
			{ { "srhadd", "urhadd" }, { 'n', 'n' }, false },
			{ { NULL, NULL }, { 0, 0 }, false },
			{ { "shsub", "uhsub" }, { 'n', 'n' }, false },
			{ { "sqsub", "uqsub" }, { 'a', 'a' }, true },
			{ { "cmgt", "cmhi" }, { 'a', 'a' }, true },
			{ { "cmge", "cmhs" }, { 'a', 'a' }, true },
			{ { "sshl", "ushl" }, { 'a', 'a' }, true },
			{ { "sqshl", "uqshl" }, { 'a', 'a' }, true },
			{ { "srshl", "urshl" }, { 'a', 'a' }, true },
			{ { "sqrshl", "uqrshl" }, { 'a', 'a' }, true },
			{ { "smax", "umax" }, { 'n', 'n' }, false },
			{ { "smin", "umin" }, { 'n', 'n' }, false },
			{ { "sabd", "uabd" }, { 'n', 'n' }, false },
			{ { "saba", "uaba" }, { 'n', 'n' }, false },
			{ { "add", "sub" }, { 'a', 'a' }, true },
			{ { "cmtst", "cmeq" }, { 'a', 'a' }, true },
			{ { "mla", "mls" }, { 'n', 'n' }, false },
			{ { "mul", "pmul" }, { 'n', '8' }, false },
			{ { "smaxp", "umaxp" }, { 'n', 'n' }, false },
			{ { "sminp", "uminp" }, { 'n', 'n' }, false },
			{ { "sqdmulh", "sqrdmulh" }, { 'h', 'h' }, true },
			{ { "addp", NULL }, { 'a', 0 }, false }
		};
		name = kTable[opcode].names[u];
		char sizes = kTable[opcode].sizes[u];
		if (name == NULL || (sizes == 'n' && size == 3)
			|| (sizes == '8' && size != 0)
			|| (sizes == 'h' && (size == 0 || size == 3))) {
			return false;
		}
		if (scalar) {
			// only the saturating ones have other sizes than 64 bits
			bool saturating = opcode == 1 || opcode == 5 || opcode == 9
				|| opcode == 11 || opcode == 22;
			if (!kTable[opcode].scalar || (!saturating && size != 3))
				return false;
		}
	} else {
		static const char* const kNames[2][16] = {
			{ "fmaxnm", "fmla", "fadd", "fmulx", "fcmeq", NULL, "fmax",
				"frecps", "fminnm", "fmls", "fsub", NULL, NULL, NULL, "fmin",
				"frsqrts" },
			{ "fmaxnmp", NULL, "faddp", "fmul", "fcmge", "facge", "fmaxp",
				"fdiv", "fminnmp", NULL, "fabd", NULL, "fcmgt", "facgt",
				"fminp", NULL }
		};
		uint32_t index = (Bits(23, 23) << 3) | (opcode - 24);
		name = kNames[u][index];
		size = 2 + Bits(22, 22);
		if (scalar) {
			bool allowed = u ? (index == 4 || index == 5 || index == 10
					|| index == 12 || index == 13)
				: (index == 3 || index == 4 || index == 7 || index == 15);
			if (!allowed)
				return false;
		}
	}
	if (name == NULL)
		return false;
	if (scalar) {
		return Put("%s %s, %s, %s", name, (const char*)F(rd, size),
			(const char*)F(rn, size), (const char*)F(rm, size));
	}
	if (size == 3 && !full)
		return false;
	return Put("%s %s, %s, %s", name, (const char*)V(rd, size, full),
		(const char*)V(rn, size, full), (const char*)V(rm, size, full));
}


bool
Decoder::_VectorTwoMisc(bool scalar)
{
	bool full = Bit(30), u = Bit(29);
	uint32_t size = Bits(23, 22), opcode = Bits(16, 12);
	uint32_t rn = Bits(9, 5), rd = Bits(4, 0);
	const char* half = full ? "2" : "";
	const char* name = NULL;
	const char* zero = "";

	switch (opcode) {
		case 0: case 1:
			if (scalar || size >= (opcode == 1 ? 1u : u ? 2u : 3u)
				|| (opcode == 1 && u)) {
				return false;
			}
			name = opcode == 1 ? "rev16" : u ? "rev32" : "rev64";
			break;
		case 2: case 6:
			if (scalar || size == 3)
				return false;
			return Put("%c%s %s, %s", u ? 'u' : 's',
				opcode == 2 ? "addlp" : "adalp",
				(const char*)V(rd, size + 1, full),
				(const char*)V(rn, size, full));
		case 3:
			name = u ? "usqadd" : "suqadd";
			break;
		case 4:
			if (scalar || size == 3)
				return false;
			name = u ? "clz" : "cls";
			break;
		case 5:
			if (scalar || size > (u ? 1u : 0u))
				return false;
			name = !u ? "cnt" : size == 0 ? "mvn" : "rbit";
			size = 0;
			break;
		case 7:
			name = u ? "sqneg" : "sqabs";
			break;
		case 8: case 9: case 10:
		{
			static const char* const kNames[] = {
				"cmgt", "cmge", "cmeq", "cmle", "cmlt", NULL
			};
			name = kNames[(opcode - 8) * 2 + u];
			if (name == NULL || (scalar && size != 3))
				return false;
			zero = ", #0";
			break;
		}
		case 11:
			if (scalar && size != 3)
				return false;
			name = u ? "neg" : "abs";
			break;
		case 18: case 20:
		{
			if (size == 3 || (opcode == 18 && !u && scalar))
				return false;
			name = opcode == 18 ? (u ? "sqxtun" : "xtn")
				: (u ? "uqxtn" : "sqxtn");
			if (scalar) {
				return Put("%s %s, %s", name, (const char*)F(rd, size),
					(const char*)F(rn, size + 1));
			}
			return Put("%s%s %s, %s", name, half,
				(const char*)V(rd, size, full),
				(const char*)V(rn, size + 1, true));
		}
		case 19:
			if (!u || scalar || size == 3)
				return false;
			return Put("shll%s %s, %s, #%u", half,
				(const char*)V(rd, size + 1, true),
				(const char*)V(rn, size, full), 8u << size);
		case 22:
			if (size > 1 || (scalar && !u) || (u && size == 0))
				return false;
			if (scalar) {
				return Put("fcvtxn %s, %s", (const char*)F(rd, 2),
					(const char*)F(rn, 3));
			}
			return Put("fcvt%s%s %s, %s", u ? "xn" : "n", half,
				(const char*)V(rd, size + 1, full),
				(const char*)V(rn, size + 2, true));
		case 23:
			if (size > 1 || scalar || u)
				return false;
			return Put("fcvtl%s %s, %s", half,
				(const char*)V(rd, size + 2, true),
				(const char*)V(rn, size + 1, full));
		default:
		{
			if (opcode < 12)
				return false;
			// floating point; by the upper size bit, u and the opcode
			static const char* const kNames[4][20] = {
				{ NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
					NULL, NULL, "frintn", "frintm", "fcvtns", "fcvtms",
					"fcvtas", "scvtf", NULL, NULL },
				{ NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
					NULL, NULL, "frinta", "frintx", "fcvtnu", "fcvtmu",
					"fcvtau", "ucvtf", NULL, NULL },
				{ "fcmgt", "fcmeq", "fcmlt", "fabs", NULL, NULL, NULL, NULL,
					NULL, NULL, NULL, NULL, "frintp", "frintz", "fcvtps",
					"fcvtzs", "urecpe", "frecpe", NULL, "frecpx" },
				{ "fcmge", "fcmle", NULL, "fneg", NULL, NULL, NULL, NULL,
					NULL, NULL, NULL, NULL, NULL, "frinti", "fcvtpu",
					"fcvtzu", "ursqrte", "frsqrte", NULL, "fsqrt" }
			};
			bool upper = Bit(23);
			name = kNames[(upper << 1) | u][opcode - 12];
			size = 2 + Bits(22, 22);
			if (name == NULL)
				return false;
			bool estimate = opcode == 28 && upper;
			if (estimate && (size == 3 || scalar))
				return false;
			if (opcode < 15)
				zero = ", #0.0";
			if (scalar && (opcode == 15 || opcode == 24 || opcode == 25
					|| (opcode == 31 && u))) {
				return false;
			}
			if (!scalar && opcode == 31 && !u)
				return false;
			break;
		}
	}
	if (scalar) {
		return Put("%s %s, %s%s", name, (const char*)F(rd, size),
			(const char*)F(rn, size), zero);
	}
	if (size == 3 && !full)
		return false;
	return Put("%s %s, %s%s", name, (const char*)V(rd, size, full),
		(const char*)V(rn, size, full), zero);
}


/*!	Across lanes, and the scalar pairwise instructions. */
bool
Decoder::_VectorAcross()
{
	bool scalar = Bit(28), full = Bit(30), u = Bit(29);
	uint32_t size = Bits(23, 22), opcode = Bits(16, 12);
	uint32_t rn = Bits(9, 5), rd = Bits(4, 0);
	const char* name = NULL;

	if (scalar) {
		if (opcode == 27 && !u) {
			return size != 3 ? false : Put("addp %s, %s",
				(const char*)F(rd, 3), (const char*)V(rn, 3, true));
		}
		bool minimum = Bit(23);
		switch (opcode) {
			case 12: name = minimum ? "fminnmp" : "fmaxnmp"; break;
			case 13: name = minimum ? NULL : "faddp"; break;
			case 15: name = minimum ? "fminp" : "fmaxp"; break;
		}
		if (name == NULL || !u)
			return false;
		size = 2 + Bits(22, 22);
		return Put("%s %s, %s", name, (const char*)F(rd, size),
			(const char*)V(rn, size, size == 3));
	}

	if (opcode == 12 || opcode == 15) {
		if (!u || !full || Bit(22))
			return false;
		return Put("f%s%sv %s, %s", Bit(23) ? "min" : "max",
			opcode == 12 ? "nm" : "", (const char*)F(rd, 2),
			(const char*)V(rn, 2, true));
	}
	if (size == 3 || (size == 2 && !full))
		return false;
	switch (opcode) {
		case 3: name = u ? "uaddlv" : "saddlv"; break;
		case 10: name = u ? "umaxv" : "smaxv"; break;
		case 26: name = u ? "uminv" : "sminv"; break;
		case 27: name = u ? NULL : "addv"; break;
	}
	if (name == NULL)
		return false;
	return Put("%s %s, %s", name, (const char*)F(rd, size + (opcode == 3)),
		(const char*)V(rn, size, full));
}


bool
Decoder::_VectorCopy(bool scalar)
{
	bool full = Bit(30);
	uint32_t select = Bits(20, 16), opcode = Bits(14, 11);
	uint32_t rn = Bits(9, 5), rd = Bits(4, 0);
	if ((select & 15) == 0)
		return false;
	uint32_t size = LowestBit(select);
	uint32_t index = select >> (size + 1);

	if (scalar) {
		if (Bit(29) || opcode != 0)
			return false;
		return Put("mov %s, %s", (const char*)F(rd, size),
			(const char*)E(rn, size, index));
	}
	if (Bit(29)) {
		if (!full)
			return false;
		return Put("mov %s, %s", (const char*)E(rd, size, index),
			(const char*)E(rn, size, opcode >> size));
	}
	switch (opcode) {
		case 0:
			if (size == 3 && !full)
				return false;
			return Put("dup %s, %s", (const char*)V(rd, size, full),
				(const char*)E(rn, size, index));
		case 1:
			if (size == 3 && !full)
				return false;
			return Put("dup %s, %s", (const char*)V(rd, size, full),
				(const char*)R(rn, size == 3));
		case 3:
			if (!full)
				return false;
			return Put("mov %s, %s", (const char*)E(rd, size, index),
				(const char*)R(rn, size == 3));
		case 5:
			if (size > (full ? 2u : 1u))
				return false;
			return Put("smov %s, %s", (const char*)R(rd, full),
				(const char*)E(rn, size, index));
		case 7:
			if (full != (size == 3))
				return false;
			return Put("%s %s, %s", size >= 2 ? "mov" : "umov",
				(const char*)R(rd, full), (const char*)E(rn, size, index));
	}
	return false;
}


bool
Decoder::_VectorShift(bool scalar)
{
	bool full = Bit(30), u = Bit(29);
	uint32_t immediate = Bits(22, 16), opcode = Bits(15, 11);
	uint32_t rn = Bits(9, 5), rd = Bits(4, 0);
	uint32_t size = HighestBit(immediate) - 3;
	uint32_t bits = 8u << size;
	uint32_t right = 2 * bits - immediate, left = immediate - bits;
	const char* name = NULL;
	uint32_t amount = right;

	if (opcode >= 16 && opcode <= 20) {
		static const char* const kNarrow[2][4] = {
			{ "shrn", "rshrn", "sqshrn", "sqrshrn" },
			{ "sqshrun", "sqrshrun", "uqshrn", "uqrshrn" }
		};
		if (size == 3)
			return false;
		if (opcode == 20) {
			if (scalar)
				return false;
			if (left == 0) {
				return Put("%cxtl%s %s, %s", u ? 'u' : 's', full ? "2" : "",
					(const char*)V(rd, size + 1, true),
					(const char*)V(rn, size, full));
			}
			return Put("%cshll%s %s, %s, #%u", u ? 'u' : 's', full ? "2" : "",
				(const char*)V(rd, size + 1, true),
				(const char*)V(rn, size, full), left);
		}
		name = kNarrow[u][opcode - 16];
		if (scalar) {
			if (opcode < 18 && !u)
				return false;
			return Put("%s %s, %s, #%u", name, (const char*)F(rd, size),
				(const char*)F(rn, size + 1), right);
		}
		return Put("%s%s %s, %s, #%u", name, full ? "2" : "",
			(const char*)V(rd, size, full),
			(const char*)V(rn, size + 1, true), right);
	}

	bool any = false;
	switch (opcode) {
		case 0: name = u ? "ushr" : "sshr"; break;
		case 2: name = u ? "usra" : "ssra"; break;
		case 4: name = u ? "urshr" : "srshr"; break;
		case 6: name = u ? "ursra" : "srsra"; break;
		case 8: name = u ? "sri" : NULL; break;
		case 10: name = u ? "sli" : "shl"; amount = left; break;
		case 12: name = u ? "sqshlu" : NULL; amount = left; any = true; break;
		case 14:
			name = u ? "uqshl" : "sqshl";
			amount = left;
			any = true;
			break;
		case 28: case 31:
			if (size < 2)
				return false;
			name = opcode == 28 ? (u ? "ucvtf" : "scvtf")
				: (u ? "fcvtzu" : "fcvtzs");
			any = true;
			break;
	}
	if (name == NULL)
		return false;
	if (scalar) {
		if (!any && size != 3)
			return false;
		return Put("%s %s, %s, #%u", name, (const char*)F(rd, size),
			(const char*)F(rn, size), amount);
	}
	if (size == 3 && !full)
		return false;
	return Put("%s %s, %s, #%u", name, (const char*)V(rd, size, full),
		(const char*)V(rn, size, full), amount);
}


bool
Decoder::_VectorModifiedImmediate()
{
	bool full = Bit(30), op = Bit(29);
	uint32_t mode = Bits(15, 12), rd = Bits(4, 0);
	uint32_t immediate = (Bits(18, 16) << 5) | Bits(9, 5);
	if (Bit(11))
		return false;

	if (mode < 12) {
		uint32_t size = mode < 8 ? 2 : 1;
		uint32_t shift = ((mode >> 1) & (mode < 8 ? 3 : 1)) * 8;
		const char* name = (mode & 1) != 0 ? (op ? "bic" : "orr")
			: (op ? "mvni" : "movi");
		Put("%s %s, #0x%x", name, (const char*)V(rd, size, full), immediate);
		return shift != 0 ? Add(", lsl #%u", shift) : true;
	}
	if (mode < 14) {
		return Put("%s %s, #0x%x, msl #%u", op ? "mvni" : "movi",
			(const char*)V(rd, 2, full), immediate, mode == 12 ? 8 : 16);
	}
	if (mode == 14) {
		if (!op) {
			return Put("movi %s, #0x%x", (const char*)V(rd, 0, full),
				immediate);
		}
		uint64_t value = 0;
		for (int i = 0; i < 8; i++) {
			if ((immediate & (1 << i)) != 0)
				value |= (uint64_t)0xff << (i * 8);
		}
		return Put("movi %s, #0x%" PRIx64, full
				? (const char*)V(rd, 3, true) : (const char*)F(rd, 3), value);
	}
	if (op && !full)
		return false;
	return Put("fmov %s, #%.8f", (const char*)V(rd, op ? 3 : 2, full),
		expand_float(immediate));
}


bool
Decoder::_VectorThreeDifferent(bool scalar)
{
	bool full = Bit(30), u = Bit(29);
	uint32_t size = Bits(23, 22), opcode = Bits(15, 12);
	uint32_t rm = Bits(20, 16), rn = Bits(9, 5), rd = Bits(4, 0);
	static const char* const kNames[2][16] = {
		{ "saddl", "saddw", "ssubl", "ssubw", "addhn", "sabal", "subhn",
			"sabdl", "smlal", "sqdmlal", "smlsl", "sqdmlsl", "smull",
			"sqdmull", "pmull", NULL },
		{ "uaddl", "uaddw", "usubl", "usubw", "raddhn", "uabal", "rsubhn",
			"uabdl", "umlal", NULL, "umlsl", NULL, "umull", NULL, NULL, NULL }
	};
	const char* name = kNames[u][opcode];
	bool doubling = opcode == 9 || opcode == 11 || opcode == 13;
	if (name == NULL || (doubling && (size == 0 || size == 3))
		|| (scalar && !doubling)) {
		return false;
	}
	if (opcode == 14 ? (size != 0 && size != 3) : size == 3)
		return false;
	if (scalar) {
		return Put("%s %s, %s, %s", name, (const char*)F(rd, size + 1),
			(const char*)F(rn, size), (const char*)F(rm, size));
	}
	Register narrow = V(rd, size, full), wide = V(rd, size + 1, true);
	if (opcode == 4 || opcode == 6) {
		return Put("%s%s %s, %s, %s", name, full ? "2" : "",
			(const char*)narrow, (const char*)V(rn, size + 1, true),
			(const char*)V(rm, size + 1, true));
	}
	bool wideSource = opcode == 1 || opcode == 3;
	return Put("%s%s %s, %s, %s", name, full ? "2" : "", (const char*)wide,
		(const char*)V(rn, size + wideSource, wideSource || full),
		(const char*)V(rm, size, full));
}


/*!	By element: the second operand is one element of a register. */
bool
Decoder::_VectorElement(bool scalar)
{
	bool full = Bit(30), u = Bit(29);
	uint32_t size = Bits(23, 22), opcode = Bits(15, 12);
	uint32_t rn = Bits(9, 5), rd = Bits(4, 0);
	static const char* const kNames[2][16] = {
		{ NULL, "fmla", "smlal", "sqdmlal", NULL, "fmls", "smlsl", "sqdmlsl",
			"mul", "fmul", "smull", "sqdmull", "sqdmulh", "sqrdmulh", NULL,
			NULL },
		{ "mla", NULL, "umlal", NULL, "mls", NULL, "umlsl", NULL, NULL,
			"fmulx", "umull", NULL, NULL, NULL, NULL, NULL }
	};
	const char* name = kNames[u][opcode];
	if (name == NULL)
		return false;
	bool isFloat = (opcode & 3) == 1 && opcode != 13;
	bool isLong = (opcode & 2) != 0;
	uint32_t rm = Bits(20, 16), index;
	if (isFloat) {
		if (size < 2 || (size == 3 && Bit(21)))
			return false;
		index = size == 3 ? Bits(11, 11) : (Bits(11, 11) << 1) | Bits(21, 21);
	} else if (size == 1) {
		index = (Bits(11, 11) << 2) | Bits(21, 20);
		rm &= 15;
	} else if (size == 2)
		index = (Bits(11, 11) << 1) | Bits(21, 21);
	else
		return false;
	Register element = E(rm, size, index);
	if (scalar) {
		if (!isFloat && (u || (opcode != 3 && opcode != 7 && opcode < 11)))
			return false;
		return Put("%s %s, %s, %s", name, (const char*)F(rd, size + isLong),
			(const char*)F(rn, size), (const char*)element);
	}
	if (size == 3 && !full)
		return false;
	return Put("%s%s %s, %s, %s", name, isLong && full ? "2" : "",
		isLong ? (const char*)V(rd, size + 1, true)
			: (const char*)V(rd, size, full),
		(const char*)V(rn, size, full), (const char*)element);
}


bool
Decoder::_Crypto()
{
	uint32_t rm = Bits(20, 16), rn = Bits(9, 5), rd = Bits(4, 0);

	if (Bits(31, 17) == 0x2714 && Bits(11, 10) == 2) {
		static const char* const kNames[] = { "e", "d", "mc", "imc" };
		uint32_t opcode = Bits(16, 12);
		if (opcode < 4 || opcode > 7)
			return false;
		return Put("aes%s %s, %s", kNames[opcode - 4],
			(const char*)V(rd, 0, true), (const char*)V(rn, 0, true));
	}
	if (Bits(31, 17) == 0x2f14 && Bits(11, 10) == 2) {
		switch (Bits(16, 12)) {
			case 0:
				return Put("sha1h s%u, s%u", rd, rn);
			case 1:
			case 2:
				return Put("%s %s, %s", Bit(12) ? "sha1su1" : "sha256su0",
					(const char*)V(rd, 2, true), (const char*)V(rn, 2, true));
		}
		return false;
	}
	if (Bits(31, 21) == 0x2f0 && !Bit(15) && Bits(11, 10) == 0) {
		uint32_t opcode = Bits(14, 12);
		if (opcode == 3 || opcode == 6) {
			return Put("%s %s, %s, %s", opcode == 3 ? "sha1su0" : "sha256su1",
				(const char*)V(rd, 2, true), (const char*)V(rn, 2, true),
				(const char*)V(rm, 2, true));
		}
		if (opcode < 3) {
			return Put("sha1%c q%u, s%u, %s", "cpm"[opcode], rd, rn,
				(const char*)V(rm, 2, true));
		}
		if (opcode < 6) {
			return Put("sha256h%s q%u, q%u, %s", opcode == 5 ? "2" : "", rd,
				rn, (const char*)V(rm, 2, true));
		}
	}
	return false;
}


bool
Decoder::_FloatAndVector()
{
	bool scalar = Bit(28);
	if (Bits(28, 25) == 0xf && !Bit(30))
		return _FloatScalar();

	// what is left of the scalar instructions has bits 31 and 30 set to 01
	if (Bit(31))
		return false;
	if (_Crypto())
		return true;
	bool full = Bit(30);
	uint32_t rm = Bits(20, 16), rn = Bits(9, 5), rd = Bits(4, 0);

	if (Bit(24)) {
		if (!Bit(10))
			return _VectorElement(scalar);
		if (Bit(23))
			return false;
		if (Bits(22, 19) == 0)
			return scalar ? false : _VectorModifiedImmediate();
		return _VectorShift(scalar);
	}
	if (Bit(21)) {
		if (Bit(10))
			return _VectorThreeSame(scalar);
		if (!Bit(11))
			return _VectorThreeDifferent(scalar);
		if (Bits(20, 17) == 0)
			return _VectorTwoMisc(scalar);
		if (Bits(20, 17) == 8)
			return _VectorAcross();
		return false;
	}

	if (Bits(23, 22) == 0 && !Bit(15) && Bit(10))
		return _VectorCopy(scalar);
	if (scalar || Bit(15))
		return false;
	if (Bit(29)) {
		uint32_t index = Bits(14, 11);
		if (Bits(23, 22) != 0 || Bit(10) || (!full && index > 7))
			return false;
		return Put("ext %s, %s, %s, #%u", (const char*)V(rd, 0, full),
			(const char*)V(rn, 0, full), (const char*)V(rm, 0, full), index);
	}
	if (Bits(11, 10) == 2) {
		static const char* const kNames[] = {
			NULL, "uzp1", "trn1", "zip1", NULL, "uzp2", "trn2", "zip2"
		};
		uint32_t size = Bits(23, 22);
		const char* name = kNames[Bits(14, 12)];
		if (name == NULL || (size == 3 && !full))
			return false;
		return Put("%s %s, %s, %s", name, (const char*)V(rd, size, full),
			(const char*)V(rn, size, full), (const char*)V(rm, size, full));
	}
	if (Bits(11, 10) == 0 && Bits(23, 22) == 0) {
		uint32_t count = Bits(14, 13) + 1;
		Put("%s %s, { ", Bit(12) ? "tbx" : "tbl",
			(const char*)V(rd, 0, full));
		for (uint32_t i = 0; i < count; i++) {
			Add("%s%s", i > 0 ? ", " : "",
				(const char*)V((rn + i) % 32, 0, true));
		}
		return Add(" }, %s", (const char*)V(rm, 0, full));
	}
	return false;
}


}	// namespace


bool
arm64_decode(uint32_t code, uint64_t address, char* buffer, size_t bufferSize,
	arm64_instruction& _info)
{
	_info.kind = ARM64_INSTRUCTION_OTHER;
	_info.hasTarget = false;
	_info.target = 0;
	_info.targetRegister = -1;

	Decoder decoder(code, address, buffer, bufferSize, _info);
	if (decoder.Decode())
		return true;
	snprintf(buffer, bufferSize, ".inst 0x%08" PRIx32, code);
	return false;
}

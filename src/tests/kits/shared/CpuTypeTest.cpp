/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <arm64_isa_level.h>
#include <cpu_type.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


#if defined(__i386__) || defined(__x86_64__)

class CpuTypeTests : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(CpuTypeTests);
	CPPUNIT_TEST(NameWithInitialSpaces_ParseIntel_ReturnsNameWithoutSpaces);
	CPPUNIT_TEST(NameWithVendor_ParseIntel_ReturnsNameWithoutVendor);
	CPPUNIT_TEST(NameWithRegisteredMarkVendor_ParseIntel_ReturnsNameWithoutVendorAndMark);
	CPPUNIT_TEST(NameWithTextRAndTM_ParseIntel_ReplacesWithUTF8);
	CPPUNIT_TEST(NameWithCPUProcessor_ParseIntel_RemovesWords);
	CPPUNIT_TEST(NameWithAtRemainder_ParseIntel_RemovesRemainder);
	CPPUNIT_TEST(NameWithDuplicateSpacesInTheMiddle_ParseIntel_RemovesDuplicates);
	CPPUNIT_TEST(NameWithDuplicateSpacesAtTheEnd_ParseIntel_RemovesDuplicates);
	CPPUNIT_TEST(NameWithMHzWithoutAtCharBefore_ParseIntel_RemovesClockValue);
	CPPUNIT_TEST(NameWithGHzWithoutAtCharBefore_ParseIntel_RemovesClockValue);
	CPPUNIT_TEST(NameWithDecimalWithoutAtCharBefore_ParseIntel_RemovesClockValue);
	CPPUNIT_TEST(NameWithEverything_ParseIntel_ReturnsExpectedName);
	CPPUNIT_TEST_SUITE_END();

public:
	void NameWithInitialSpaces_ParseIntel_ReturnsNameWithoutSpaces()
	{
		const char* name = "     test";
		const char* expected = "test";
		const char* result = parse_intel(name);
		CPPUNIT_ASSERT_EQUAL(0, strcmp(expected, result));
	}

	void NameWithVendor_ParseIntel_ReturnsNameWithoutVendor()
	{
		const char* name = "Intel Core 2";
		const char* expected = "Core 2";
		const char* result = parse_intel(name);
		CPPUNIT_ASSERT_EQUAL(0, strcmp(expected, result));
	}

	void NameWithRegisteredMarkVendor_ParseIntel_ReturnsNameWithoutVendorAndMark()
	{
		const char* name = "Intel(R) Core 2";
		const char* expected = "Core 2";
		const char* result = parse_intel(name);
		CPPUNIT_ASSERT_EQUAL(0, strcmp(expected, result));
	}

	void NameWithTextRAndTM_ParseIntel_ReplacesWithUTF8()
	{
		const char* name = "Core(R) Centrino(TM) Ultra";
		const char* expected = "Core® Centrino™ Ultra";
		const char* result = parse_intel(name);
		CPPUNIT_ASSERT_EQUAL(0, strcmp(expected, result));
	}

	void NameWithCPUProcessor_ParseIntel_RemovesWords()
	{
		const char* name = "Core CPU 2 processor";
		const char* expected = "Core 2";
		const char* result = parse_intel(name);
		CPPUNIT_ASSERT_EQUAL(0, strcmp(expected, result));
	}

	void NameWithAtRemainder_ParseIntel_RemovesRemainder()
	{
		const char* name = "Core 2 @ 3 GHz per core";
		const char* expected = "Core 2";
		const char* result = parse_intel(name);
		CPPUNIT_ASSERT_EQUAL(0, strcmp(expected, result));
	}

	void NameWithDuplicateSpacesInTheMiddle_ParseIntel_RemovesDuplicates()
	{
		const char* name = "Core        2   Duo";
		const char* expected = "Core 2 Duo";
		const char* result = parse_intel(name);
		CPPUNIT_ASSERT_EQUAL(0, strcmp(expected, result));
	}

	void NameWithDuplicateSpacesAtTheEnd_ParseIntel_RemovesDuplicates()
	{
		const char* name = "Core 2      ";
		const char* expected = "Core 2";
		const char* result = parse_intel(name);
		CPPUNIT_ASSERT_EQUAL(0, strcmp(expected, result));
	}

	void NameWithMHzWithoutAtCharBefore_ParseIntel_RemovesClockValue()
	{
		const char* name = "Celeron M 900MHz";
		const char* expected = "Celeron M";
		const char* result = parse_intel(name);
		CPPUNIT_ASSERT_EQUAL(0, strcmp(expected, result));
	}

	void NameWithGHzWithoutAtCharBefore_ParseIntel_RemovesClockValue()
	{
		const char* name = "Pentium D 2GHz";
		const char* expected = "Pentium D";
		const char* result = parse_intel(name);
		CPPUNIT_ASSERT_EQUAL(0, strcmp(expected, result));
	}

	void NameWithDecimalWithoutAtCharBefore_ParseIntel_RemovesClockValue()
	{
		const char* name = "Celeron M 1.5GHz";
		const char* expected = "Celeron M";
		const char* result = parse_intel(name);
		CPPUNIT_ASSERT_EQUAL(0, strcmp(expected, result));
	}

	void NameWithEverything_ParseIntel_ReturnsExpectedName()
	{
		const char* name = "Intel(R) Celeron(R) CPU Core(TM)      1500MHz @ 1.5GHz";
		const char* expected = "Celeron® Core™";
		const char* result = parse_intel(name);
		CPPUNIT_ASSERT_EQUAL(0, strcmp(expected, result));
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(CpuTypeTests, getTestSuiteName());


class AmdCpuTypeTests : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(AmdCpuTypeTests);
	CPPUNIT_TEST(Ryzen16Core_ParseAmd_RemovesCoreCount);
	CPPUNIT_TEST(RyzenOtherCoreCounts_ParseAmd_RemovesCoreCount);
	CPPUNIT_TEST(ThreadripperPluralCores_ParseAmd_RemovesCoreCount);
	CPPUNIT_TEST(CoreCountWithSpace_ParseAmd_RemovesCoreCount);
	CPPUNIT_TEST(LegacyNames_ParseAmd_KeepsPreviousResults);
	CPPUNIT_TEST(WithGraphics_ParseAmd_CutsRemainder);
	CPPUNIT_TEST(InitialMobile_ParseAmd_KeepsMobile);
	CPPUNIT_TEST(ApuName_ParseAmd_KeepsComputeCores);
	CPPUNIT_TEST(LongBrandString_ParseAmd_StaysTerminated);
	CPPUNIT_TEST_SUITE_END();

public:
	void Ryzen16Core_ParseAmd_RemovesCoreCount()
	{
		// "6-core" used to match inside "16-Core" and leave the "1" behind
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Ryzen 9 7950X",
			parse_amd("AMD Ryzen 9 7950X 16-Core Processor")));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Ryzen 9 7950X3D",
			parse_amd("AMD Ryzen 9 7950X3D 16-Core Processor")));
	}

	void RyzenOtherCoreCounts_ParseAmd_RemovesCoreCount()
	{
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Ryzen 5 3600",
			parse_amd("AMD Ryzen 5 3600 6-Core Processor")));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Ryzen 7 7800X3D",
			parse_amd("AMD Ryzen 7 7800X3D 8-Core Processor")));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Ryzen 9 5900X",
			parse_amd("AMD Ryzen 9 5900X 12-Core Processor")));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Ryzen Threadripper 3970X",
			parse_amd("AMD Ryzen Threadripper 3970X 32-Core Processor")));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("EPYC 9754",
			parse_amd("AMD EPYC 9754 128-Core Processor")));
	}

	void ThreadripperPluralCores_ParseAmd_RemovesCoreCount()
	{
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Ryzen Threadripper PRO 7995WX",
			parse_amd("AMD Ryzen Threadripper PRO 7995WX 96-Cores")));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Ryzen Threadripper PRO 7995WX",
			parse_amd("AMD Ryzen Threadripper PRO 7995WX 96-Core Processor")));
	}

	void CoreCountWithSpace_ParseAmd_RemovesCoreCount()
	{
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Ryzen 5 3600",
			parse_amd("AMD Ryzen 5 3600 6 Core Processor")));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("EPYC 9754",
			parse_amd("AMD EPYC 9754 128 Core Processor")));
	}

	void LegacyNames_ParseAmd_KeepsPreviousResults()
	{
		CPPUNIT_ASSERT_EQUAL(0, strcmp("FX™ 8350",
			parse_amd("AMD FX(tm)-8350 Eight-Core Processor")));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Phenom™ II X6 1090T",
			parse_amd("AMD Phenom(tm) II X6 1090T Processor")));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Athlon™ 64 X2 4200+",
			parse_amd("AMD Athlon(tm) 64 X2 Dual Core Processor 4200+")));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Opteron™ 275 HE",
			parse_amd("Dual Core AMD Opteron(tm) Processor 275 HE")));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Phenom™ 9750",
			parse_amd("AMD Phenom(tm) 9750 Quad-Core Processor")));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Turion™ X2 RM 70",
			parse_amd("AMD Turion(tm) X2 Dual-Core Mobile RM-70")));
	}

	void WithGraphics_ParseAmd_CutsRemainder()
	{
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Ryzen 5 5600G",
			parse_amd("AMD Ryzen 5 5600G with Radeon Graphics")));
		// Newer mobile Ryzen and APU strings use "w/" instead of "with".
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Ryzen 7 7840U",
			parse_amd("AMD Ryzen 7 7840U w/ Radeon 780M Graphics")));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Ryzen AI 9 HX 370",
			parse_amd("AMD Ryzen AI 9 HX 370 w/ Radeon 890M")));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Ryzen Z1 Extreme",
			parse_amd("AMD Ryzen Z1 Extreme w/ Radeon Graphics")));
	}

	void InitialMobile_ParseAmd_KeepsMobile()
	{
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Mobile Sempron™ 3400+",
			parse_amd("Mobile AMD Sempron(tm) Processor 3400+")));
	}

	void ApuName_ParseAmd_KeepsComputeCores()
	{
		CPPUNIT_ASSERT_EQUAL(0,
			strcmp("A10 7850K Radeon R7, 12 Compute Cores 4C+8G",
				parse_amd("AMD A10-7850K Radeon R7, 12 Compute Cores 4C+8G")));
	}

	void LongBrandString_ParseAmd_StaysTerminated()
	{
		// These inputs fill the 49-byte result buffer (a CPUID brand string
		// is at most 48 characters), where replacing "(R)"/"(TM)" used to
		// write past its end.
		static const char* const kNames[] = {
			"ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ(R)",
			"ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ(R)",
			"ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ(TM)",
			"ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ",
		};
		for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); i++) {
			const char* result = parse_amd(kNames[i]);
			CPPUNIT_ASSERT(strlen(result) <= 48);
		}
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(AmdCpuTypeTests, getTestSuiteName());
#endif


//! The MIDR decoding is plain data handling, so it is tested on every arch.
class Arm64CpuTypeTests : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(Arm64CpuTypeTests);
	CPPUNIT_TEST(KnownPart_ModelString_ReturnsCoreName);
	CPPUNIT_TEST(UnknownPartOfKnownVendor_ModelString_ReturnsHexPart);
	CPPUNIT_TEST(UnknownImplementer_ModelString_ReturnsHexImplementerAndPart);
	CPPUNIT_TEST(NewVendors_VendorString_ReturnsNames);
	CPPUNIT_TEST(NoFeatures_IsaLevel_ReturnsV80);
	CPPUNIT_TEST(CortexA72Registers_IsaLevel_ReturnsV80);
	CPPUNIT_TEST(LseRdmDpb_IsaLevel_ReturnsV82);
	CPPUNIT_TEST(V84WithoutBti_IsaLevel_StopsAtV84);
	CPPUNIT_TEST(LaterLevelWithGap_IsaLevel_StopsAtGap);
	CPPUNIT_TEST(V85WithSve2_IsaLevel_ReturnsV90);
	CPPUNIT_TEST(Levels_IsaString_FormatsArmName);
	CPPUNIT_TEST_SUITE_END();

public:
	void KnownPart_ModelString_ReturnsCoreName()
	{
		// Raspberry Pi 4: Cortex-A72 r0p3
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Cortex-A72", get_cpu_model_string(
			B_CPU_ARM_64, B_CPU_VENDOR_ARM, 0x410fd083)));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("M1 Max Firestorm", get_cpu_model_string(
			B_CPU_ARM_64, B_CPU_VENDOR_APPLE, 0x611f0290)));
	}

	void UnknownPartOfKnownVendor_ModelString_ReturnsHexPart()
	{
		CPPUNIT_ASSERT_EQUAL(0, strcmp("part 0x000", get_cpu_model_string(
			B_CPU_ARM_64, B_CPU_VENDOR_APPLE, 0x61000000)));
	}

	void UnknownImplementer_ModelString_ReturnsHexImplementerAndPart()
	{
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Implementer 0x4e part 0x004",
			get_cpu_model_string(B_CPU_ARM_64, B_CPU_VENDOR_UNKNOWN,
				0x4e0f0040)));
	}

	void NewVendors_VendorString_ReturnsNames()
	{
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Fujitsu",
			get_cpu_vendor_string(B_CPU_VENDOR_FUJITSU)));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Arm",
			get_cpu_vendor_string(B_CPU_VENDOR_ARM)));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Apple",
			get_cpu_vendor_string(B_CPU_VENDOR_APPLE)));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("Qualcomm",
			get_cpu_vendor_string(B_CPU_VENDOR_QUALCOMM)));
	}

	void NoFeatures_IsaLevel_ReturnsV80()
	{
		arm64_id_regs regs = {};
		CPPUNIT_ASSERT_EQUAL((uint32)0x0800, arm64_isa_level(&regs));
	}

	void CortexA72Registers_IsaLevel_ReturnsV80()
	{
		// Raspberry Pi 4: AES+PMULL, SHA1, SHA2, CRC32 only
		arm64_id_regs regs = {};
		regs.isar0 = 0x11120;
		regs.pfr0 = 0x11112222;
		CPPUNIT_ASSERT_EQUAL((uint32)0x0800, arm64_isa_level(&regs));
	}

	void LseRdmDpb_IsaLevel_ReturnsV82()
	{
		arm64_id_regs regs = {};
		regs.isar0 = 0x10200000;	// RDM 1, Atomic 2
		regs.isar1 = 0x1;			// DPB 1
		CPPUNIT_ASSERT_EQUAL((uint32)0x0802, arm64_isa_level(&regs));
	}

	void V84WithoutBti_IsaLevel_StopsAtV84()
	{
		arm64_id_regs regs = _V85();
		regs.pfr1 = 0;	// no FEAT_BTI
		CPPUNIT_ASSERT_EQUAL((uint32)0x0804, arm64_isa_level(&regs));
	}

	void LaterLevelWithGap_IsaLevel_StopsAtGap()
	{
		// 8.6 features without FEAT_JSCVT (8.3) must not count
		arm64_id_regs regs = _V85();
		regs.isar1 &= ~(0xfull << 12);
		regs.isar1 |= (1ull << 44) | (1ull << 52);
		CPPUNIT_ASSERT_EQUAL((uint32)0x0802, arm64_isa_level(&regs));
	}

	void V85WithSve2_IsaLevel_ReturnsV90()
	{
		arm64_id_regs regs = _V85();
		CPPUNIT_ASSERT_EQUAL((uint32)0x0805, arm64_isa_level(&regs));
		regs.pfr0 |= 1ull << 32;	// SVE
		regs.zfr0 = 1;				// SVE2
		CPPUNIT_ASSERT_EQUAL((uint32)0x0900, arm64_isa_level(&regs));
	}

	void Levels_IsaString_FormatsArmName()
	{
		CPPUNIT_ASSERT_EQUAL(0, strcmp("ARMv8.4-A",
			get_cpu_isa_string(B_CPU_ARM_64, 0x0804)));
		CPPUNIT_ASSERT_EQUAL(0, strcmp("ARMv9.0-A",
			get_cpu_isa_string(B_CPU_ARM_64, 0x0900)));
		CPPUNIT_ASSERT(get_cpu_isa_string(B_CPU_ARM_64, 0) == NULL);
		CPPUNIT_ASSERT(get_cpu_isa_string(B_CPU_x86_64, 0x0804) == NULL);
	}

private:
	//! Every feature of levels 8.1 to 8.5, nothing beyond.
	static arm64_id_regs _V85()
	{
		arm64_id_regs regs = {};
		// TS 2, DP 1, RDM 1, Atomic 2
		regs.isar0 = (2ull << 52) | (1ull << 44) | (1ull << 28) | (2ull << 20);
		// SB, FRINTTS, LRCPC 2, FCMA, JSCVT, API, DPB 2
		regs.isar1 = (1ull << 36) | (1ull << 32) | (2ull << 20) | (1ull << 16)
			| (1ull << 12) | (1ull << 8) | 2;
		regs.mmfr2 = 1ull << 32;	// AT (LSE2)
		regs.pfr0 = 1ull << 48;		// DIT
		regs.pfr1 = 1;				// BT
		return regs;
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(Arm64CpuTypeTests, getTestSuiteName());

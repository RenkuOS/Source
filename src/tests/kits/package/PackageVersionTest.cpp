/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <package/PackageVersion.h>

#include <stdio.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


using BPackageKit::BPackageVersion;


static int
Sign(int value)
{
	return value < 0 ? -1 : value > 0 ? 1 : 0;
}


class PackageVersionTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(PackageVersionTest);
	CPPUNIT_TEST(TestRevisionCompare);
	CPPUNIT_TEST(TestRevisionParse);
	CPPUNIT_TEST(TestInvalidRevision);
	CPPUNIT_TEST_SUITE_END();

public:
	void TestRevisionCompare()
	{
		// Revisions above INT_MAX must not wrap around.
		BPackageVersion small("1", "", "", "", 1);
		BPackageVersion big("1", "", "", "", 3000000000u);
		BPackageVersion max("1", "", "", "", 0xffffffffu);
		CPPUNIT_ASSERT_EQUAL(-1, Sign(small.Compare(big)));
		CPPUNIT_ASSERT_EQUAL(1, Sign(big.Compare(small)));
		CPPUNIT_ASSERT_EQUAL(-1, Sign(big.Compare(max)));
		CPPUNIT_ASSERT_EQUAL(1, Sign(max.Compare(small)));
		CPPUNIT_ASSERT_EQUAL(0, big.Compare(big));
	}

	void TestRevisionParse()
	{
		_CheckRevision("1.2-1", 1);
		_CheckRevision("1.2-010", 10);
			// decimal, not octal
		_CheckRevision("1.2-4294967295", 4294967295u);
	}

	void TestInvalidRevision()
	{
		const char* invalid[] = {
			"1.2-0x1f",
			"1.2-",
			"1.2-+1",
			"1.2-4294967296",
		};
		for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
			BPackageVersion version;
			char message[128];
			snprintf(message, sizeof(message), "\"%s\" should be rejected",
				invalid[i]);
			CppUnit::Asserter::failIf(version.SetTo(invalid[i], true) == B_OK,
				message);
		}
	}

private:
	void _CheckRevision(const char* string, uint32 expected)
	{
		BPackageVersion version;
		CPPUNIT_ASSERT_EQUAL(B_OK, version.SetTo(string, false));
		CPPUNIT_ASSERT_EQUAL(expected, version.Revision());
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(PackageVersionTest, getTestSuiteName());

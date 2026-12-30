/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <string.h>

#include <driver_settings.h>
#include <String.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


/*!	Tests libroot's driver settings parser through its public functions.

	The parser used to step over the terminating NUL when a comment ended the
	text, then read whatever followed in memory, which usually showed up as
	an extra parameter. To catch any read past the text, run the tests with
	the guarded heap, which puts a protected page right after each
	allocation:
		LD_PRELOAD=libroot_debug.so MALLOC_DEBUG=ga1 UnitTester \
			DriverSettingsParserTest
*/
class DriverSettingsParserTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(DriverSettingsParserTest);
	CPPUNIT_TEST(TrailingComment_Parse_ReturnsParameters);
	CPPUNIT_TEST(OnlyComment_Parse_ReturnsNoParameters);
	CPPUNIT_TEST(TrailingCommentAfterBlock_Parse_ReturnsParameters);
	CPPUNIT_TEST(UnbalancedBlock_Parse_Fails);
	CPPUNIT_TEST_SUITE_END();

public:
	void TrailingComment_Parse_ReturnsParameters()
	{
		// Several lengths, so that the text ends at different places of
		// its allocation.
		for (int32 length = 0; length < 64; length++) {
			BString text("key value\n#");
			text.Append('c', length);

			void* handle = parse_driver_settings_string(text.String());
			CPPUNIT_ASSERT(handle != NULL);
			const driver_settings* settings = get_driver_settings(handle);
			CPPUNIT_ASSERT_EQUAL(1, settings->parameter_count);
			CPPUNIT_ASSERT(strcmp(settings->parameters[0].name, "key") == 0);
			CPPUNIT_ASSERT_EQUAL(1, settings->parameters[0].value_count);
			CPPUNIT_ASSERT(
				strcmp(settings->parameters[0].values[0], "value") == 0);
			unload_driver_settings(handle);
		}
	}

	void OnlyComment_Parse_ReturnsNoParameters()
	{
		void* handle = parse_driver_settings_string("# nothing else");
		CPPUNIT_ASSERT(handle != NULL);
		CPPUNIT_ASSERT_EQUAL(0, get_driver_settings(handle)->parameter_count);
		unload_driver_settings(handle);
	}

	void TrailingCommentAfterBlock_Parse_ReturnsParameters()
	{
		void* handle = parse_driver_settings_string("a {\n\tb c\n}\n#end");
		CPPUNIT_ASSERT(handle != NULL);
		const driver_settings* settings = get_driver_settings(handle);
		CPPUNIT_ASSERT_EQUAL(1, settings->parameter_count);
		CPPUNIT_ASSERT_EQUAL(1, settings->parameters[0].parameter_count);
		CPPUNIT_ASSERT(
			strcmp(settings->parameters[0].parameters[0].name, "b") == 0);
		unload_driver_settings(handle);
	}

	void UnbalancedBlock_Parse_Fails()
	{
		// A comment inside an open block must not let the parser run on.
		CPPUNIT_ASSERT(
			parse_driver_settings_string("a {\n\tb c\n#end") == NULL);
		CPPUNIT_ASSERT(parse_driver_settings_string("a b c\n}") == NULL);
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(DriverSettingsParserTest,
	getTestSuiteName());

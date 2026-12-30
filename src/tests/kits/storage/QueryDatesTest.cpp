/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <OS.h>
#include <Query.h>
#include <String.h>
#include <Volume.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


static const char* const kTestDir = "/boot/home/query-dates-test";
static const char* const kRemoveTestDir = "rm -rf /boot/home/query-dates-test";


/*!	Tests how BQuery::Fetch() replaces %date% strings in a predicate.

	QueryTest covers much more, but it is disabled; these tests need no
	BApplication.
*/
class QueryDatesTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(QueryDatesTest);
	CPPUNIT_TEST(UnmatchedPercent_Fetch_Returns);
	CPPUNIT_TEST(EscapedQuote_Fetch_KeepsDateInString);
	CPPUNIT_TEST_SUITE_END();

public:
	void setUp()
	{
		system(kRemoveTestDir);
		CPPUNIT_ASSERT_EQUAL(B_OK, create_directory(kTestDir, 0755));
	}

	void tearDown()
	{
		system(kRemoveTestDir);
	}

	void UnmatchedPercent_Fetch_Returns()
	{
		// Fetch() used to loop forever on a '%' without a closing one.
		CPPUNIT_ASSERT_EQUAL(B_OK, _FetchWithTimeout("size>=0%"));
		CPPUNIT_ASSERT_EQUAL(B_OK, _FetchWithTimeout("name==\"a\\\"%b\""));
	}

	void EscapedQuote_Fetch_KeepsDateInString()
	{
		// An escaped quote doesn't end the string, so "%now%" in it is part
		// of the name, not a date.
		const char* name = "query-dates\"%now%";
		BDirectory dir(kTestDir);
		BFile file;
		CPPUNIT_ASSERT_EQUAL(B_OK, dir.CreateFile(name, &file));

		BVolume volume;
		CPPUNIT_ASSERT_EQUAL(B_OK, dir.GetVolume(&volume));
		BQuery query;
		CPPUNIT_ASSERT_EQUAL(B_OK, query.SetVolume(&volume));
		CPPUNIT_ASSERT_EQUAL(B_OK,
			query.SetPredicate("name==\"query-dates\\\"%now%\""));
		CPPUNIT_ASSERT_EQUAL(B_OK, query.Fetch());

		entry_ref ref;
		CPPUNIT_ASSERT_EQUAL(B_OK, query.GetNextRef(&ref));
		CPPUNIT_ASSERT(strcmp(ref.name, name) == 0);
	}

private:
	static status_t _FetchWithTimeout(const char* predicate)
	{
		thread_id thread = spawn_thread(_FetchThread, "fetch",
			B_NORMAL_PRIORITY, (void*)predicate);
		if (thread < 0)
			return thread;
		resume_thread(thread);

		status_t result = B_ERROR;
		status_t error = wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT,
			5000000, &result);
		if (error == B_TIMED_OUT) {
			kill_thread(thread);
			return B_TIMED_OUT;
		}
		return error == B_OK ? result : error;
	}

	static status_t _FetchThread(void* predicate)
	{
		BVolume volume;
		status_t error = BDirectory(kTestDir).GetVolume(&volume);
		BQuery query;
		if (error == B_OK)
			error = query.SetVolume(&volume);
		if (error == B_OK)
			error = query.SetPredicate((const char*)predicate);
		if (error == B_OK)
			error = query.Fetch();
		return error;
	}

};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(QueryDatesTest, getTestSuiteName());

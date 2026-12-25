/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Directory.h>
#include <File.h>
#include <Message.h>
#include <String.h>
#include <TypeConstants.h>

#include <mime/DatabaseLocation.h>
#include <mime/InstalledTypes.h>
#include <mime/database_support.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


using namespace BPrivate::Storage::Mime;


/*!	Tests the registrar side of the MIME database (libstorage_kit_mime.a)
	against a database in a temporary folder, so the system database and the
	running registrar are not touched.
*/
class MimeDatabaseTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(MimeDatabaseTest);
	CPPUNIT_TEST(LongTypeAttribute_InstalledTypes_ReturnsType);
	CPPUNIT_TEST_SUITE_END();

public:
	void setUp()
	{
		fRoot.SetToFormat("/tmp/mime-database-test-%d", (int)getpid());
		_RemoveRoot();
		CPPUNIT_ASSERT_EQUAL(B_OK, create_directory(fRoot.String(), 0755));
		fLocation = new DatabaseLocation;
		fLocation->AddDirectory(fRoot);
	}

	void tearDown()
	{
		delete fLocation;
		fLocation = NULL;
		_RemoveRoot();
	}

	void LongTypeAttribute_InstalledTypes_ReturnsType()
	{
		// The subtype comes from the META:TYPE attribute, which can have any
		// length. It was formatted into a B_PATH_NAME_LENGTH buffer on the
		// stack, so this crashed the registrar.
		BString longType("text/");
		longType.Append('x', 64 * 1024);
		_CreateType("text", "long", longType);

		InstalledTypes installedTypes(fLocation);
		BMessage types;
		CPPUNIT_ASSERT_EQUAL(B_OK, installedTypes.GetInstalledTypes(&types));
		CPPUNIT_ASSERT(_HasString(types, kTypesField, longType));

		BMessage subtypes;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			installedTypes.GetInstalledTypes("text", &subtypes));
		CPPUNIT_ASSERT(_HasString(subtypes, kTypesField, longType));
	}

private:
	void _RemoveRoot()
	{
		BString command("rm -rf ");
		command << fRoot;
		system(command.String());
	}

	//! Creates the entry \a super/\a sub in the database, typed \a type.
	void _CreateType(const char* super, const char* sub, const BString& type)
	{
		BString path(fRoot);
		path << '/' << super;
		CPPUNIT_ASSERT_EQUAL(B_OK, create_directory(path.String(), 0755));
		path << '/' << sub;

		BFile file(path.String(), B_CREATE_FILE | B_WRITE_ONLY);
		CPPUNIT_ASSERT_EQUAL(B_OK, file.InitCheck());
		ssize_t written = file.WriteAttr(kTypeAttr, B_STRING_TYPE, 0,
			type.String(), type.Length() + 1);
		CPPUNIT_ASSERT_EQUAL((ssize_t)type.Length() + 1, written);
	}

	bool _HasString(const BMessage& message, const char* field,
		const BString& string)
	{
		const char* value;
		for (int32 i = 0; message.FindString(field, i, &value) == B_OK; i++) {
			if (string == value)
				return true;
		}
		return false;
	}

private:
	BString				fRoot;
	DatabaseLocation*	fLocation;
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(MimeDatabaseTest, getTestSuiteName());

/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Directory.h>
#include <OS.h>
#include <File.h>
#include <Message.h>
#include <String.h>
#include <TypeConstants.h>

#include <MimeType.h>

#include <mime/Database.h>
#include <mime/DatabaseLocation.h>
#include <mime/AssociatedTypes.h>
#include <mime/InstalledTypes.h>
#include <mime/MimeSniffer.h>
#include <mime/SnifferRules.h>
#include <mime/SupportingApps.h>
#include <mime/TextSnifferAddon.h>
#include <mime/database_support.h>

#include "sniffer/Parser.h"
#include "sniffer/Rule.h"

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


using namespace BPrivate::Storage::Mime;


//! A MIME sniffer add-on stand-in that only remembers what it was given.
class RecordingSniffer : public MimeSniffer {
public:
	RecordingSniffer()
		:
		fLastLength(-1)
	{
	}

	virtual size_t MinimalBufferSize()
	{
		return 4096;
	}

	virtual float GuessMimeType(const char* fileName, BMimeType* type)
	{
		return -1;
	}

	virtual float GuessMimeType(BFile* file, const void* buffer, int32 length,
		BMimeType* type)
	{
		fLastLength = length;
		return -1;
	}

	int32 fLastLength;
};


//! Sends standard output to /dev/null while it exists.
class StdoutSilencer {
public:
	StdoutSilencer()
	{
		fflush(stdout);
		fSavedFD = dup(STDOUT_FILENO);
		int nullFD = open("/dev/null", O_WRONLY);
		if (nullFD >= 0) {
			dup2(nullFD, STDOUT_FILENO);
			close(nullFD);
		}
	}

	~StdoutSilencer()
	{
		fflush(stdout);
		if (fSavedFD >= 0) {
			dup2(fSavedFD, STDOUT_FILENO);
			close(fSavedFD);
		}
	}

private:
	int	fSavedFD;
};


/*!	Tests the registrar side of the MIME database (libstorage_kit_mime.a)
	against a database in a temporary folder, so the system database and the
	running registrar are not touched.
*/
class MimeDatabaseTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(MimeDatabaseTest);
	CPPUNIT_TEST(LongTypeAttribute_InstalledTypes_ReturnsType);
	CPPUNIT_TEST(MixedCase_InstalledTypes_AddsAndRemovesType);
	CPPUNIT_TEST(SetFileExtensions_GuessMimeType_UsesNewExtensions);
	CPPUNIT_TEST(Delete_GuessMimeType_ForgetsType);
	CPPUNIT_TEST(DeleteUserCopy_GuessMimeType_UsesSystemType);
	CPPUNIT_TEST(SetSnifferRule_GuessMimeType_ReadsEnough);
	CPPUNIT_TEST(FirstSniff_GuessMimeType_ReadsAddOnMinimum);
	CPPUNIT_TEST(RepeatedParse_Rule_DoesNotLeak);
	CPPUNIT_TEST(FailedParse_Parser_DoesNotLeak);
	CPPUNIT_TEST(ReplacedRule_SnifferRules_DoesNotLeak);
	CPPUNIT_TEST(TypesWithoutRule_SnifferRules_DoesNotLeak);
	CPPUNIT_TEST(UnknownExtensions_AssociatedTypes_DoesNotGrow);
	CPPUNIT_TEST(UnknownTypes_SupportingApps_DoesNotGrow);
	CPPUNIT_TEST(Utf8LastWord_TextSniffer_FindsSubtype);
	CPPUNIT_TEST(OnlySpaces_TextSniffer_ReturnsPlainText);
	CPPUNIT_TEST(BinaryAfter64KiB_TextSniffer_ReturnsText);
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

	void MixedCase_InstalledTypes_AddsAndRemovesType()
	{
		// The map of supertypes is built lowercase, and the subtypes keep
		// the case of their META:TYPE, but types added or removed later
		// were looked up with the case they were given.
		_CreateType("text", "plain", "text/plain");
		InstalledTypes installedTypes(fLocation);
		BMessage types;
		CPPUNIT_ASSERT_EQUAL(B_OK, installedTypes.GetInstalledTypes(&types));

		CPPUNIT_ASSERT_EQUAL(B_OK, installedTypes.AddType("text/X-Foo"));
		CPPUNIT_ASSERT_EQUAL(1, _CountTypes(installedTypes, "text/x-foo"));
		CPPUNIT_ASSERT_EQUAL(B_NAME_IN_USE,
			installedTypes.AddType("text/x-foo"));
		CPPUNIT_ASSERT_EQUAL(1, _CountTypes(installedTypes, "text/x-foo"));
		CPPUNIT_ASSERT_EQUAL(B_OK, installedTypes.RemoveType("text/x-foo"));
		CPPUNIT_ASSERT_EQUAL(0, _CountTypes(installedTypes, "text/x-foo"));

		CPPUNIT_ASSERT_EQUAL(B_OK, installedTypes.AddType("Text/Bar"));
		BMessage supertypes;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			installedTypes.GetInstalledSupertypes(&supertypes));
		CPPUNIT_ASSERT(!_HasString(supertypes, kSupertypesField, "Text"));
		BMessage subtypes;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			installedTypes.GetInstalledTypes("text", &subtypes));
		CPPUNIT_ASSERT(_HasString(subtypes, kTypesField, "text/Bar"));
		CPPUNIT_ASSERT_EQUAL(B_OK, installedTypes.RemoveType("text/bar"));
		CPPUNIT_ASSERT_EQUAL(0, _CountTypes(installedTypes, "text/bar"));
	}

	void SetFileExtensions_GuessMimeType_UsesNewExtensions()
	{
		// The extension table was built once and never updated.
		Database database(fLocation, NULL, NULL);
		const char* type = "application/X-Mime-Database-Test";
		CPPUNIT_ASSERT_EQUAL(B_OK, database.Install(type));
		CPPUNIT_ASSERT(!_GuessByName(database, "file.tst", type));

		BMessage extensions;
		extensions.AddString(kExtensionsField, ".TST");
		CPPUNIT_ASSERT_EQUAL(B_OK, database.SetFileExtensions(type,
			&extensions));
		CPPUNIT_ASSERT(_GuessByName(database, "file.tst", type));
		CPPUNIT_ASSERT(_GuessByName(database, "FILE.TST", type));

		extensions.MakeEmpty();
		extensions.AddString(kExtensionsField, "other");
		CPPUNIT_ASSERT_EQUAL(B_OK, database.SetFileExtensions(type,
			&extensions));
		CPPUNIT_ASSERT(!_GuessByName(database, "file.tst", type));
		CPPUNIT_ASSERT(_GuessByName(database, "file.other", type));

		CPPUNIT_ASSERT_EQUAL(B_OK, database.DeleteFileExtensions(type));
		CPPUNIT_ASSERT(!_GuessByName(database, "file.other", type));
	}

	void Delete_GuessMimeType_ForgetsType()
	{
		Database database(fLocation, NULL, NULL);
		const char* type = "application/x-mime-database-test";
		CPPUNIT_ASSERT_EQUAL(B_OK, database.Install(type));
		CPPUNIT_ASSERT_EQUAL(B_OK, database.SetSnifferRule(type,
			"1.0 ('MAGIC')"));
		BMessage extensions;
		extensions.AddString(kExtensionsField, "tst");
		CPPUNIT_ASSERT_EQUAL(B_OK, database.SetFileExtensions(type,
			&extensions));
		CPPUNIT_ASSERT(_GuessByData(database, "MAGIC", type));
		CPPUNIT_ASSERT(_GuessByName(database, "file.tst", type));

		CPPUNIT_ASSERT_EQUAL(B_OK, database.Delete(type));
		CPPUNIT_ASSERT(!_GuessByData(database, "MAGIC", type));
		CPPUNIT_ASSERT(!_GuessByName(database, "file.tst", type));
	}

	void DeleteUserCopy_GuessMimeType_UsesSystemType()
	{
		// A type in a read-only part of the database, of which the user
		// has a changed copy. Deleting the type removes the user's copy
		// only: the caches must then show the system type again.
		BString userDirectory(fRoot);
		userDirectory << "/user";
		BString systemDirectory(fRoot);
		systemDirectory << "/system";
		CPPUNIT_ASSERT_EQUAL(B_OK,
			create_directory(systemDirectory.String(), 0755));
		const char* type = "text/x-mime-database-test";
		_CreateType("system/text", "x-mime-database-test", type);
		BString systemTypePath(systemDirectory);
		systemTypePath << "/text/x-mime-database-test";
		BNode node(systemTypePath.String());
		const char* rule = "1.0 ('SYSTEM')";
		CPPUNIT_ASSERT_EQUAL((ssize_t)strlen(rule) + 1,
			node.WriteAttr(kSnifferRuleAttr, B_STRING_TYPE, 0, rule,
				strlen(rule) + 1));

		DatabaseLocation location;
		location.AddDirectory(userDirectory);
		location.AddDirectory(systemDirectory);
		Database database(&location, NULL, NULL);
		CPPUNIT_ASSERT(_GuessByData(database, "SYSTEM", type));

		CPPUNIT_ASSERT_EQUAL(B_OK, database.SetSnifferRule(type,
			"1.0 ('USER')"));
		CPPUNIT_ASSERT(_GuessByData(database, "USER", type));
		CPPUNIT_ASSERT(!_GuessByData(database, "SYSTEM", type));

		CPPUNIT_ASSERT_EQUAL(B_OK, database.Delete(type));
		CPPUNIT_ASSERT(location.IsInstalled(type));
		CPPUNIT_ASSERT(_GuessByData(database, "SYSTEM", type));
		CPPUNIT_ASSERT(!_GuessByData(database, "USER", type));

		BMessage types;
		CPPUNIT_ASSERT_EQUAL(B_OK, database.GetInstalledTypes(&types));
		CPPUNIT_ASSERT(_HasString(types, kTypesField, type));
	}

	void SetSnifferRule_GuessMimeType_ReadsEnough()
	{
		// A rule added after the rule list was built didn't raise the
		// number of bytes read from a file.
		Database database(fLocation, NULL, NULL);
		const char* type = "application/x-mime-database-test";
		CPPUNIT_ASSERT_EQUAL(B_OK, database.Install(type));
		CPPUNIT_ASSERT(!_GuessByData(database, "LATE", type));
			// builds the rule list
		CPPUNIT_ASSERT_EQUAL(B_OK, database.SetSnifferRule(type,
			"1.0 [0:2000] ('LATE')"));

		BString data;
		data.Append(' ', 1500);
		data << "LATE";
		entry_ref ref = _CreateFile("late", data);
		BString result;
		CPPUNIT_ASSERT_EQUAL(B_OK, database.GuessMimeType(&ref, &result));
		CPPUNIT_ASSERT_EQUAL(BString(type), result);
	}

	void FirstSniff_GuessMimeType_ReadsAddOnMinimum()
	{
		// The minimum buffer size of the sniffer add-ons was only taken
		// into account from the second sniff on.
		RecordingSniffer sniffer;
		Database database(fLocation, &sniffer, NULL);

		BString data;
		data.Append('x', 8192);
		entry_ref ref = _CreateFile("data", data);
		BString result;
		CPPUNIT_ASSERT_EQUAL(B_OK, database.GuessMimeType(&ref, &result));
		CPPUNIT_ASSERT_EQUAL((int64)sniffer.MinimalBufferSize(),
			(int64)sniffer.fLastLength);
	}

	void RepeatedParse_Rule_DoesNotLeak()
	{
		// Rule::Unset() deleted the list of expressions, but not the
		// expressions.
		BPrivate::Storage::Sniffer::Rule rule;
		const char* ruleString = "1.0 ('abc' | 'def') [0:8] ('ghi')"
			" ([0] 'jkl' | [4] 'mno')";
		for (int32 i = 0; i < 1000; i++)
			_ParseRule(&rule, ruleString, B_OK);

		size_t before = _MemoryInUse();
		for (int32 i = 0; i < 50000; i++)
			_ParseRule(&rule, ruleString, B_OK);
		_AssertNoGrowth(before);
	}

	void FailedParse_Parser_DoesNotLeak()
	{
		// When a later expression didn't parse, the expressions before it
		// were not deleted.
		const char* ruleString = "1.0 ('abc' | 'def') [0:8] ('ghi')"
			" ('jkl' & 'mn')";
		for (int32 i = 0; i < 1000; i++) {
			BPrivate::Storage::Sniffer::Rule rule;
			_ParseRule(&rule, ruleString, B_BAD_MIME_SNIFFER_RULE);
		}

		size_t before = _MemoryInUse();
		for (int32 i = 0; i < 50000; i++) {
			BPrivate::Storage::Sniffer::Rule rule;
			_ParseRule(&rule, ruleString, B_BAD_MIME_SNIFFER_RULE);
		}
		_AssertNoGrowth(before);
	}

	void ReplacedRule_SnifferRules_DoesNotLeak()
	{
		// Replacing or removing a rule, or failing to parse a new one,
		// didn't delete the parsed rule.
		SnifferRules rules(fLocation, NULL);
		BString type;
		const char* data = "xyz";
		CPPUNIT_ASSERT(rules.GuessMimeType(data, strlen(data), &type)
			!= B_OK);
			// builds the rule list

		// SnifferRules prints each parse error
		StdoutSilencer silencer;
		for (int32 i = 0; i < 1000; i++)
			_ChangeRule(rules);

		size_t before = _MemoryInUse();
		for (int32 i = 0; i < 20000; i++)
			_ChangeRule(rules);
		_AssertNoGrowth(before);
	}

	void TypesWithoutRule_SnifferRules_DoesNotLeak()
	{
		// Building the rule list leaked a rule for each type without one.
		for (int32 i = 0; i < 500; i++) {
			BString name;
			name.SetToFormat("x-type-%" B_PRId32, i);
			BString type("text/");
			type << name;
			_CreateType("text", name, type);
		}

		for (int32 i = 0; i < 2; i++)
			_BuildRuleList();

		size_t before = _MemoryInUse();
		for (int32 i = 0; i < 400; i++)
			_BuildRuleList();
		_AssertNoGrowth(before);
	}

	void UnknownExtensions_AssociatedTypes_DoesNotGrow()
	{
		// Looking up an extension added it to the table.
		AssociatedTypes associatedTypes(fLocation, NULL);
		BString result;
		BMessage types;
		CPPUNIT_ASSERT(associatedTypes.GuessMimeType("file.x", &result)
			!= B_OK);

		size_t before = _MemoryInUse();
		for (int32 i = 0; i < 50000; i++) {
			BString name;
			name.SetToFormat("file.unknown-extension-%" B_PRId32, i);
			CPPUNIT_ASSERT(associatedTypes.GuessMimeType(name, &result)
				!= B_OK);
			CPPUNIT_ASSERT_EQUAL(B_OK, associatedTypes.GetAssociatedTypes(
				name.String() + 5, &types));
			CPPUNIT_ASSERT(types.IsEmpty());
		}
		_AssertNoGrowth(before);
	}

	void UnknownTypes_SupportingApps_DoesNotGrow()
	{
		// Looking up a type added it to the table.
		SupportingApps supportingApps(fLocation);
		BMessage apps;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			supportingApps.GetSupportingApps("text/plain", &apps));

		size_t before = _MemoryInUse();
		for (int32 i = 0; i < 50000; i++) {
			BString type;
			type.SetToFormat("application/x-unknown-type-%" B_PRId32, i);
			CPPUNIT_ASSERT_EQUAL(B_OK,
				supportingApps.GetSupportingApps(type, &apps));
		}
		_AssertNoGrowth(before);
	}

	void Utf8LastWord_TextSniffer_FindsSubtype()
	{
		// The words were looked for up to the length of the data in
		// bytes, not in characters, so the last word of UTF-8 text ran
		// into unused memory.
		_CreateType("text", "x-c", "text/x-c");

		TextSnifferAddon sniffer(fLocation);
		BMimeType type;
		const char* text = "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9 #include";
		CPPUNIT_ASSERT(sniffer.GuessMimeType(NULL, text, strlen(text), &type)
			>= 0);
		CPPUNIT_ASSERT_EQUAL(BString("text/x-c"), BString(type.Type()));

		text = "#include";
		CPPUNIT_ASSERT(sniffer.GuessMimeType(NULL, text, strlen(text), &type)
			>= 0);
		CPPUNIT_ASSERT_EQUAL(BString("text/x-c"), BString(type.Type()));
	}

	void OnlySpaces_TextSniffer_ReturnsPlainText()
	{
		// The troff check skips spaces after a leading '.'; it relies on
		// the converted text being terminated.
		TextSnifferAddon sniffer(fLocation);
		BMimeType type;
		const char* text = ".   \n\n \t ";
		CPPUNIT_ASSERT(sniffer.GuessMimeType(NULL, text, strlen(text), &type)
			>= 0);
		CPPUNIT_ASSERT_EQUAL(BString("text/plain"), BString(type.Type()));
	}

	void BinaryAfter64KiB_TextSniffer_ReturnsText()
	{
		// Only the first 64 KiB are looked at, as when sniffing a file. The
		// whole buffer used to be converted, at about nine times its size.
		const size_t textSize = 64 * 1024;
		const size_t size = 4 * textSize;
		char* buffer = (char*)malloc(size);
		CPPUNIT_ASSERT(buffer != NULL);
		for (size_t i = 0; i < textSize; i++)
			buffer[i] = i % 8 == 7 ? ' ' : 'a';
		memset(buffer + textSize, 0, size - textSize);

		TextSnifferAddon sniffer(fLocation);
		BMimeType type;
		float priority = sniffer.GuessMimeType(NULL, buffer, size, &type);
		free(buffer);
		CPPUNIT_ASSERT(priority >= 0);
		CPPUNIT_ASSERT_EQUAL(BString("text/plain"), BString(type.Type()));
	}

private:
	//! Counts the installed types that are \a type, ignoring case.
	int32 _CountTypes(InstalledTypes& installedTypes, const char* type)
	{
		BMessage types;
		CPPUNIT_ASSERT_EQUAL(B_OK, installedTypes.GetInstalledTypes(&types));
		int32 count = 0;
		const char* value;
		for (int32 i = 0; types.FindString(kTypesField, i, &value) == B_OK;
				i++) {
			if (strcasecmp(value, type) == 0)
				count++;
		}
		return count;
	}

	bool _GuessByName(Database& database, const char* name, const char* type)
	{
		BString result;
		return database.GuessMimeType(name, &result) == B_OK
			&& result.ICompare(type) == 0;
	}

	bool _GuessByData(Database& database, const char* data, const char* type)
	{
		BString result;
		return database.GuessMimeType(data, strlen(data), &result) == B_OK
			&& result.ICompare(type) == 0;
	}

	entry_ref _CreateFile(const char* name, const BString& data)
	{
		// Plain files at the top of the database are not types
		BString path(fRoot);
		path << '/' << name;
		BFile file(path.String(), B_CREATE_FILE | B_ERASE_FILE | B_WRITE_ONLY);
		CPPUNIT_ASSERT_EQUAL(B_OK, file.InitCheck());
		CPPUNIT_ASSERT_EQUAL((ssize_t)data.Length(),
			file.Write(data.String(), data.Length()));
		entry_ref ref;
		CPPUNIT_ASSERT_EQUAL(B_OK, get_ref_for_path(path.String(), &ref));
		return ref;
	}

	void _ParseRule(BPrivate::Storage::Sniffer::Rule* rule,
		const char* ruleString, status_t expected)
	{
		BString error;
		CPPUNIT_ASSERT_EQUAL(expected,
			BPrivate::Storage::Sniffer::parse(ruleString, rule, &error));
	}

	void _ChangeRule(SnifferRules& rules)
	{
		const char* type = "application/x-mime-database-test";
		CPPUNIT_ASSERT_EQUAL(B_OK, rules.SetSnifferRule(type,
			"1.0 ('abc' | 'def') [0:8] ('ghi')"));
		CPPUNIT_ASSERT_EQUAL(B_OK, rules.SetSnifferRule(type,
			"0.5 ('abc' | 'def') [0:8] ('ghi')"));
		CPPUNIT_ASSERT(rules.SetSnifferRule(type, "0.5 ('abc' & 'de')")
			!= B_OK);
		CPPUNIT_ASSERT_EQUAL(B_OK, rules.DeleteSnifferRule(type));
	}

	void _BuildRuleList()
	{
		SnifferRules rules(fLocation, NULL);
		BString type;
		const char* data = "xyz";
		CPPUNIT_ASSERT(rules.GuessMimeType(data, strlen(data), &type)
			!= B_OK);
	}

	//! Returns the memory the team's areas use.
	size_t _MemoryInUse()
	{
		size_t total = 0;
		ssize_t cookie = 0;
		area_info info;
		while (get_next_area_info(B_CURRENT_TEAM, &cookie, &info) == B_OK)
			total += info.ram_size;
		return total;
	}

	void _AssertNoGrowth(size_t before)
	{
		size_t after = _MemoryInUse();
		size_t growth = after > before ? after - before : 0;
		if (growth >= 1024 * 1024) {
			BString message;
			message.SetToFormat("memory in use grew by %zu KiB",
				growth / 1024);
			CPPUNIT_FAIL(message.String());
		}
	}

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

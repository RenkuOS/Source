/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <Archivable.h>
#include <Message.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


// Archives without error.
class TPlain : public BArchivable {
public:
	status_t Archive(BMessage* into, bool deep = true) const
	{
		BArchiver archiver(into);
		status_t status = BArchivable::Archive(into, deep);
		return archiver.Finish(status);
	}
};


// Fails, and ends its BArchiver with the error.
class TFailing : public BArchivable {
public:
	status_t Archive(BMessage* into, bool deep = true) const
	{
		BArchiver archiver(into);
		return archiver.Finish(B_ERROR);
	}
};


// Archives another object first, then fails without telling its BArchiver.
class TFailingAfterChild : public BArchivable {
public:
	status_t Archive(BMessage* into, bool deep = true) const
	{
		BArchiver archiver(into);
		archiver.AddArchivable("child", const_cast<TPlain*>(&fChild));
		return B_ERROR;
	}

private:
	TPlain	fChild;
};


// Archives the given children, ignoring their errors.
class TParent : public BArchivable {
public:
	TParent(BArchivable* first, BArchivable* second)
		:
		fFirst(first),
		fSecond(second)
	{
	}

	status_t Archive(BMessage* into, bool deep = true) const
	{
		BArchiver archiver(into);
		status_t status = BArchivable::Archive(into, deep);
		if (status == B_OK) {
			archiver.AddArchivable("first", fFirst);
			if (fSecond != NULL)
				archiver.AddArchivable("second", fSecond);
		}
		return archiver.Finish(status);
	}

private:
	BArchivable*	fFirst;
	BArchivable*	fSecond;
};


class ArchiverTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(ArchiverTest);
	CPPUNIT_TEST(Archive_Children_Works);
	CPPUNIT_TEST(Archive_ChildFails_KeepsTopLevelArchive);
	CPPUNIT_TEST(Archive_ChildFailsAfterArchiving_Fails);
	CPPUNIT_TEST_SUITE_END();

public:
	void Archive_Children_Works()
	{
		TPlain first, second;
		TParent parent(&first, &second);
		BMessage archive;
		CPPUNIT_ASSERT_EQUAL(B_OK, parent.Archive(&archive));
		int32 token;
		CPPUNIT_ASSERT_EQUAL(B_OK, archive.FindInt32("first", &token));
		CPPUNIT_ASSERT_EQUAL(1, token);
		CPPUNIT_ASSERT_EQUAL(B_OK, archive.FindInt32("second", &token));
		CPPUNIT_ASSERT_EQUAL(2, token);
	}

	void Archive_ChildFails_KeepsTopLevelArchive()
	{
		// The manager deleted the top-level archive (here on the heap, so
		// that a second delete can be seen) when archiving failed.
		TFailing failing;
		TParent parent(&failing, NULL);
		BMessage* archive = new BMessage('test');
		CPPUNIT_ASSERT(parent.Archive(archive) != B_OK);
		CPPUNIT_ASSERT_EQUAL((uint32)'test', archive->what);
		delete archive;
	}

	void Archive_ChildFailsAfterArchiving_Fails()
	{
		// The failing child's own child keeps token 2; "second" got token 2
		// too, token 1 stayed empty, and Finish() called AllArchived() on a
		// NULL object.
		TFailingAfterChild failing;
		TPlain second;
		TParent parent(&failing, &second);
		BMessage archive;
		CPPUNIT_ASSERT(parent.Archive(&archive) != B_OK);
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(ArchiverTest, getTestSuiteName());

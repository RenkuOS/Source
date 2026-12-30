/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <Archivable.h>
#include <Message.h>
#include <OS.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


// The managed archive fields, from ArchivingManagers.cpp.
static const char* kManagedField = "_managed_archive";
static const char* kArchivableField = "_managed_archivable";


// One link of a chain: each link unarchives the next one in its constructor.
class TChainLink : public BArchivable {
public:
	TChainLink(BMessage* archive)
		:
		BArchivable(BUnarchiver::PrepareArchive(archive)),
		fNext(NULL)
	{
		BUnarchiver unarchiver(archive);
		unarchiver.FindObject("next", fNext);
		sAlive++;
	}

	~TChainLink()
	{
		delete fNext;
		sAlive--;
	}

	int32 Length() const
	{
		int32 length = 0;
		for (const TChainLink* link = this; link != NULL; link = link->fNext)
			length++;
		return length;
	}

	static BArchivable* Instantiate(BMessage* archive);

	static int32 sAlive;

private:
	TChainLink* fNext;
};


int32 TChainLink::sAlive = 0;


// Not inline, so that find_instantiation_func() can find it.
BArchivable*
TChainLink::Instantiate(BMessage* archive)
{
	if (validate_instantiation(archive, "TChainLink"))
		return new TChainLink(archive);
	return NULL;
}


// A managed archive of a chain of the given length: the top-level object
// has token 0, and the link with token i refers to token i + 1.
static void
MakeChainArchive(BMessage& archive, int32 length)
{
	archive.MakeEmpty();
	archive.AddString("class", "TChainLink");
	archive.AddBool(kManagedField, true);
	if (length > 1)
		archive.AddInt32("next", 1);

	for (int32 token = 1; token < length; token++) {
		BMessage link;
		link.AddString("class", "TChainLink");
		if (token + 1 < length)
			link.AddInt32("next", token + 1);
		archive.AddMessage(kArchivableField, &link);
	}
}


struct UnarchiveJob {
	int32		length;
	status_t	result;
	int32		unarchivedLength;
};


static void
UnarchiveChain(UnarchiveJob* job)
{
	BMessage archive;
	MakeChainArchive(archive, job->length);

	BArchivable* object = NULL;
	job->result = BUnarchiver::InstantiateObject(&archive, object);
	TChainLink* chain = dynamic_cast<TChainLink*>(object);
	job->unarchivedLength = chain != NULL ? chain->Length() : 0;
	delete object;
}


static status_t
unarchive_thread(void* data)
{
	UnarchiveChain((UnarchiveJob*)data);
	return B_OK;
}


class UnarchiverTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(UnarchiverTest);
	CPPUNIT_TEST(InstantiateObject_ShortChain_ReturnsWholeChain);
	CPPUNIT_TEST(InstantiateObject_LongChainInThread_Fails);
	CPPUNIT_TEST(InstantiateObject_128DeepChainInThread_Works);
	CPPUNIT_TEST_SUITE_END();

public:
	void InstantiateObject_ShortChain_ReturnsWholeChain()
	{
		UnarchiveJob job = { 100, B_ERROR, 0 };
		UnarchiveChain(&job);
		CPPUNIT_ASSERT_EQUAL(B_OK, job.result);
		CPPUNIT_ASSERT_EQUAL(100, job.unarchivedLength);
		CPPUNIT_ASSERT_EQUAL(0, TChainLink::sAlive);
	}

	void InstantiateObject_LongChainInThread_Fails()
	{
		// Each link was instantiated one level deeper on the stack, until
		// it ran out. A window thread has the default stack size (256 kB).
		UnarchiveJob job = { 5000, B_OK, 0 };
		_RunInThread(job);
		CPPUNIT_ASSERT(job.result != B_OK);
		CPPUNIT_ASSERT_EQUAL(0, TChainLink::sAlive);
	}

	void InstantiateObject_128DeepChainInThread_Works()
	{
		// The top-level object plus 128 nested ones: the deepest allowed.
		UnarchiveJob job = { 129, B_ERROR, 0 };
		_RunInThread(job);
		CPPUNIT_ASSERT_EQUAL(B_OK, job.result);
		CPPUNIT_ASSERT_EQUAL(129, job.unarchivedLength);
		CPPUNIT_ASSERT_EQUAL(0, TChainLink::sAlive);

		job.length = 130;
		_RunInThread(job);
		CPPUNIT_ASSERT(job.result != B_OK);
		CPPUNIT_ASSERT_EQUAL(0, TChainLink::sAlive);
	}

private:
	void _RunInThread(UnarchiveJob& job)
	{
		thread_id thread = spawn_thread(unarchive_thread, "unarchive",
			B_NORMAL_PRIORITY, &job);
		CPPUNIT_ASSERT(thread >= 0);
		CPPUNIT_ASSERT_EQUAL(B_OK, resume_thread(thread));
		status_t exitValue;
		CPPUNIT_ASSERT_EQUAL(B_OK, wait_for_thread(thread, &exitValue));
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(UnarchiverTest, getTestSuiteName());

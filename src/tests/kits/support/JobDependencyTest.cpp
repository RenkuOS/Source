/*
 * Copyright 2026, RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <Job.h>
#include <JobQueue.h>

#include <new>
#include <string.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


using BSupportKit::BJob;
using BSupportKit::BPrivate::JobQueue;


namespace {


class TestJob : public BJob {
public:
	TestJob(const char* name, status_t result = B_OK)
		:
		BJob(name),
		fResult(result)
	{
	}

protected:
	virtual status_t Execute()
	{
		return fResult;
	}

private:
	status_t	fResult;
};


// A job built in memory full of garbage, as a heap block can be, so that a
// field the constructor leaves unset shows.
struct GarbageJob {
	GarbageJob(const char* name, status_t result = B_OK)
	{
		memset(fBuffer, 0x55, sizeof(fBuffer));
		job = new(fBuffer) TestJob(name, result);
	}

	~GarbageJob()
	{
		job->~TestJob();
	}

	TestJob*	job;
	char		fBuffer[sizeof(TestJob)] __attribute__((aligned(16)));
};


void
RunAll(JobQueue& queue)
{
	while (BJob* job = queue.Pop()) {
		job->Run();
		delete job;
	}
}


}	// namespace


// Most of these only show their fault when run under AddressSanitizer or
// another heap checker: a dangling job pointer is not always a crash.
class JobDependencyTest : public CppUnit::TestFixture {
public:
	CPPUNIT_TEST_SUITE(JobDependencyTest);
	CPPUNIT_TEST(FailedJob_DependantWithOtherDependency_NoDanglingPointer);
	CPPUNIT_TEST(FailedJob_NestedDependants_NoDanglingPointer);
	CPPUNIT_TEST(Delete_Dependant_UnlinksFromDependency);
	CPPUNIT_TEST(Delete_DependencyFirst_DependantDestructs);
	CPPUNIT_TEST(Delete_MiddleOfChain_EndsDestructInAnyOrder);
	CPPUNIT_TEST(Delete_DependencyOfQueuedJob_JobStaysBlocked);
	CPPUNIT_TEST(RemoveDependency_AfterDependencyDeleted_NullFails);
	CPPUNIT_TEST(Close_JobsWithDependencies_DeletesAll);
	CPPUNIT_TEST(Result_NotRun_NoInit);
	CPPUNIT_TEST(Result_DependantOfFailedJob_Canceled);
	CPPUNIT_TEST(CanceledJob_Dependants_Aborted);
	CPPUNIT_TEST_SUITE_END();

	void FailedJob_DependantWithOtherDependency_NoDanglingPointer();
	void FailedJob_NestedDependants_NoDanglingPointer();
	void Delete_Dependant_UnlinksFromDependency();
	void Delete_DependencyFirst_DependantDestructs();
	void Delete_MiddleOfChain_EndsDestructInAnyOrder();
	void Delete_DependencyOfQueuedJob_JobStaysBlocked();
	void RemoveDependency_AfterDependencyDeleted_NullFails();
	void Close_JobsWithDependencies_DeletesAll();
	void Result_NotRun_NoInit();
	void Result_DependantOfFailedJob_Canceled();
	void CanceledJob_Dependants_Aborted();
};


void
JobDependencyTest::FailedJob_DependantWithOtherDependency_NoDanglingPointer()
{
	// b is deleted by the queue when a fails, c must forget about b
	JobQueue queue;
	TestJob* a = new TestJob("a", B_ERROR);
	TestJob* b = new TestJob("b");
	TestJob* c = new TestJob("c");
	b->AddDependency(a);
	b->AddDependency(c);
	queue.AddJob(a);
	queue.AddJob(b);
	queue.AddJob(c);

	RunAll(queue);
	CPPUNIT_ASSERT_EQUAL((size_t)0, queue.CountJobs());
}


void
JobDependencyTest::FailedJob_NestedDependants_NoDanglingPointer()
{
	JobQueue queue;
	TestJob* a = new TestJob("a", B_ERROR);
	TestJob* d = new TestJob("d");
	TestJob* e = new TestJob("e");
	TestJob* f = new TestJob("f");
	d->AddDependency(a);
	e->AddDependency(d);
	e->AddDependency(f);
	queue.AddJob(a);
	queue.AddJob(d);
	queue.AddJob(e);
	queue.AddJob(f);

	RunAll(queue);
	CPPUNIT_ASSERT_EQUAL((size_t)0, queue.CountJobs());
}


void
JobDependencyTest::Delete_Dependant_UnlinksFromDependency()
{
	TestJob* a = new TestJob("a");
	TestJob* b = new TestJob("b");
	b->AddDependency(a);

	delete b;
	CPPUNIT_ASSERT(a->DependantJobAt(0) == NULL);
	delete a;
}


void
JobDependencyTest::Delete_DependencyFirst_DependantDestructs()
{
	TestJob* a = new TestJob("a");
	TestJob* b = new TestJob("b");
	b->AddDependency(a);

	delete a;
	CPPUNIT_ASSERT(!b->IsRunnable());
	delete b;
}


void
JobDependencyTest::Delete_MiddleOfChain_EndsDestructInAnyOrder()
{
	for (int order = 0; order < 2; order++) {
		TestJob* a = new TestJob("a");
		TestJob* b = new TestJob("b");
		TestJob* c = new TestJob("c");
		b->AddDependency(a);
		c->AddDependency(b);

		delete b;
		CPPUNIT_ASSERT(a->DependantJobAt(0) == NULL);
		if (order == 0) {
			delete a;
			delete c;
		} else {
			delete c;
			delete a;
		}
	}
}


void
JobDependencyTest::Delete_DependencyOfQueuedJob_JobStaysBlocked()
{
	// The queue sorts by dependency count, so that must not change
	JobQueue queue;
	TestJob* a = new TestJob("a");
	TestJob* b = new TestJob("b");
	TestJob* c = new TestJob("c");
	b->AddDependency(a);
	queue.AddJob(b);
	queue.AddJob(c);

	delete a;
	CPPUNIT_ASSERT_EQUAL(1, b->CountDependencies());
	CPPUNIT_ASSERT(!b->IsRunnable());

	BJob* job = queue.Pop();
	CPPUNIT_ASSERT(job == c);
	delete job;
}


void
JobDependencyTest::RemoveDependency_AfterDependencyDeleted_NullFails()
{
	TestJob* a = new TestJob("a");
	TestJob* b = new TestJob("b");
	b->AddDependency(a);

	delete a;
	CPPUNIT_ASSERT_EQUAL(B_ERROR, b->RemoveDependency(NULL));
	delete b;
}


void
JobDependencyTest::Close_JobsWithDependencies_DeletesAll()
{
	// Close() deletes jobs ordered by their dependency count, which can put
	// a dependency before its dependant
	JobQueue* queue = new JobQueue;
	TestJob* a = new TestJob("a");
	TestJob* b = new TestJob("b");
	TestJob* c = new TestJob("c");
	b->AddDependency(a);
	c->AddDependency(b);
	c->AddDependency(a);
	queue->AddJob(a);
	queue->AddJob(b);
	queue->AddJob(c);

	delete queue;
}


void
JobDependencyTest::Result_NotRun_NoInit()
{
	GarbageJob a("a");
	CPPUNIT_ASSERT_EQUAL((status_t)B_NO_INIT, a.job->Result());
}


void
JobDependencyTest::Result_DependantOfFailedJob_Canceled()
{
	// The queue aborts b without running it; pkgman prints its Result()
	GarbageJob a("a", B_ERROR);
	GarbageJob b("b");
	b.job->AddDependency(a.job);

	JobQueue queue(false);
	queue.AddJob(a.job);
	queue.AddJob(b.job);
	while (BJob* job = queue.Pop())
		job->Run();

	CPPUNIT_ASSERT_EQUAL((status_t)B_ERROR, a.job->Result());
	CPPUNIT_ASSERT_EQUAL(BSupportKit::B_JOB_STATE_ABORTED, b.job->State());
	CPPUNIT_ASSERT_EQUAL((status_t)B_CANCELED, b.job->Result());
}


void
JobDependencyTest::CanceledJob_Dependants_Aborted()
{
	// A job that cancels itself ends like a failed one: what depends on it
	// can never run, and must not stay in the queue
	TestJob a("a", B_CANCELED);
	TestJob b("b");
	TestJob c("c");
	b.AddDependency(&a);
	c.AddDependency(&b);

	JobQueue queue(false);
	queue.AddJob(&a);
	queue.AddJob(&b);
	queue.AddJob(&c);

	BJob* job = NULL;
	CPPUNIT_ASSERT_EQUAL((status_t)B_OK, queue.Pop(100000, true, &job));
	CPPUNIT_ASSERT(job == &a);
	CPPUNIT_ASSERT_EQUAL((status_t)B_CANCELED, job->Run());

	CPPUNIT_ASSERT_EQUAL((status_t)B_ENTRY_NOT_FOUND,
		queue.Pop(100000, true, &job));
	CPPUNIT_ASSERT_EQUAL((size_t)0, queue.CountJobs());
	CPPUNIT_ASSERT_EQUAL(BSupportKit::B_JOB_STATE_ABORTED, b.State());
	CPPUNIT_ASSERT_EQUAL(BSupportKit::B_JOB_STATE_ABORTED, c.State());
	CPPUNIT_ASSERT_EQUAL((status_t)B_CANCELED, c.Result());
}


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(JobDependencyTest, getTestSuiteName());

/*
 * Copyright 2026, RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <Job.h>
#include <JobQueue.h>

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
	CPPUNIT_TEST_SUITE_END();

	void FailedJob_DependantWithOtherDependency_NoDanglingPointer();
	void FailedJob_NestedDependants_NoDanglingPointer();
	void Delete_Dependant_UnlinksFromDependency();
	void Delete_DependencyFirst_DependantDestructs();
	void Delete_MiddleOfChain_EndsDestructInAnyOrder();
	void Delete_DependencyOfQueuedJob_JobStaysBlocked();
	void RemoveDependency_AfterDependencyDeleted_NullFails();
	void Close_JobsWithDependencies_DeletesAll();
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


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(JobDependencyTest, getTestSuiteName());

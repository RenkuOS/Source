/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <stdio.h>
#include <unistd.h>

#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <RemoveEngine.h>
#include <String.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include "FSTransaction.h"


class FSTransactionTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(FSTransactionTest);
	CPPUNIT_TEST(TestRollBack);
	CPPUNIT_TEST(TestUnregisterLast);
	CPPUNIT_TEST(TestUnregisterMiddle);
	CPPUNIT_TEST(TestUnfinished);
	CPPUNIT_TEST(TestRenumberModifiedOperation);
	CPPUNIT_TEST(TestMoveBack);
	CPPUNIT_TEST(TestMoveBackFails);
	CPPUNIT_TEST_SUITE_END();

public:
	void setUp()
	{
		fPath.SetToFormat("/tmp/fstransaction_test-%d", (int)getpid());
		CPPUNIT_ASSERT_EQUAL(B_OK, create_directory(fPath, 0755));
		CPPUNIT_ASSERT_EQUAL(B_OK, fDirectory.SetTo(fPath));
	}

	void tearDown()
	{
		fDirectory.Unset();
		BRemoveEngine().RemoveEntry(BRemoveEngine::Entry(fPath));
	}

	void TestRollBack()
	{
		FSTransaction transaction;
		_Create(transaction, "a", true);
		_Create(transaction, "b", true);

		transaction.RollBack();
		CPPUNIT_ASSERT(!_Exists("a"));
		CPPUNIT_ASSERT(!_Exists("b"));
	}

	void TestUnregisterLast()
	{
		FSTransaction transaction;
		_Create(transaction, "a", true);
		{
			FSTransaction::CreateOperation operation(&transaction,
				FSTransaction::Entry(fDirectory, "b"));
			CPPUNIT_ASSERT_EQUAL(B_OK, fDirectory.CreateDirectory("b", NULL));
			operation.Finished();
			operation.Unregister();
		}

		transaction.RollBack();
		CPPUNIT_ASSERT(!_Exists("a"));
		CPPUNIT_ASSERT(_Exists("b"));
	}

	void TestUnregisterMiddle()
	{
		FSTransaction transaction;
		_Create(transaction, "a", true);
		FSTransaction::CreateOperation operation(&transaction,
			FSTransaction::Entry(fDirectory, "b"));
		CPPUNIT_ASSERT_EQUAL(B_OK, fDirectory.CreateDirectory("b", NULL));
		operation.Finished();
		_Create(transaction, "c", true);
		operation.Unregister();

		transaction.RollBack();
		CPPUNIT_ASSERT(!_Exists("a"));
		CPPUNIT_ASSERT(_Exists("b"));
		CPPUNIT_ASSERT(!_Exists("c"));
	}

	void TestUnfinished()
	{
		// an operation that never finished is dropped by its destructor
		FSTransaction transaction;
		_Create(transaction, "a", true);
		_Create(transaction, "b", false);

		transaction.RollBack();
		CPPUNIT_ASSERT(!_Exists("a"));
		CPPUNIT_ASSERT(_Exists("b"));
	}

	void TestRenumberModifiedOperation()
	{
		// An operation whose roll back fails disables the operation it
		// modifies; that reference must follow when an earlier operation is
		// removed.
		FSTransaction transaction;
		int32 a = transaction.CreateEntry(
			FSTransaction::Entry(fDirectory, "a"));
		CPPUNIT_ASSERT_EQUAL(B_OK, fDirectory.CreateDirectory("a", NULL));
		int32 b = transaction.CreateEntry(
			FSTransaction::Entry(fDirectory, "b"));
		CPPUNIT_ASSERT_EQUAL(B_OK, fDirectory.CreateDirectory("b", NULL));
		// rolling this one back fails: its backup doesn't exist
		transaction.RemoveEntry(FSTransaction::Entry(fDirectory, "x"),
			FSTransaction::Entry(fDirectory, "missing"), b);

		transaction.RemoveOperationAt(a);

		transaction.RollBack();
		CPPUNIT_ASSERT(_Exists("a"));
		CPPUNIT_ASSERT(_Exists("b"));
		CPPUNIT_ASSERT(!_Exists("x"));
	}

	void TestMoveBack()
	{
		FSTransaction transaction;
		_MoveIntoState(transaction);

		transaction.RollBack();
		CPPUNIT_ASSERT(_Exists("packages/a.hpkg"));
		CPPUNIT_ASSERT(!_Exists("state"));
	}

	void TestMoveBackFails()
	{
		// As the package_daemon does with the packages to deactivate: when
		// one can't be moved back, the old state directory holding it stays.
		FSTransaction transaction;
		_MoveIntoState(transaction);
		// another file took the package's place meanwhile
		BFile file(&fDirectory, "packages/a.hpkg",
			B_CREATE_FILE | B_WRITE_ONLY);
		CPPUNIT_ASSERT_EQUAL((ssize_t)3, file.Write("new", 3));

		transaction.RollBack();
		CPPUNIT_ASSERT(_Exists("state/a.hpkg"));
		off_t size;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			BEntry(&fDirectory, "packages/a.hpkg").GetSize(&size));
		CPPUNIT_ASSERT_EQUAL((off_t)3, size);
	}

private:
	void _MoveIntoState(FSTransaction& transaction)
	{
		CPPUNIT_ASSERT_EQUAL(B_OK, fDirectory.CreateDirectory("packages",
			NULL));
		BFile file(&fDirectory, "packages/a.hpkg", B_CREATE_FILE | B_WRITE_ONLY);
		CPPUNIT_ASSERT_EQUAL(B_OK, file.InitCheck());

		FSTransaction::CreateOperation createOperation(&transaction,
			FSTransaction::Entry(fDirectory, "state"));
		BDirectory state;
		CPPUNIT_ASSERT_EQUAL(B_OK, fDirectory.CreateDirectory("state", &state));
		createOperation.Finished();

		BEntry entry(&fDirectory, "packages/a.hpkg");
		FSTransaction::MoveOperation moveOperation(&transaction,
			FSTransaction::Entry(entry),
			FSTransaction::Entry(state, "a.hpkg"), createOperation.Index());
		CPPUNIT_ASSERT_EQUAL(B_OK, entry.MoveTo(&state));
		moveOperation.Finished();
	}

	void _Create(FSTransaction& transaction, const char* name, bool finish)
	{
		FSTransaction::CreateOperation operation(&transaction,
			FSTransaction::Entry(fDirectory, name));
		CPPUNIT_ASSERT_EQUAL(B_OK, fDirectory.CreateDirectory(name, NULL));
		if (finish)
			operation.Finished();
	}

	bool _Exists(const char* name)
	{
		return BEntry(&fDirectory, name).Exists();
	}

private:
	BString		fPath;
	BDirectory	fDirectory;
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(FSTransactionTest, getTestSuiteName());

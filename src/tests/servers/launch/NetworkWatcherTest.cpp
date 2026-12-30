/*
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include <Application.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include "NetworkWatcher.h"


class TestNetworkListener : public NetworkListener {
public:
	TestNetworkListener()
		:
		fAvailable(false)
	{
		NetworkWatcher::Register(this);
	}

	virtual ~TestNetworkListener()
	{
		NetworkWatcher::Unregister(this);
	}

	virtual void NetworkAvailabilityChanged(bool available)
	{
		fAvailable = available;
	}

	bool Available() const
	{
		return fAvailable;
	}

private:
	bool	fAvailable;
};


class NetworkWatcherTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(NetworkWatcherTest);
	CPPUNIT_TEST(TestLaterListener);
	CPPUNIT_TEST_SUITE_END();

public:
	// Can only fail while the network is up.
	void TestLaterListener()
	{
		BApplication app("application/x-vnd.RenkuOS-NetworkWatcherTest");

		TestNetworkListener first;
		TestNetworkListener second;
		CPPUNIT_ASSERT_EQUAL(NetworkWatcher::NetworkAvailable(true),
			first.Available());
		CPPUNIT_ASSERT_EQUAL(first.Available(), second.Available());
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(NetworkWatcherTest, getTestSuiteName());

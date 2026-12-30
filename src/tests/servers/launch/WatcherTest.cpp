/*
 * Copyright 2026 Akakor
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include <Application.h>
#include <AutoLocker.h>
#include <Path.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include "FileWatcher.h"
#include "NetworkWatcher.h"
#include "VolumeWatcher.h"


class TestListener : public FileListener, public NetworkListener,
	public VolumeListener {
public:
	virtual void FileCreated(const char* path) {}
	virtual void NetworkAvailabilityChanged(bool available) {}
	virtual void VolumeMounted(dev_t device) {}
	virtual void VolumeUnmounted(dev_t device) {}
};


/*!	A watcher is a handler of the application while it has listeners. After
	the last one is gone, the next one needs a new watcher.
*/
class WatcherTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(WatcherTest);
	CPPUNIT_TEST(TestFileWatcher);
	CPPUNIT_TEST(TestNetworkWatcher);
	CPPUNIT_TEST(TestVolumeWatcher);
	CPPUNIT_TEST_SUITE_END();

public:
	void setUp()
	{
		fApplication = new BApplication("application/x-vnd.RenkuOS-WatcherTest");
		fHandlers = _CountHandlers();
	}

	void tearDown()
	{
		delete fApplication;
	}

	void TestFileWatcher()
	{
		BPath path("/tmp");
		for (int32 i = 0; i < 2; i++) {
			CPPUNIT_ASSERT_EQUAL((status_t)B_OK,
				FileWatcher::Register(&fListener, path));
			CPPUNIT_ASSERT_EQUAL(fHandlers + 1, _CountHandlers());
			FileWatcher::Unregister(&fListener, path);
			CPPUNIT_ASSERT_EQUAL(fHandlers, _CountHandlers());
		}
	}

	void TestNetworkWatcher()
	{
		for (int32 i = 0; i < 2; i++) {
			NetworkWatcher::Register(&fListener);
			CPPUNIT_ASSERT_EQUAL(fHandlers + 1, _CountHandlers());
			NetworkWatcher::Unregister(&fListener);
			CPPUNIT_ASSERT_EQUAL(fHandlers, _CountHandlers());
		}
	}

	void TestVolumeWatcher()
	{
		for (int32 i = 0; i < 2; i++) {
			VolumeWatcher::Register(&fListener);
			CPPUNIT_ASSERT_EQUAL(fHandlers + 1, _CountHandlers());
			VolumeWatcher::Unregister(&fListener);
			CPPUNIT_ASSERT_EQUAL(fHandlers, _CountHandlers());
		}
	}

private:
	int32 _CountHandlers()
	{
		AutoLocker<BLooper> locker(fApplication);
		return fApplication->CountHandlers();
	}

private:
	BApplication*	fApplication;
	int32			fHandlers;
	TestListener	fListener;
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(WatcherTest, getTestSuiteName());

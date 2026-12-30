/*
 * Copyright 2026, RenkuOS Contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


//!	Trackpad half of the Apple SPI driver.


#include "AppleSPITouchpad.h"

#include <stdlib.h>
#include <string.h>

#include <kernel.h>
#include <util/AutoLock.h>

#include "Driver.h"


// Positions are scaled to the width of the Synaptics pad that movement_maker
// is calibrated on, as for Apple's USB trackpads.
static const int32 kReportedWidth = 4100;

// How many dropped reports to log, for debugging.
static const int32 kLoggedProblems = 8;


struct apple_touchpad_model {
	uint8	model;
	int16	minX;
	int16	minY;
	int16	maxX;
	int16	maxY;
	uint16	width;		// in tenths of a millimetre
};

// The range of the positions, by the model number that the pad reports; the
// values are those the Linux applespi driver uses. The widths are nominal.
// Only model 0x05 was tested, on a MacBookPro14,1.
static const apple_touchpad_model kTouchpadModels[] = {
	{ 0x04, -5087, -182, 5579, 6089, 1120 },	// MacBook8,1 9,1 10,1
	{ 0x05, -6243, -170, 6749, 7685, 1340 },
		// MacBookPro13,1 13,2 14,1 14,2
	{ 0x06, -7456, -163, 7976, 9283, 1600 },	// MacBookPro13,3 14,3
};

// The 13 inch MacBook Pro, until the pad says what it is.
static const int kDefaultModel = 1;


AppleSPITouchpad::AppleSPITouchpad()
	:
	fStatus(B_NO_INIT),
	fOpenCount(0),
	fRemoved(false),
	fPublishPath(NULL),
	fLoggedProblems(0),
	fQueueHead(0),
	fQueueCount(0),
	fCloseCount(0)
{
	mutex_init(&fLock, "apple_spi touchpad");
	SetModel(kTouchpadModels[kDefaultModel].model);

	fQueueSem = create_sem(0, "apple_spi touchpad events");
	fStatus = fQueueSem >= 0 ? B_OK : fQueueSem;
}


AppleSPITouchpad::~AppleSPITouchpad()
{
	if (fQueueSem >= 0)
		delete_sem(fQueueSem);
	mutex_destroy(&fLock);
	free(fPublishPath);
}


status_t
AppleSPITouchpad::Open(uint32 flags)
{
	MutexLocker locker(fLock);
	if (atomic_add(&fOpenCount, 1) == 0) {
		// drop what woke the readers in Close()
		fQueueCount = 0;
		while (acquire_sem_etc(fQueueSem, 1, B_RELATIVE_TIMEOUT, 0) == B_OK)
			;
	}
	return B_OK;
}


status_t
AppleSPITouchpad::Close()
{
	MutexLocker locker(fLock);
	if (atomic_add(&fOpenCount, -1) == 1) {
		fQueueCount = 0;
		fCloseCount++;
		// wake up a reader, it will see that the trackpad was closed
		release_sem_etc(fQueueSem, 1, B_DO_NOT_RESCHEDULE);
	}
	return B_OK;
}


void
AppleSPITouchpad::Removed()
{
	fRemoved = true;
	// wake up a reader, it will see the flag
	release_sem_etc(fQueueSem, 1, B_DO_NOT_RESCHEDULE);
}


void
AppleSPITouchpad::SetPublishPath(char* publishPath)
{
	free(fPublishPath);
	fPublishPath = publishPath;
}


void
AppleSPITouchpad::SetModel(uint8 modelNumber)
{
	const apple_touchpad_model* model = NULL;
	for (size_t i = 0; i < B_COUNT_OF(kTouchpadModels); i++) {
		if (kTouchpadModels[i].model == modelNumber)
			model = &kTouchpadModels[i];
	}
	if (model == NULL) {
		TRACE_ALWAYS("unknown touchpad model 0x%02x, using the 13 inch "
			"MacBook Pro size\n", modelNumber);
		model = &kTouchpadModels[kDefaultModel];
	}

	fMinX = model->minX;
	fMinY = model->minY;
	fDeviceWidth = model->maxX - model->minX;
	fMaxX = kReportedWidth;
	fMaxY = (model->maxY - model->minY) * kReportedWidth / fDeviceWidth;
	fTracker = TouchpadContactTracker();
	fTracker.SetGeometry(fMaxX, fMaxY, 1);

	MutexLocker locker(fLock);
	memset(&fSpecs, 0, sizeof(fSpecs));
	// y has the resolution of x, as giving the width asks for
	fSpecs.width = model->width;
	fSpecs.areaEndX = fMaxX;
	fSpecs.areaEndY = fMaxY;
	// The Synaptics driver uses 55 for a pad about 4000 units wide.
	fSpecs.edgeMotionWidth = fMaxX * 55 / 4000;
	fSpecs.realMaxPressure = 50;
	fSpecs.maxPressure = 255;
}


status_t
AppleSPITouchpad::Control(uint32 op, void* buffer, size_t length)
{
	switch (op) {
		case B_GET_DEVICE_NAME:
			if (!IS_USER_ADDRESS(buffer))
				return B_BAD_ADDRESS;
			if (user_strlcpy((char*)buffer, DEVICE_NAME " Trackpad", length)
					> 0) {
				return B_OK;
			}
			return B_ERROR;

		case MS_IS_TOUCHPAD:
		{
			if (buffer == NULL)
				return B_OK;
			if (length < sizeof(touchpad_specs))
				return B_BUFFER_OVERFLOW;
			if (!IS_USER_ADDRESS(buffer))
				return B_BAD_ADDRESS;

			MutexLocker locker(fLock);
			touchpad_specs specs = fSpecs;
			locker.Unlock();
			return user_memcpy(buffer, &specs, sizeof(specs));
		}

		case MS_READ_TOUCHPAD:
		{
			touchpad_read read;
			memset(&read, 0, sizeof(read));
			if (length < sizeof(touchpad_read))
				return B_BUFFER_OVERFLOW;
			if (!IS_USER_ADDRESS(buffer)
				|| user_memcpy(&read.timeout,
					&((touchpad_read*)buffer)->timeout,
					sizeof(bigtime_t)) != B_OK) {
				return B_BAD_ADDRESS;
			}

			read.event = MS_READ_TOUCHPAD;
			status_t status = _Dequeue(&read.u.touchpad, read.timeout);
			if (status != B_OK)
				return status;

			if (user_memcpy(buffer, &read, sizeof(read)) != B_OK)
				return B_BAD_ADDRESS;
			return B_OK;
		}
	}

	return B_DEV_INVALID_IOCTL;
}


//!	Takes a touchpad report payload from the transport thread. Returns
//	whether it was good.
bool
AppleSPITouchpad::HandleReport(const uint8* payload, size_t length)
{
	if (fRemoved)
		return true;

	if (!IsOpen()) {
		// Forget the touch in progress; whoever opens next starts fresh.
		if (fTracker.HasActiveContacts()) {
			fTracker = TouchpadContactTracker();
			fTracker.SetGeometry(fMaxX, fMaxY, 1);
		}
		return true;
	}

	touchpad_contact contacts[APPLE_SPI_TP_MAX_FINGERS];
	int count = _ParseReport(payload, length, contacts);
	if (count < 0)
		return false;

	_ProcessContacts(contacts, count, payload[APPLE_SPI_TP_CLICKED] != 0
		? TOUCHPAD_BUTTON_LEFT : 0);
	return true;
}


//!	Lifts all fingers and the button, for when the report that says so got
//	lost.
void
AppleSPITouchpad::ReleaseContacts()
{
	if (IsOpen())
		_ProcessContacts(NULL, 0, 0);
}


void
AppleSPITouchpad::_ProcessContacts(const touchpad_contact* contacts, int count,
	uint32 buttons)
{
	count = fTracker.AssignSlotsByProximity(contacts, count);

	touchpad_movement movement;
	bool immediate;
	if (!fTracker.ProcessFrame(count, buttons, &movement, &immediate))
		return;
	if (!immediate)
		fTracker.CommitMovement(movement);
	_Queue(movement);

	// The position changed to another finger while the pad is pressed: this
	// goes out as two events.
	while (fTracker.PopPendingMovement(&movement))
		_Queue(movement);
}


//!	Returns the number of fingers on the pad, or -1 for a bad report.
int
AppleSPITouchpad::_ParseReport(const uint8* payload, size_t length,
	touchpad_contact* contacts)
{
	// The last two bytes of the last finger record are the message CRC,
	// which the transport has already taken off. Nothing used here is
	// stored in them.
	int reported = length >= APPLE_SPI_TP_FINGERS
		? payload[APPLE_SPI_TP_FINGER_COUNT] : 0;
	if (length < APPLE_SPI_TP_FINGERS || reported > APPLE_SPI_TP_MAX_FINGERS
		|| (reported > 0 && length < APPLE_SPI_TP_FINGERS
			+ (size_t)reported * APPLE_SPI_TP_FINGER_SIZE - 2)) {
		if (fLoggedProblems < kLoggedProblems) {
			fLoggedProblems++;
			ERROR("bad trackpad report: %d fingers in %" B_PRIuSIZE " bytes\n",
				reported, length);
		}
		return -1;
	}

	int count = 0;
	for (int i = 0; i < reported; i++) {
		const uint8* finger = payload + APPLE_SPI_TP_FINGERS
			+ i * APPLE_SPI_TP_FINGER_SIZE;

		// A finger that is lifted stays in the list for one more report.
		if (apple_spi_le16(finger + APPLE_SPI_FINGER_TOUCH_MAJOR) == 0)
			continue;

		int32 x = (int16)apple_spi_le16(finger + APPLE_SPI_FINGER_ABS_X);
		int32 y = (int16)apple_spi_le16(finger + APPLE_SPI_FINGER_ABS_Y);
		x = (x - fMinX) * kReportedWidth / fDeviceWidth;
		y = (y - fMinY) * kReportedWidth / fDeviceWidth;

		contacts[count].id = 0;
			// The reports have no IDs, the tracker goes by distance.
		contacts[count].x = min_c(max_c(x, 0), fMaxX);
		contacts[count].y = min_c(max_c(y, 0), fMaxY);
		count++;
	}

	return count;
}


//	#pragma mark - event queue


void
AppleSPITouchpad::_Queue(const touchpad_movement& movement)
{
	MutexLocker locker(fLock);
	if (fQueueCount > 0) {
		// Nobody has read the last movement yet. If only the position
		// changed, replace it, so that the pointer does not lag behind.
		touchpad_movement& last = fQueue[(fQueueHead + fQueueCount - 1)
			% APPLE_SPI_TP_QUEUE];
		if (last.buttons == movement.buttons
			&& last.fingers == movement.fingers
			&& last.fingerWidth == movement.fingerWidth
			&& (last.zPressure != 0) == (movement.zPressure != 0)) {
			last = movement;
			return;
		}
	}

	if (fQueueCount == APPLE_SPI_TP_QUEUE) {
		// The reader fell behind; drop the oldest position, keeping the
		// semaphore count equal to the queue length.
		fQueueHead = (fQueueHead + 1) % APPLE_SPI_TP_QUEUE;
		fQueueCount--;
	} else
		release_sem_etc(fQueueSem, 1, B_DO_NOT_RESCHEDULE);

	fQueue[(fQueueHead + fQueueCount) % APPLE_SPI_TP_QUEUE] = movement;
	fQueueCount++;
}


status_t
AppleSPITouchpad::_Dequeue(touchpad_movement* movement, bigtime_t timeout)
{
	MutexLocker locker(fLock);
	const uint32 closeCount = fCloseCount;
	locker.Unlock();

	while (true) {
		if (fRemoved)
			return B_DEV_NOT_READY;

		status_t status = timeout < 0
			? acquire_sem_etc(fQueueSem, 1, B_CAN_INTERRUPT, 0)
			: acquire_sem_etc(fQueueSem, 1,
				B_RELATIVE_TIMEOUT | B_CAN_INTERRUPT, timeout);
		if (status != B_OK)
			return status == B_WOULD_BLOCK ? B_TIMED_OUT : status;

		locker.Lock();
		if (fRemoved || !IsOpen() || fCloseCount != closeCount) {
			// Woken by Removed() or Close(): pass it on to the next reader.
			release_sem_etc(fQueueSem, 1, B_DO_NOT_RESCHEDULE);
			return fRemoved ? B_DEV_NOT_READY : B_FILE_ERROR;
		}
		if (fQueueCount == 0) {
			locker.Unlock();
			continue;
		}

		*movement = fQueue[fQueueHead];
		fQueueHead = (fQueueHead + 1) % APPLE_SPI_TP_QUEUE;
		fQueueCount--;
		return B_OK;
	}
}

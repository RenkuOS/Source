/*
 * SPDX-License-Identifier: MIT
 * RenkuOS PS/2, ps2_command_test.cpp
 * Replay keyboard and AUX bytes through the command and IRQ handlers.
 * The simulated clock advances only at a wait. No hardware or kernel
 * scheduling is involved.
 */

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ps2_defs.h"
#include "flags.inc"


typedef uint8_t uint8;
typedef int32_t int32;
typedef uint32_t uint32;
typedef int64_t bigtime_t;
typedef int32 status_t;

#define TRACE(...) ((void)0)

enum {
	B_OK = 0, B_BAD_VALUE = -1, B_BUSY = -2, B_IO_ERROR = -3,
	B_TIMED_OUT = -4, B_UNHANDLED_INTERRUPT = 0, B_HANDLED_INTERRUPT = 1,
	B_RELATIVE_TIMEOUT = 1, B_INVOKE_SCHEDULER = 2, B_PERIODIC_TIMER = 3,
	B_ERROR = -5
};
static const bigtime_t B_INFINITE_TIMEOUT = INT64_MAX;


static void
check(bool condition, const char* reason)
{
	if (!condition) {
		fprintf(stderr, "%s\n", reason);
		exit(1);
	}
}


struct ps2_dev {
	struct {
		bigtime_t time;
		uint8 data;
		bool error;
	} history[2];
	int32 flags;
	int result_sem;
	uint8* result_buf;
	int result_buf_cnt;
	int result_buf_idx;
	uint8 idx;
	bool active;
	int32 (*handle_int)(ps2_dev*);
	const char* name;
};


// Lock assertions distinguish writes under the IRQ lock from blocking
// calls, which must leave that lock available for the receive callback.
struct MutexLocker {
	explicit MutexLocker(bool& lock)
		:
		held(lock)
	{
		check(!held, "recursive lock");
		held = true;
	}

	~MutexLocker() { held = false; }

	bool& held;
};

typedef MutexLocker InterruptsSpinLocker;
struct timer {
	int32 (*hook)(timer*);
};


static ps2_dev ps2_device[PS2_DEVICE_KEYB + 1];
static bool gControllerLock;
static bool gPS2Lock;
static bool gPS2Polling;
static bool gActiveMultiplexingEnabled;
static bool sAuxPending;
static bool sIgnoreInterrupts;

static uint8 sStatus;
static unsigned sWrites;
static unsigned sReads;
static bigtime_t sNow;
static bigtime_t sTimeout;
static unsigned sWaits;
static unsigned sAuxWrites;
static bool sReturnScheduler;
static timer sCommandTimer;
static bool sTimerFails;
static bool sNack;
static bool sSkipAck;
static bool sDropReply;
static uint8 sData = 0x1c;
static unsigned sDispatched;
static int32 sPending;
static status_t sCountStatus;
static status_t sDrainStatus;
static status_t sWaitStatus;


static bigtime_t system_time() { return sNow; }
static int32 atomic_get(const int32* value) { return *value; }
static void atomic_and(int32* value, int32 bits) { *value &= bits; }
static void atomic_or(int32* value, int32 bits) { *value |= bits; }
static uint8 ps2_read_ctrl() { return sStatus; }


static uint8
ps2_read_data()
{
	check(gPS2Lock && (sStatus & PS2_STATUS_OUTPUT_BUFFER_FULL),
		"read without a pending byte");
	sStatus &= ~PS2_STATUS_OUTPUT_BUFFER_FULL;
	sReads++;
	return sData;
}


static void
ps2_write_ctrl(uint8 prefix)
{
	check(prefix == PS2_CTRL_WRITE_AUX && gControllerLock, "wrong AUX prefix");
	sAuxWrites++;
}


static int32
dispatch_input(ps2_dev* device)
{
	int index = PS2_DEVICE_KEYB;
	if ((sStatus & PS2_STATUS_AUX_DATA) != 0) {
		index = PS2_DEVICE_MOUSE;
		if (gActiveMultiplexingEnabled)
			index += sStatus >> 6;
	}
	check(gPS2Lock && device == &ps2_device[index], "wrong receiver");
	sDispatched++;
	return sReturnScheduler ? B_INVOKE_SCHEDULER : B_HANDLED_INTERRUPT;
}


// The production handler ends here for hot plug and semaphore delivery.
#define INFO(...) ((void)0)
static bool gSetupComplete = false;
static bool synaptics_handed_over(ps2_dev*) { return false; }
static bool synaptics_hot_plug_is_packet_data(ps2_dev*) { return false; }
static void ps2_service_notify_device_added(ps2_dev*) {}
static void ps2_service_notify_device_removed(ps2_dev*) {}
static void ps2_service_notify_device_republish(ps2_dev*) {}
static const int B_DO_NOT_RESCHEDULE = 0;


static void
release_sem_etc(int, int count, int flags)
{
	check(gPS2Lock && flags == B_DO_NOT_RESCHEDULE, "invalid completion");
	sPending += count;
}


static void
ps2_write_data(uint8)
{
	check(gControllerLock && gPS2Lock, "sent outside receive lock");
	sWrites++;
}


static void
snooze(bigtime_t delay)
{
	check(!gPS2Lock && sNow < PS2_CTRL_WAIT_TIMEOUT, "invalid sleep");
	sNow += delay;
}


static int32 ps2_interrupt(void*);
int32 ps2_command_timer(timer*);


static status_t
add_timer(timer* event, int32 (*hook)(timer*), bigtime_t interval, int flags)
{
	check(sCommandTimer.hook == NULL && event != NULL, "unexpected timer");
	check(hook == ps2_command_timer && interval == 1000
		&& flags == B_PERIODIC_TIMER, "incorrect command timer");
	if (sTimerFails)
		return B_IO_ERROR;
	event->hook = hook;
	sCommandTimer = *event;
	return B_OK;
}


static void
cancel_timer(timer* event)
{
	check(event != NULL && event->hook == sCommandTimer.hook
		&& sCommandTimer.hook != NULL && !gPS2Lock,
		"unsafe timer cancellation");
	event->hook = NULL;
	sCommandTimer.hook = NULL;
}


static status_t
get_sem_count(int, int32* count)
{
	*count = sPending;
	return sCountStatus;
}


static status_t
acquire_sem_etc(int, int32 count, uint32 flags, bigtime_t timeout)
{
	check(!gPS2Lock, "wait under IRQ lock");
	check(flags == B_RELATIVE_TIMEOUT, "changed the per-wait timeout");
	if (timeout == 0) {
		check(count == sPending, "stale completion not drained");
		if (sDrainStatus == B_OK)
			sPending = 0;
		return sDrainStatus;
	}

	check(timeout == sTimeout, "per-byte timeout shortened");
	sWaits++;
	check(count == 1, "unexpected completion count");
	if (sWaitStatus != B_OK)
		return sWaitStatus;

	// GETID without an ACK can satisfy both waits with one interrupt.
	// A keyboard ID, on the other hand, takes two reply interrupts.
	if (sPending == 0) {
		bool key = (ps2_device[PS2_DEVICE_KEYB].flags & PS2_FLAG_CMD) != 0;
		ps2_dev& dev = ps2_device[key ? PS2_DEVICE_KEYB : PS2_DEVICE_MOUSE];
		check((dev.flags & PS2_FLAG_CMD) != 0, "command not armed");
		if (dev.flags & PS2_FLAG_ACK) {
			if (sDropReply)
				return B_TIMED_OUT;
			sData = 0xab;
		} else if (sNack)
			sData = PS2_REPLY_RESEND;
		else
			sData = sSkipAck ? 3 : PS2_REPLY_ACK;
		sStatus = PS2_STATUS_OUTPUT_BUFFER_FULL;
		if (!key)
			sStatus |= PS2_STATUS_AUX_DATA;
		check((sCommandTimer.hook != NULL) == gPS2Polling,
			"wrong command timer");
		int32 result = sCommandTimer.hook != NULL
			? sCommandTimer.hook(&sCommandTimer) : ps2_interrupt(NULL);
		if (sNack)
			check((dev.flags & PS2_FLAG_CMD) == 0, "NACK left command armed");
		if (sData == 0xab) {
			check(result == B_HANDLED_INTERRUPT && sPending == 0,
				"partial keyboard ID released waiter");
			sData = 0x83;
			sStatus = PS2_STATUS_OUTPUT_BUFFER_FULL;
			result = sCommandTimer.hook != NULL
				? sCommandTimer.hook(&sCommandTimer) : ps2_interrupt(NULL);
		}
		check(result == B_INVOKE_SCHEDULER && sPending > 0,
			"missing command completion");
	}
	sPending--;
	if (timeout != B_INFINITE_TIMEOUT)
		sNow += timeout - 1;
	return B_OK;
}


// Keep the module and settings lifetimes observable during discovery.
#define SMBIOS_MODULE_NAME "generic/smbios/driver_v1"
struct module_info {};
struct smbios_module_info {
	module_info info;
	bool (*match_vendor_product)(const char*, const char*) = NULL;
};

static const char* sVendor;
static const char* sProduct;
static int sReferences;
static bool sSettingsAvailable;
static bool sLoaded;
static bool sSetting;
static bool sHaveSetting;


static bool
match_board(const char* vendor, const char* product)
{
	return strcmp(vendor, sVendor) == 0 && strcmp(product, sProduct) == 0;
}


static status_t
get_module(const char* name, module_info** module)
{
	check(strcmp(name, SMBIOS_MODULE_NAME) == 0, "unexpected module");
	if (sVendor == NULL)
		return B_IO_ERROR;
	static smbios_module_info smbios = { {}, match_board };
	*module = &smbios.info;
	sReferences++;
	return B_OK;
}


static void
put_module(const char* name)
{
	check(strcmp(name, SMBIOS_MODULE_NAME) == 0, "wrong module released");
	sReferences--;
}


static void*
load_driver_settings(const char* name)
{
	check(strcmp(name, "kernel") == 0, "incorrect settings file");
	check(!sLoaded, "settings still held");
	sLoaded = sSettingsAvailable;
	return sLoaded ? &sLoaded : NULL;
}


static bool
get_driver_boolean_parameter(const void* settings, const char* key,
	bool defaultValue, bool noArgument)
{
	check(settings == &sLoaded && sLoaded && strcmp(key, "ps2_polling") == 0
		&& noArgument, "incorrect polling setting");
	return sHaveSetting ? sSetting : defaultValue;
}


static void
unload_driver_settings(void* settings)
{
	check(settings == &sLoaded && sLoaded, "wrong settings handle");
	*static_cast<bool*>(settings) = false;
}


#include "command.inc"

#ifdef TRACE_PS2_DEV
#	undef TRACE
#	define TRACE(...) printf(__VA_ARGS__)
#	define B_PRId64 PRId64
#endif
#include "send.inc"


static void
check_polling_policy()
{
	check(!ps2_should_poll(), "missing SMBIOS enabled polling");
	sVendor = "Google";
	sProduct = "Terra";
	check(ps2_should_poll(), "Terra missing keyboard fallback");
	sVendor = "GOOGLE";
	check(ps2_should_poll(), "C202SA missing keyboard fallback");
	sSettingsAvailable = true;
	check(ps2_should_poll(), "missing setting changed Terra default");
	sHaveSetting = true;
	sSetting = false;
	check(!ps2_should_poll(), "ignored explicit polling disable");
	sHaveSetting = false;
	sProduct = "Other";
	check(!ps2_should_poll(), "unrelated Chromebook enabled polling");
	sVendor = "Other";
	sProduct = "Terra";
	check(!ps2_should_poll(), "unrelated vendor enabled polling");
	sHaveSetting = true;
	sSetting = true;
	check(ps2_should_poll(), "ignored explicit polling enable");
	check(!sLoaded, "settings handle leaked");
	check(sReferences == 0, "unbalanced SMBIOS module references");
}


int
main()
{
	check_polling_policy();
	ps2_dev& keyboard = ps2_device[PS2_DEVICE_KEYB];
	keyboard.flags = PS2_FLAG_KEYB;
	for (ps2_dev& dev : ps2_device) {
		dev.active = true;
		dev.flags |= PS2_FLAG_ENABLED;
		dev.handle_int = dispatch_input;
		dev.name = "test";
	}
	for (int i = 0; i < 10001; i++) {
		check(ps2_command_timer(NULL) == B_HANDLED_INTERRUPT
			&& ps2_keyboard_timer(NULL) == B_HANDLED_INTERRUPT,
			"idle timer reported an unhandled interrupt");
	}
	check(sReads == 0 && ps2_interrupt(NULL) == B_UNHANDLED_INTERRUPT,
		"claimed an empty PS/2 IRQ");

	sStatus = PS2_STATUS_OUTPUT_BUFFER_FULL | PS2_STATUS_AUX_DATA;
	check(ps2_keyboard_timer(NULL) == B_HANDLED_INTERRUPT && sReads == 0,
		"did not defer to IRQ12");
	check(ps2_interrupt(NULL) == B_HANDLED_INTERRUPT && sReads == 1,
		"IRQ12 failed to deliver the deferred byte");
	gActiveMultiplexingEnabled = true;
	sStatus |= PS2_STATUS_OUTPUT_BUFFER_FULL | (2 << 6);
	ps2_keyboard_timer(NULL);
	check(sReads == 1, "fresh AUX byte inherited previous deferral");
	ps2_keyboard_timer(NULL);
	check(sReads == 2, "lost IRQ12 blocked the controller");
	sStatus |= PS2_STATUS_OUTPUT_BUFFER_FULL;
	ps2_keyboard_timer(NULL);
	ps2_ignore_interrupts(true);
	ps2_keyboard_timer(NULL);
	check(sReads == 2, "poll stole a controller reply");
	ps2_ignore_interrupts(false);
	ps2_keyboard_timer(NULL);
	check(sReads == 2, "AUX pending across controller command");
	ps2_command_timer(NULL);
	check(sReads == 3, "command poll blocked waiting for AUX");
	gActiveMultiplexingEnabled = false;

	sStatus = PS2_STATUS_OUTPUT_BUFFER_FULL;
	sReturnScheduler = true;
	check(ps2_keyboard_timer(NULL) == B_INVOKE_SCHEDULER && sReads == 4,
		"keyboard byte or scheduler request lost");
	sReturnScheduler = false;
	check(keyboard.history[0].data == 0x1c && !keyboard.history[0].error
		&& keyboard.history[0].time == sNow, "incorrect scan code history");
	keyboard.active = false;
	sStatus = PS2_STATUS_OUTPUT_BUFFER_FULL;
	ps2_keyboard_timer(NULL);
	keyboard.active = true;
	keyboard.flags &= ~PS2_FLAG_ENABLED;
	sStatus = PS2_STATUS_OUTPUT_BUFFER_FULL;
	ps2_keyboard_timer(NULL);
	check(sReads == 6 && sDispatched == 4, "closed keyboard input mishandled");
	keyboard.flags |= PS2_FLAG_ENABLED;

	sCountStatus = B_IO_ERROR;
	check(standard_command_timeout(&keyboard, PS2_CMD_ENABLE, NULL, 0,
		NULL, 0, 1000) == B_IO_ERROR && sWrites == 0, "ignored count error");
	sCountStatus = B_OK;
	sPending = 1;
	sDrainStatus = B_BUSY;
	check(standard_command_timeout(&keyboard, PS2_CMD_ENABLE, NULL, 0,
		NULL, 0, 1000) == B_BUSY && sWrites == 0, "ignored drain error");
	sDrainStatus = B_OK;

	uint8 reply = 0;
	gPS2Polling = true;
	sTimerFails = true;
	check(standard_command_timeout(&keyboard, PS2_CMD_GET_DEVICE_ID, NULL, 0,
		&reply, 1, 1000) == B_IO_ERROR && sWrites == 0
		&& keyboard.result_buf == NULL,
		"timer failure published a command or retained the reply buffer");
	sTimerFails = false;
	sStatus = PS2_STATUS_INPUT_BUFFER_FULL;
	sTimeout = B_INFINITE_TIMEOUT;
	check(standard_command_timeout(&keyboard, PS2_CMD_ENABLE, NULL, 0,
		NULL, 0, B_INFINITE_TIMEOUT) == B_ERROR
		&& sNow == PS2_CTRL_WAIT_TIMEOUT,
		"controller busy limit not enforced");

	// The Synaptics set-resolution sequence has eight ACK waits. Each
	// one can finish just inside its own timeout, even in IRQ-only mode.
	uint8 arguments[7] = {};
	ps2_dev& mouse = ps2_device[PS2_DEVICE_MOUSE];
	sStatus = 0;
	sTimeout = 500000;
	for (int i = 0; i < 2; i++) {
		gPS2Polling = i == 0;
		sPending = 2;
		sWrites = sWaits = sAuxWrites = 0;
		const bigtime_t start = sNow;
		check(standard_command_timeout(&mouse, 0xe8, arguments, 7, NULL, 0,
			sTimeout) == B_OK, "shortened a pass-through command");
		check(sWrites == 8 && sAuxWrites == 8 && sWaits == 8
			&& sNow - start == 8 * (sTimeout - 1), "missing ACK wait");
		check(sCommandTimer.hook == NULL && !gControllerLock && !gPS2Lock,
			"incomplete teardown");
	}

	sWrites = 0;
	sTimerFails = true;
	sNack = true;
	sStatus = 0;
	sTimeout = B_INFINITE_TIMEOUT;
	check(standard_command_timeout(&keyboard, PS2_CMD_ENABLE, NULL, 0,
		NULL, 0, B_INFINITE_TIMEOUT) == B_IO_ERROR && sWrites == 1,
		"IRQ mode used a timer or missed NACK");
	sStatus = 0;
	sNack = false;
	sWaitStatus = B_TIMED_OUT;
	check(standard_command_timeout(&keyboard, PS2_CMD_GET_DEVICE_ID, NULL, 0,
		&reply, 1, B_INFINITE_TIMEOUT) == B_TIMED_OUT && sWrites == 2,
		"lost ACK timeout");
	check(keyboard.flags == (PS2_FLAG_KEYB | PS2_FLAG_ENABLED),
		"leaked command state");
	check(keyboard.result_buf == NULL && keyboard.result_buf_idx == 0
		&& keyboard.result_buf_cnt == 0, "retained stale reply state");
	sWaitStatus = B_OK;
	sTimerFails = false;
	sTimeout = 500000;
	for (int i = 0; i < 2; i++) {
		gPS2Polling = i != 0;
		uint8 keyboardID[2] = {};
		sWaits = 0;
		check(standard_command_timeout(&keyboard, PS2_CMD_GET_DEVICE_ID, NULL,
			0, keyboardID, 2, sTimeout) == B_OK && sWaits == 2
			&& keyboardID[0] == 0xab && keyboardID[1] == 0x83,
			"ACK and reply should both complete");
		sSkipAck = true;
		reply = 0;
		sWaits = 0;
		check(standard_command_timeout(&mouse, PS2_CMD_GET_DEVICE_ID, NULL,
			0, &reply, 1, sTimeout) == B_OK && sWaits == 2 && reply == 3,
			"GETID without ACK");
		sSkipAck = false;

		sDropReply = true;
		reply = 0x47;
		check(standard_command_timeout(&keyboard, PS2_CMD_GET_DEVICE_ID, NULL,
			0, &reply, 1, sTimeout) == B_TIMED_OUT, "reply should time out");
		sDropReply = false;
		sStatus = PS2_STATUS_OUTPUT_BUFFER_FULL;
		sData = PS2_REPLY_ACK;
		check(ps2_interrupt(NULL) == B_HANDLED_INTERRUPT && reply == 0x47
			&& keyboard.result_buf == NULL && sPending == 0
			&& sCommandTimer.hook == NULL,
			"late ACK contaminated the next command");
	}
	puts("PASS Terra, 10001 ticks, closed keyboard, AUX, ACKs and replies");
	return 0;
}

/* end of ps2_command_test.cpp */

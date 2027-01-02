/*
 * Copyright 2003-2006, Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Michael Lotz <mmlr@mlotz.ch>
 *		Niels S. Reedijk
 */


#include "usb_private.h"

#include <stdio.h>

#include <algorithm>


// The bounded per-port retry/power-cycle backoff below is enabled on x86,
// 32- and 64-bit, and on 32-bit ARM. It was written for the early-boot
// behaviour of old 32-bit-only machines (the Sony VAIO P's Intel SCH
// companions and its EC-powered internal devices); on x86_64 it stops a
// device that keeps failing setup from being reset several times a second
// for as long as it stays plugged in, and so it does on ARM (the internal
// camera of the Toshiba AC100). Those are the only places it has been
// exercised; every other architecture keeps servicing a failing port on
// every poll, exactly as before. The compiler drops the guarded code
// entirely.
#if defined(__i386__) || defined(__x86_64__) || defined(__arm__)
static const bool kBoundedPortRetries = true;
#else
static const bool kBoundedPortRetries = false;
#endif


// Number of consecutive failed device setup attempts on a port (with no
// real disconnect/reconnect in between) before Explore() stops retrying it
// on every poll. Each attempt already involves a debounce, a full port
// reset, and up to 3 retried SET_ADDRESS attempts (200ms apart), so even a
// handful of attempts adds up to real, user-visible boot delay on a port
// that's never going to succeed -- keep this low.
static const uint8 kMaxPortFailedAttempts = 2;

// Number of times a port that has exhausted kMaxPortFailedAttempts gets a
// genuine power-off/power-on cycle (see PowerCyclePort()) as a last-resort
// recovery attempt before Explore() gives up on it for good. Kept low: if a
// real power cycle doesn't help after a couple of tries, more of them won't
// either, and each one costs real time (power-off settle + power-on-to-
// power-good delays).
static const uint8 kMaxPortPowerCycleAttempts = 2;

// After a port exhausts every retry and power-cycle attempt, it isn't
// written off forever right away: a *fresh* connection event arriving after
// this cooldown earns it another full round of attempts, up to
// kMaxPortRearms times. Rationale (observed on the Sony VAIO P): an
// internal device can be electrically present but unresponsive early in
// boot simply because the EC hasn't powered its logic yet -- the port then
// burns through all its attempts and, if ignored permanently, the device
// never gets another chance even though it connects perfectly fine once
// its power request goes through seconds later. The cooldown plus the
// fresh-connection requirement keeps the original pathology (a dead device
// bouncing several times a second, flooding the bus with doomed resets)
// bounded: at worst one re-arm per cooldown window, permanently quiet
// after kMaxPortRearms.
static const bigtime_t kPortIgnoreCooldown = 5000000;
static const uint8 kMaxPortRearms = 3;

// After an over-current, the hub (or the xHCI root port) switches the port
// power off and leaves it off. Once the condition is gone, the port is
// powered again after a cool down, as Linux's hub_event() does; a port that
// keeps tripping stays off after kMaxOverCurrentRepowers attempts, until a
// device is disconnected from it.
static const bigtime_t kOverCurrentCoolDown = 100000;
static const uint8 kMaxOverCurrentRepowers = 3;

// A hub whose port status cannot be read on this many explore passes in a
// row has stopped answering (the hub inside a VIA VL805 does after a device
// on one of its ports is power cycled: every control transfer to it ends in
// a transaction error). It is set up again through its parent's port, at
// most kMaxHubResets times until it is disconnected or has answered again
// on kHubAnswerPasses explore passes in a row (a hub soldered to the board
// is never disconnected); Linux resets such a hub as well.
static const uint8 kHubStatusFailures = 5;
static const uint8 kMaxHubResets = 3;
static const uint8 kHubAnswerPasses = 60;


Hub::Hub(Object *parent, int8 hubAddress, uint8 hubPort,
	usb_device_descriptor &desc, int8 deviceAddress, usb_speed speed,
	bool isRootHub, void *controllerCookie)
	:	Device(parent, hubAddress, hubPort, desc, deviceAddress, speed,
			isRootHub, controllerCookie),
		fInterruptPipe(NULL),
		fStatusFailures(0),
		fAnswerPasses(0)
{
	TRACE("creating hub\n");

	memset(&fHubDescriptor, 0, sizeof(fHubDescriptor));
	for (int32 i = 0; i < USB_MAX_PORT_COUNT; i++) {
		fChildren[i] = NULL;
		fFailedAttempts[i] = 0;
		fPowerCycleAttempts[i] = 0;
		fIgnoredUntil[i] = 0;
		fRearmCount[i] = 0;
		fOverCurrentRepowers[i] = 0;
		fReenumerate[i] = false;
		fHubResets[i] = 0;
	}

	if (!fInitOK) {
		TRACE_ERROR("device failed to initialize\n");
		return;
	}

	// Set to false again for the hub init.
	fInitOK = false;

	if (fDeviceDescriptor.device_class != 9) {
		TRACE_ERROR("wrong class! bailing out\n");
		return;
	}

	TRACE("getting hub descriptor...\n");
	size_t actualLength;
	// A SuperSpeed hub answers descriptor type 0x2A and is required by the
	// USB 3 spec to STALL a request for the 2.0 type, so asking for the wrong
	// one loses the hub entirely. The two layouts share their first seven
	// bytes, which covers every field read below.
	uint8 hubDescriptorType = (Speed() >= USB_SPEED_SUPERSPEED)
		? USB_DESCRIPTOR_SS_HUB : USB_DESCRIPTOR_HUB;
	status_t status = GetDescriptor(hubDescriptorType, 0, 0,
		(void *)&fHubDescriptor, sizeof(usb_hub_descriptor), &actualLength);

	// we need at least 8 bytes
	if (status < B_OK || actualLength < 8) {
		TRACE_ERROR("error getting hub descriptor\n");
		return;
	}

	TRACE("hub descriptor (%ld bytes):\n", actualLength);
	TRACE("\tlength:..............%d\n", fHubDescriptor.length);
	TRACE("\tdescriptor_type:.....0x%02x\n", fHubDescriptor.descriptor_type);
	TRACE("\tnum_ports:...........%d\n", fHubDescriptor.num_ports);
	TRACE("\tcharacteristics:.....0x%04x\n", fHubDescriptor.characteristics);
	TRACE("\tpower_on_to_power_g:.%d\n", fHubDescriptor.power_on_to_power_good);
	TRACE("\tdevice_removeable:...0x%02x\n", fHubDescriptor.device_removeable);
	TRACE("\tpower_control_mask:..0x%02x\n", fHubDescriptor.power_control_mask);

	if (fHubDescriptor.num_ports > USB_MAX_PORT_COUNT) {
		TRACE_ALWAYS("hub supports more ports than we do (%d vs. %d)\n",
			fHubDescriptor.num_ports, USB_MAX_PORT_COUNT);
		fHubDescriptor.num_ports = USB_MAX_PORT_COUNT;
	}

	// A SuperSpeed hub must be told where it sits in the topology before it
	// can interpret the route string a downstream device's slot context
	// carries. Skip it without this and the hub itself works, but every
	// Address Device for a device behind it fails with a USB transaction
	// error and the port retries forever.
	//
	// Depth is the number of hubs between this one and the root hub, so a hub
	// on a root port is depth 0. Count the hub ancestors and drop the root hub
	// from the tally (Linux computes the same value as level - 1).
	if (!isRootHub && Speed() >= USB_SPEED_SUPERSPEED) {
		uint16 hubDepth = 0;
		for (Object *ancestor = Parent(); ancestor != NULL;
				ancestor = ancestor->Parent()) {
			if ((ancestor->Type() & USB_OBJECT_HUB) != 0)
				hubDepth++;
		}
		if (hubDepth > 0)
			hubDepth--;

		status_t depthStatus = DefaultPipe()->SendRequest(
			USB_REQTYPE_DEVICE_OUT | USB_REQTYPE_CLASS,
			USB_REQUEST_SET_HUB_DEPTH, hubDepth, 0, 0, NULL, 0, NULL);
		if (depthStatus < B_OK) {
			TRACE_ERROR("failed to set hub depth %u: %s\n", hubDepth,
				strerror(depthStatus));
			return;
		}
		TRACE_ALWAYS("SuperSpeed hub depth set to %u\n", hubDepth);
	}

	// The first interface may be missing if the device described it with
	// an invalid interface number.
	const usb_configuration_info *configuration = Configuration();
	usb_interface_list *list = configuration != NULL
		&& configuration->interface_count > 0
		? configuration->interface : NULL;
	Object *object = NULL;
	if (list != NULL && list->active != NULL
		&& list->active->endpoint_count > 0) {
		object = GetStack()->GetObject(list->active->endpoint[0].handle);
	}
	if (object != NULL && (object->Type() & USB_OBJECT_INTERRUPT_PIPE) != 0) {
		fInterruptPipe = (InterruptPipe *)object;
		fInterruptPipe->QueueInterrupt(fInterruptStatus,
			sizeof(fInterruptStatus), InterruptCallback, this);
	} else {
		TRACE_ALWAYS("no interrupt pipe found\n");
	}
	if (object != NULL)
		object->ReleaseReference();

	// Wait some time before powering up the ports
	if (!isRootHub)
		snooze(USB_DELAY_HUB_POWER_UP);

	// Enable port power on all ports
	for (int32 i = 0; i < fHubDescriptor.num_ports; i++) {
		status = DefaultPipe()->SendRequest(USB_REQTYPE_CLASS | USB_REQTYPE_OTHER_OUT,
			USB_REQUEST_SET_FEATURE, PORT_POWER, i + 1, 0, NULL, 0, NULL);

		if (status < B_OK)
			TRACE_ERROR("power up failed on port %" B_PRId32 "\n", i);
	}

	// Wait for power to stabilize
	snooze(fHubDescriptor.power_on_to_power_good * 2000);

	fInitOK = true;
	TRACE("initialised ok\n");
}


Hub::~Hub()
{
	delete fInterruptPipe;
}


status_t
Hub::Changed(change_item **changeList, bool added)
{
	status_t result = Device::Changed(changeList, added);
	if (added || result < B_OK)
		return result;

	for (int32 i = 0; i < fHubDescriptor.num_ports; i++) {
		if (fChildren[i] == NULL)
			continue;

		fChildren[i]->Changed(changeList, false);
		fChildren[i] = NULL;
	}

	return B_OK;
}


status_t
Hub::UpdatePortStatus(uint8 index)
{
	// get the current port status
	size_t actualLength = 0;
	status_t result = DefaultPipe()->SendRequest(USB_REQTYPE_CLASS | USB_REQTYPE_OTHER_IN,
		USB_REQUEST_GET_STATUS, 0, index + 1, sizeof(usb_port_status),
		(void *)&fPortStatus[index], sizeof(usb_port_status), &actualLength);

	if (result < B_OK || actualLength < sizeof(usb_port_status)) {
		TRACE_ERROR("error updating port status\n");
		return B_ERROR;
	}

	return B_OK;
}


status_t
Hub::ResetPort(uint8 index)
{
	status_t result = DefaultPipe()->SendRequest(USB_REQTYPE_CLASS | USB_REQTYPE_OTHER_OUT,
		USB_REQUEST_SET_FEATURE, PORT_RESET, index + 1, 0, NULL, 0, NULL);

	if (result < B_OK)
		return result;

	for (int32 i = 0; i < 10; i++) {
		snooze(USB_DELAY_PORT_RESET);

		result = UpdatePortStatus(index);
		if (result < B_OK)
			return result;

		if ((fPortStatus[index].change & PORT_STATUS_RESET) != 0
			|| (fPortStatus[index].status & PORT_STATUS_RESET) == 0) {
			// reset is done
			break;
		}
	}

	if ((fPortStatus[index].change & PORT_STATUS_RESET) == 0
			&& (fPortStatus[index].status & PORT_STATUS_RESET) != 0) {
		TRACE_ERROR("port %d won't reset (%#x, %#x)\n", index,
			fPortStatus[index].change, fPortStatus[index].status);
		return B_ERROR;
	}

	// clear the reset change
	result = DefaultPipe()->SendRequest(USB_REQTYPE_CLASS | USB_REQTYPE_OTHER_OUT,
		USB_REQUEST_CLEAR_FEATURE, C_PORT_RESET, index + 1, 0, NULL, 0, NULL);
	if (result < B_OK)
		return result;

	// wait for reset recovery
	snooze(USB_DELAY_PORT_RESET_RECOVERY);
	TRACE("port %d was reset successfully\n", index);
	return B_OK;
}


void
Hub::RequestReenumerate(uint8 index)
{
	if (index < fHubDescriptor.num_ports)
		fReenumerate[index] = true;
}


/*!	Called by a child hub that no longer answers: sets it up again through
	its port, unless that did not help kMaxHubResets times already.
*/
void
Hub::RequestHubReset(Hub* child)
{
	for (int32 i = 0; i < fHubDescriptor.num_ports; i++) {
		if (fChildren[i] != child)
			continue;

		if (fHubResets[i] >= kMaxHubResets) {
			TRACE_ERROR("port %" B_PRId32 ": the hub still does not answer "
				"after %u resets, leaving it\n", i, kMaxHubResets);
			return;
		}

		fHubResets[i]++;
		TRACE_ALWAYS("port %" B_PRId32 ": the hub does not answer any more, "
			"setting it up again (%u of %u)\n", i, fHubResets[i],
			kMaxHubResets);
		fReenumerate[i] = true;
		return;
	}
}


/*!	Called by a child hub that answered on kHubAnswerPasses explore passes
	in a row: the resets it took before helped, so it gets all of them
	again should it stop answering later.
*/
void
Hub::HubAnswering(Hub* child)
{
	for (int32 i = 0; i < fHubDescriptor.num_ports; i++) {
		if (fChildren[i] != child)
			continue;

		if (fHubResets[i] != 0) {
			TRACE_ALWAYS("port %" B_PRId32 ": the hub answers again, "
				"clearing its %u resets\n", i, fHubResets[i]);
			fHubResets[i] = 0;
		}
		return;
	}
}


status_t
Hub::DisablePort(uint8 index)
{
	return DefaultPipe()->SendRequest(USB_REQTYPE_CLASS
		| USB_REQTYPE_OTHER_OUT, USB_REQUEST_CLEAR_FEATURE, PORT_ENABLE,
		index + 1, 0, NULL, 0, NULL);
}


status_t
Hub::PowerCyclePort(uint8 index)
{
	// A genuine power-off/power-on cycle (as opposed to just disabling the
	// port's transaction servicing) is the closest a driver can get, in
	// software, to what physically unplugging and replugging a device
	// does. Some flaky devices that never recover via reset alone do
	// recover from this.
	//
	// Only where the hub switches power per port, though. Bits 0-1 of the
	// hub characteristics carry the logical power switching mode, and any
	// value other than 01b means the ports are ganged (or not switchable at
	// all): clearing PORT_POWER on one port of a ganged hub takes down every
	// port in the gang, which on a root hub is the whole controller -- the
	// keyboard, and quite possibly the volume this system booted from.
	// Recovering one unresponsive device is not worth that trade, so a hub
	// that cannot do it per port simply does not get this recovery step.
	//
	// Note this rules out every root hub: all four host controller drivers
	// report hub characteristics 0x0000, i.e. ganged power. So this step
	// only ever applies to an external hub that switches power per port,
	// and a device on a root port -- which is where this was needed -- gets
	// the retry cap, the cooldown and the re-arm instead. TRACE, not
	// TRACE_ALWAYS: it is a fixed property of the hub, not an event, and it
	// would otherwise print on every failed round.
	if ((fHubDescriptor.characteristics & 0x3) != 0x1) {
		TRACE("hub does not switch port power individually "
			"(characteristics 0x%04x); not power cycling port %u\n",
			fHubDescriptor.characteristics, index);
		return B_NOT_SUPPORTED;
	}

	status_t status = DefaultPipe()->SendRequest(USB_REQTYPE_CLASS
		| USB_REQTYPE_OTHER_OUT, USB_REQUEST_CLEAR_FEATURE, PORT_POWER,
		index + 1, 0, NULL, 0, NULL);
	if (status != B_OK)
		return status;

	snooze(100000);

	status = DefaultPipe()->SendRequest(USB_REQTYPE_CLASS
		| USB_REQTYPE_OTHER_OUT, USB_REQUEST_SET_FEATURE, PORT_POWER,
		index + 1, 0, NULL, 0, NULL);
	if (status != B_OK)
		return status;

	snooze(USB_DELAY_HUB_POWER_UP);
	return B_OK;
}



void
Hub::Explore(change_item **changeList)
{
	int32 failedReads = 0;
	for (int32 i = 0; i < fHubDescriptor.num_ports; i++) {
		if (kBoundedPortRetries && fIgnoredUntil[i] != 0) {
			// Read the status even while ignoring the port. Skipping it
			// before the read would mean a port written off for the rest of
			// the boot never reaches the disconnect handling below, so
			// pulling the broken device out and plugging a good one in
			// would do nothing until a reboot. Reading does not clear the
			// change bits, so the normal handling below still sees them.
			if (UpdatePortStatus(i) < B_OK) {
				failedReads++;
				continue;
			}

			if ((fPortStatus[i].status & PORT_STATUS_CONNECTION) == 0) {
				// Nothing is connected any more. That is the strongest
				// "start over" signal there is -- stronger than the bare
				// change bit the cooldown path looks for -- so forget
				// everything about this port, ignore included, and let the
				// next device in have a full set of attempts.
				fIgnoredUntil[i] = 0;
				fFailedAttempts[i] = 0;
				fPowerCycleAttempts[i] = 0;
				fRearmCount[i] = 0;
			} else if (fIgnoredUntil[i] == B_INFINITE_TIMEOUT
					|| system_time() < fIgnoredUntil[i]) {
				// Still the same broken device, still inside the cooldown
				// (or written off for good): leave it alone.
				continue;
			} else if ((fPortStatus[i].change & PORT_STATUS_CONNECTION) == 0) {
				// The cooldown expired, but nothing has changed
				// electrically since we gave up -- a stale "still
				// connected, still broken" state does not earn another
				// round.
				continue;
			} else {
				// A fresh connection event on a port that is still
				// occupied: something did change, e.g. an EC power request
				// finally bringing an internal device properly alive.
				fRearmCount[i]++;
				fIgnoredUntil[i] = 0;
				fFailedAttempts[i] = 0;
				fPowerCycleAttempts[i] = 0;
				TRACE_ALWAYS("port %" B_PRId32 ": new connection event after "
					"cooldown, giving the port another chance (%u of %u)\n",
					i, fRearmCount[i], kMaxPortRearms);
			}
		}

		status_t result = UpdatePortStatus(i);
		if (result < B_OK) {
			failedReads++;
			continue;
		}

		if (fReenumerate[i]) {
			// A driver asked for it through reset_port(): drop the device as
			// if it was unplugged; it is set up again below, as a new one.
			fReenumerate[i] = false;
			if (fChildren[i] != NULL) {
				TRACE_ALWAYS("port %" B_PRId32 ": setting the device up "
					"again\n", i);
				fChildren[i]->Changed(changeList, false);
				fChildren[i] = NULL;
				// Wait for Stack::Explore() to notify drivers and call
				// FreeDevice() before allocating a replacement, otherwise a
				// controller whose slot table was reset (e.g. XHCI after S3)
				// may hand back a slot still owned by the queued removal.
				GetStack()->TriggerExplore();
				continue;
			}
		}

#ifdef TRACE_USB
		if (fPortStatus[i].change) {
			TRACE("port %" B_PRId32 ": status: 0x%04x; change: 0x%04x\n", i,
				fPortStatus[i].status, fPortStatus[i].change);
			TRACE("device at port %" B_PRId32 ": %p (%" B_PRId32 ")\n", i,
				fChildren[i], fChildren[i] != NULL
					? fChildren[i]->USBID() : 0);
		}
#endif

		bool freshConnection = (fPortStatus[i].change & PORT_STATUS_CONNECTION) != 0;

		if (freshConnection
				|| ((fPortStatus[i].status & PORT_STATUS_CONNECTION)
					&& fChildren[i] == NULL)) {
			// clear status change
			DefaultPipe()->SendRequest(USB_REQTYPE_CLASS | USB_REQTYPE_OTHER_OUT,
				USB_REQUEST_CLEAR_FEATURE, C_PORT_CONNECTION, i + 1,
				0, NULL, 0, NULL);

			if (fPortStatus[i].status & PORT_STATUS_CONNECTION) {
				// new device attached!
				TRACE_ALWAYS("port %" B_PRId32 ": new device connected\n", i);

				int32 retry = 2;
				while (retry--) {
					// wait for stable device power
					result = _DebouncePort(i);
					if (result != B_OK) {
						TRACE_ERROR("debouncing port %" B_PRId32
							" failed: %s\n", i, strerror(result));
						break;
					}

					// reset the port, this will also enable it
					result = ResetPort(i);
					if (result < B_OK) {
						TRACE_ERROR("resetting port %" B_PRId32 " failed\n",
							i);
						break;
					}

					result = UpdatePortStatus(i);
					if (result < B_OK)
						break;

					if ((fPortStatus[i].status & PORT_STATUS_CONNECTION) == 0) {
						// device has vanished after reset, ignore
						TRACE("device disappeared on reset\n");
						break;
					}

					if (fChildren[i] != NULL) {
						TRACE_ERROR("new device on a port that is already in "
							"use\n");
						fChildren[i]->Changed(changeList, false);
						fChildren[i] = NULL;
					}

					// Determine the device speed.
					usb_speed speed;

					// PORT_STATUS_LOW_SPEED and PORT_STATUS_SS_POWER are the
					// same, but PORT_STATUS_POWER will not be set for SS
					// devices, hence this somewhat convoluted logic.
					if ((fPortStatus[i].status & PORT_STATUS_POWER) != 0) {
						if ((fPortStatus[i].status & PORT_STATUS_HIGH_SPEED) != 0)
							speed = USB_SPEED_HIGHSPEED;
						else if ((fPortStatus[i].status & PORT_STATUS_LOW_SPEED) != 0)
							speed = USB_SPEED_LOWSPEED;
						else
							speed = USB_SPEED_FULLSPEED;
					} else {
						// This must be a SuperSpeed device, which will
						// simply inherit our speed.
						speed = Speed();
					}
					if (speed > Speed())
						speed = Speed();

					// either let the device inherit our addresses (if we are
					// already potentially using a transaction translator) or
					// set ourselves as the hub when we might become the
					// transaction translator for the device.
					int8 hubAddress = HubAddress();
					uint8 hubPort = HubPort();
					if (Speed() == USB_SPEED_HIGHSPEED || Speed() >= USB_SPEED_SUPERSPEED) {
						hubAddress = DeviceAddress();
						hubPort = i + 1;
					}

					// The hub address and port above tell where the
					// transaction translator of the device is. The port
					// the device is attached to is passed on its own, as
					// it is another one behind a full or low speed hub.
					Device *newDevice = GetBusManager()->AllocateDevice(this,
						hubAddress, hubPort, i + 1, speed);

					if (newDevice) {
						newDevice->Changed(changeList, true);
						fChildren[i] = newDevice;
						fFailedAttempts[i] = 0;
						fPowerCycleAttempts[i] = 0;
						break;
					} else {
						// the device failed to setup correctly, disable the
						// port so that the device doesn't get in the way of
						// future addressing.
						DisablePort(i);
					}
				}

				if (kBoundedPortRetries && fChildren[i] == NULL
						&& fFailedAttempts[i] < kMaxPortFailedAttempts) {
					fFailedAttempts[i]++;
					if (fFailedAttempts[i] >= kMaxPortFailedAttempts) {
						if (fPowerCycleAttempts[i] < kMaxPortPowerCycleAttempts
								&& PowerCyclePort(i) == B_OK) {
							// A register-level reset couldn't get this port
							// working after several tries; try an actual
							// power-off/power-on cycle before giving up for
							// good, since that's a meaningfully different
							// (and stronger) recovery than another retry --
							// closer to what physically unplugging and
							// replugging the device would do. Give it a
							// fresh set of retries under the new power
							// cycle.
							fPowerCycleAttempts[i]++;
							fFailedAttempts[i] = 0;
							TRACE_ALWAYS("port %" B_PRId32 ": repeated setup "
								"failures, power-cycled the port (attempt "
								"%u), retrying\n", i,
								fPowerCycleAttempts[i]);
						} else if (fRearmCount[i] < kMaxPortRearms) {
							// Stop touching this port instead of re-arming
							// on every physical bounce (which keeps
							// costing boot time and disrupting other
							// USB/PCI traffic for a recovery that hasn't
							// worked) -- but leave the door open: a fresh
							// connection event after the cooldown earns it
							// another chance. See kPortIgnoreCooldown
							// above for why (devices whose power arrives
							// only after the first enumeration attempts
							// have already failed and been given up on).
							fIgnoredUntil[i] = system_time()
								+ kPortIgnoreCooldown;
							TRACE_ALWAYS("port %" B_PRId32 ": giving up "
								"after repeated setup failures, ignoring "
								"until a new connection event after "
								"cooldown\n", i);
						} else {
							fIgnoredUntil[i] = B_INFINITE_TIMEOUT;
							TRACE_ALWAYS("port %" B_PRId32 ": giving up after "
								"repeated setup failures, ignoring for the "
								"rest of this boot\n", i);
						}
					}
				}
			} else {
				// Device removed...
				TRACE_ALWAYS("port %" B_PRId32 ": device removed\n", i);
				if (fChildren[i] != NULL) {
					TRACE("removing device %p\n", fChildren[i]);
					fChildren[i]->Changed(changeList, false);
					fChildren[i] = NULL;
				}

				// A clean disconnect (status no longer shows a connection at
				// all, as opposed to a bouncing device that reconnects
				// within the same Explore() cycle) is a much stronger
				// signal than a bare status change bit, so it's safe to
				// give a previously given-up port a fresh start here.
				fFailedAttempts[i] = 0;
				fPowerCycleAttempts[i] = 0;
				fRearmCount[i] = 0;
				fHubResets[i] = 0;

				// The hub cutting the power after an over-current disconnects
				// the device too, and may report that here before the
				// over-current is handled below: only a disconnect from a
				// port that still has its power and no over-current clears
				// the limit of the repowers, or a device that trips every
				// time would never reach it.
				if (_PortPowered(i)
					&& (fPortStatus[i].status & PORT_STATUS_OVER_CURRENT) == 0
					&& (fPortStatus[i].change & PORT_STATUS_OVER_CURRENT)
						== 0) {
					fOverCurrentRepowers[i] = 0;
				}
			}
		}

		// other port changes we do not really handle, report and clear them
		if (fPortStatus[i].change & PORT_STATUS_ENABLE) {
			TRACE_ALWAYS("port %" B_PRId32 " %sabled\n", i,
				(fPortStatus[i].status & PORT_STATUS_ENABLE) ? "en" : "dis");
			DefaultPipe()->SendRequest(USB_REQTYPE_CLASS | USB_REQTYPE_OTHER_OUT,
				USB_REQUEST_CLEAR_FEATURE, C_PORT_ENABLE, i + 1,
				0, NULL, 0, NULL);
		}

		if (fPortStatus[i].change & PORT_STATUS_SUSPEND) {
			TRACE_ALWAYS("port %" B_PRId32 " is %ssuspended\n", i,
				(fPortStatus[i].status & PORT_STATUS_SUSPEND) ? "" : "not ");
			DefaultPipe()->SendRequest(USB_REQTYPE_CLASS | USB_REQTYPE_OTHER_OUT,
				USB_REQUEST_CLEAR_FEATURE, C_PORT_SUSPEND, i + 1,
				0, NULL, 0, NULL);
		}

		if (fPortStatus[i].change & PORT_STATUS_OVER_CURRENT) {
			TRACE_ALWAYS("port %" B_PRId32 " is %sin an over current state\n",
				i, (fPortStatus[i].status & PORT_STATUS_OVER_CURRENT) ? "" : "not ");
			DefaultPipe()->SendRequest(USB_REQTYPE_CLASS | USB_REQTYPE_OTHER_OUT,
				USB_REQUEST_CLEAR_FEATURE, C_PORT_OVER_CURRENT, i + 1,
				0, NULL, 0, NULL);

			if ((fPortStatus[i].status & PORT_STATUS_OVER_CURRENT) == 0
				&& !_PortPowered(i)
				&& fOverCurrentRepowers[i] < kMaxOverCurrentRepowers) {
				fOverCurrentRepowers[i]++;
				snooze(kOverCurrentCoolDown);
				status_t result = DefaultPipe()->SendRequest(
					USB_REQTYPE_CLASS | USB_REQTYPE_OTHER_OUT,
					USB_REQUEST_SET_FEATURE, PORT_POWER, i + 1, 0, NULL, 0,
					NULL);
				TRACE_ALWAYS("port %" B_PRId32 " powered again after the "
					"over-current (%u of %u): %s\n", i,
					fOverCurrentRepowers[i], kMaxOverCurrentRepowers,
					strerror(result));
				if (result == B_OK)
					snooze(USB_DELAY_HUB_POWER_UP);
			}
		}

		if (fPortStatus[i].change & PORT_STATUS_RESET) {
			TRACE_ALWAYS("port %" B_PRId32 " was reset\n", i);
			DefaultPipe()->SendRequest(USB_REQTYPE_CLASS | USB_REQTYPE_OTHER_OUT,
				USB_REQUEST_CLEAR_FEATURE, C_PORT_RESET, i + 1,
				0, NULL, 0, NULL);
		}

		if (fPortStatus[i].change & PORT_CHANGE_LINK_STATE) {
			TRACE_ALWAYS("port %" B_PRId32 " link state changed\n", i);
			DefaultPipe()->SendRequest(USB_REQTYPE_CLASS | USB_REQTYPE_OTHER_OUT,
				USB_REQUEST_CLEAR_FEATURE, C_PORT_LINK_STATE, i + 1,
				0, NULL, 0, NULL);
		}

		if (fPortStatus[i].change & PORT_CHANGE_BH_PORT_RESET) {
			TRACE_ALWAYS("port %" B_PRId32 " was warm reset\n", i);
			DefaultPipe()->SendRequest(USB_REQTYPE_CLASS | USB_REQTYPE_OTHER_OUT,
				USB_REQUEST_CLEAR_FEATURE, C_PORT_BH_PORT_RESET, i + 1,
				0, NULL, 0, NULL);
		}

	}

	Object* parent = Parent();
	Hub* parentHub = NULL;
	if (parent != NULL && (parent->Type() & USB_OBJECT_HUB) != 0)
		parentHub = (Hub*)parent;

	if (fHubDescriptor.num_ports > 0
		&& failedReads == fHubDescriptor.num_ports) {
		if (++fStatusFailures >= kHubStatusFailures) {
			fStatusFailures = 0;
			if (parentHub != NULL)
				parentHub->RequestHubReset(this);
		}
	} else
		fStatusFailures = 0;

	if (failedReads == 0) {
		// Counted only up to the limit, so the parent hears it once.
		if (fAnswerPasses < kHubAnswerPasses
			&& ++fAnswerPasses == kHubAnswerPasses && parentHub != NULL) {
			parentHub->HubAnswering(this);
		}
	} else
		fAnswerPasses = 0;

	// explore down the tree if we have hubs connected
	for (int32 i = 0; i < fHubDescriptor.num_ports; i++) {
		if (!fChildren[i] || (fChildren[i]->Type() & USB_OBJECT_HUB) == 0)
			continue;

		((Hub *)fChildren[i])->Explore(changeList);
	}
}


void
Hub::InterruptCallback(void *cookie, status_t status, void *data,
	size_t actualLength)
{
	TRACE_STATIC((Hub *)cookie, "interrupt callback!\n");
}


status_t
Hub::GetDescriptor(uint8 descriptorType, uint8 index, uint16 languageID,
	void *data, size_t dataLength, size_t *actualLength)
{
	if (descriptorType != USB_DESCRIPTOR_SS_HUB && descriptorType != USB_DESCRIPTOR_HUB) {
		return Device::GetDescriptor(descriptorType, index, languageID, data, dataLength,
			actualLength);
	}

	return DefaultPipe()->SendRequest(
		USB_REQTYPE_DEVICE_IN | USB_REQTYPE_CLASS,			// type
		USB_REQUEST_GET_DESCRIPTOR,							// request
		(descriptorType << 8) | index,						// value
		languageID,											// index
		dataLength,											// length
		data,												// buffer
		dataLength,											// buffer length
		actualLength);										// actual length
}


status_t
Hub::ReportDevice(usb_support_descriptor *supportDescriptors,
	uint32 supportDescriptorCount, const usb_notify_hooks *hooks,
	usb_driver_cookie **cookies, bool added, bool recursive)
{
	status_t result = B_UNSUPPORTED;

	if (added) {
		// Report hub before children when adding devices
		TRACE("reporting hub before children\n");
		result = Device::ReportDevice(supportDescriptors,
			supportDescriptorCount, hooks, cookies, added, recursive);
	}

	for (int32 i = 0; recursive && i < fHubDescriptor.num_ports; i++) {
		if (!fChildren[i])
			continue;

		if (fChildren[i]->ReportDevice(supportDescriptors,
				supportDescriptorCount, hooks, cookies, added, true) == B_OK)
			result = B_OK;
	}

	if (!added) {
		// Report hub after children when removing devices
		TRACE("reporting hub after children\n");
		if (Device::ReportDevice(supportDescriptors, supportDescriptorCount,
				hooks, cookies, added, recursive) == B_OK)
			result = B_OK;
	}

	return result;
}


status_t
Hub::BuildDeviceName(char *string, uint32 *index, size_t bufferSize,
	Device *device)
{
	status_t result = Device::BuildDeviceName(string, index, bufferSize, device);
	if (result < B_OK) {
		// recursion to parent failed, we're at the root(hub)
		if (*index < bufferSize) {
			int32 managerIndex = GetStack()->IndexOfBusManager(GetBusManager());
			size_t totalBytes = snprintf(string + *index, bufferSize - *index,
				"%" B_PRId32, managerIndex);
			*index += std::min(totalBytes, (size_t)(bufferSize - *index - 1));
		}
	}

	if (!device) {
		// no device was specified - report the hub
		if (*index < bufferSize) {
			size_t totalBytes = snprintf(string + *index, bufferSize - *index,
				"/hub");
			*index += std::min(totalBytes, (size_t)(bufferSize - *index - 1));
		}
	} else {
		// find out where the requested device sitts
		for (int32 i = 0; i < fHubDescriptor.num_ports; i++) {
			if (fChildren[i] == device) {
				if (*index < bufferSize) {
					size_t totalBytes = snprintf(string + *index,
						bufferSize - *index, "/%" B_PRId32, i);
					*index += std::min(totalBytes,
						(size_t)(bufferSize - *index - 1));
				}
				break;
			}
		}
	}

	return B_OK;
}


status_t
Hub::_DebouncePort(uint8 index)
{
	uint32 timeout = 0;
	uint32 stableTime = 0;
	while (timeout < USB_DEBOUNCE_TIMEOUT) {
		snooze(USB_DEBOUNCE_CHECK_INTERVAL);
		timeout += USB_DEBOUNCE_CHECK_INTERVAL;

		status_t result = UpdatePortStatus(index);
		if (result != B_OK)
			return result;

		if ((fPortStatus[index].change & PORT_STATUS_CONNECTION) == 0) {
			stableTime += USB_DEBOUNCE_CHECK_INTERVAL;
			if (stableTime >= USB_DEBOUNCE_STABLE_TIME)
				return B_OK;
			continue;
		}

		// clear the connection change and reset stable time
		result = DefaultPipe()->SendRequest(USB_REQTYPE_CLASS
			| USB_REQTYPE_OTHER_OUT, USB_REQUEST_CLEAR_FEATURE,
			C_PORT_CONNECTION, index + 1, 0, NULL, 0, NULL);
		if (result != B_OK)
			return result;

		TRACE("got connection change during debounce, resetting stable time\n");
		stableTime = 0;
	}

	return B_TIMED_OUT;
}


/*!	Whether port \a index has its power on. A USB 2 hub reports a low speed
	device in the bit a SuperSpeed port uses for its power, so that bit only
	counts on a SuperSpeed hub; the xHCI root hub reports each port with the
	bit of its own speed.
*/
bool
Hub::_PortPowered(int32 index) const
{
	uint16 bits = PORT_STATUS_POWER;
	if (Speed() >= USB_SPEED_SUPERSPEED)
		bits |= PORT_STATUS_SS_POWER;
	return (fPortStatus[index].status & bits) != 0;
}

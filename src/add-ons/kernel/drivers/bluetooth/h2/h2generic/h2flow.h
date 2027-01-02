/*
 * Copyright 2026, Andrea Bernardi
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _H2FLOW_H_
#define _H2FLOW_H_


#include "h2generic.h"


extern bool gDiagnostics;
	// "diagnostics true" in the driver settings (kernel/drivers/h2generic):
	// the commands, the events and the ACL counters in the syslog

void	acl_flow_init(bt_usb_dev* bdev);
void	acl_flow_uninit(bt_usb_dev* bdev);
void	acl_flow_event(bt_usb_dev* bdev, const void* event, size_t length);
			// an event from the controller, before the stack gets it
bool	acl_flow_take(bt_usb_dev* bdev, net_buffer* nbuf);
			// false: no room in the controller, keep it queued
bool	acl_flow_held(bt_usb_dev* bdev, net_buffer* nbuf);
			// its link is being secured: it waits, the others may go
bool	acl_flow_no_room(bt_usb_dev* bdev, uint16 handle, bool* _none);
			// no room for the packets of this link; _none: for no other link
			// either
bool	acl_flow_lost(bt_usb_dev* bdev, net_buffer* nbuf, uint16 handle);
			// its link went away since it was queued: it is to be dropped
bool	acl_flow_overtakes(bt_usb_dev* bdev, net_buffer* nbuf, int32* _left);
			// L2CAP signaling, that may pass the held data of its link; _left
			// follows how much of the held packet is still to come
bool	acl_flow_drops(bt_usb_dev* bdev, net_buffer* nbuf, bool full);
			// an L2CAP packet is dropped or queued as a whole; one to queue
			// is marked with its link, for acl_flow_lost()
void	acl_flow_give_back(bt_usb_dev* bdev, net_buffer* nbuf);
			// taken, but not sent after all
size_t	acl_flow_shown(bt_usb_dev* bdev, const uint8* packet, size_t length);
			// how much of an ACL packet the diagnostics may print
void	acl_flow_transfer_done(bt_usb_dev* bdev);
			// the ACL transfer in flight is over: the next one may go

bool	command_flow_take(bt_usb_dev* bdev);
			// false: the controller takes no command now, keep it queued
void	command_flow_give_back(bt_usb_dev* bdev, bool wakeUp);
			// taken, but no command reached the controller; wakeUp when one
			// waits to be sent again

bool	helper_thread_start(bt_usb_dev* bdev, thread_func function,
			const char* name, void* cookie);
			// a resend or recovery thread, waited for when the device closes
void	helper_thread_done(bt_usb_dev* bdev);
			// the last thing such a thread does
bool	helper_device_gone(bt_usb_dev* bdev);
			// the device was removed or is closing: queue nothing more
void	helper_threads_stop(bt_usb_dev* bdev);
			// at close, before the transfers are cancelled


#endif	// _H2FLOW_H_

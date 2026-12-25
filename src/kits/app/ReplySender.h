/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef _REPLY_SENDER_H
#define _REPLY_SENDER_H


#include <Message.h>
#include <Messenger.h>

#include <symbol_visibility.h>


namespace BPrivate {


status_t send_reply(BMessenger& target, BMessage* reply, BMessenger& replyTo,
	bigtime_t timeout) HIDDEN_FUNCTION_ATTRIBUTE;
void reply_sender_init_after_fork() HIDDEN_FUNCTION_ATTRIBUTE;


}	// namespace BPrivate


#endif	// _REPLY_SENDER_H

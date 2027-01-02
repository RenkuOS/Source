/*
 * Copyright 2026, Haiku, Inc.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * From air/OS (src/tests/kits/bluetooth/le_sc_crypto_test/stub).
 */
#ifndef _TEST_STUB_MESSENGER_H
#define _TEST_STUB_MESSENGER_H

#include <Message.h>

class BMessenger {
public:
	bool IsValid() const { return false; }
	status_t SendMessage(BMessage*) const { return B_OK; }
};

#endif

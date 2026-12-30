/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

// A replicant add-on for ShelfImageTest.


#include <Archivable.h>
#include <View.h>


class TShelfTestReplicant : public BView {
public:
	TShelfTestReplicant(BMessage* archive)
		:
		BView(archive)
	{
	}

	static BArchivable* Instantiate(BMessage* archive);
};


BArchivable*
TShelfTestReplicant::Instantiate(BMessage* archive)
{
	if (!validate_instantiation(archive, "TShelfTestReplicant"))
		return NULL;
	return new TShelfTestReplicant(archive);
}

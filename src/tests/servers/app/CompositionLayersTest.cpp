/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */

/*
 * Host unit test with a fake accelerant for composition layers validation,
 * team ownership enforcement, capability checks, and atomic commit.
 * Build and run on Linux from the top of the tree:
 *
 *   g++ -std=c++17 -O2 -Wall -Wextra -Werror \
 *     -Isrc/servers/app/drawing \
 *     src/tests/servers/app/CompositionLayersTest.cpp \
 *     -o /tmp/CompositionLayersTest && /tmp/CompositionLayersTest
 */


#include "CompositionLayers.h"

#include <stdio.h>
#include <string.h>


static const int32_t kOK = 0;
static const int32_t kNotSupported = -2;
static const int32_t kBadValue = -3;
static const int32_t kPerm = -4;

static int sFailures = 0;
static int sChecks = 0;


#define CHECK(cond) \
	do { \
		sChecks++; \
		if (!(cond)) { \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
				#cond); \
			sFailures++; \
		} \
	} while (false)


struct FakeAccelerant {
	uint64_t	validHandle;
	int32_t		validOwnerTeam;
	uint32_t	commitCalls;
	uint32_t	lastCommittedCount;
	uint64_t	sequence;
};


static int32_t
FakeValidate(uint64_t buffer, int32_t team, void* cookie)
{
	FakeAccelerant* acc = (FakeAccelerant*)cookie;
	if (buffer != 0 && buffer == acc->validHandle && team == acc->validOwnerTeam)
		return kOK;
	return kPerm;
}


static int32_t
FakeCommit(const composition_layer_desc* layers, uint32_t count,
	uint64_t* sequence, void* cookie)
{
	(void)layers;
	FakeAccelerant* acc = (FakeAccelerant*)cookie;
	acc->commitCalls++;
	acc->lastCommittedCount = count;
	acc->sequence++;
	if (sequence != NULL)
		*sequence = acc->sequence;
	return kOK;
}


static composition_layer_desc
MakeValidLayer(uint64_t handle)
{
	composition_layer_desc layer;
	memset(&layer, 0, sizeof(layer));
	layer.size = sizeof(layer);
	layer.buffer = handle;
	layer.source = { 0, 0, 639, 479 };
	layer.destination = { 100, 100, 739, 579 };
	layer.visible = NULL;
	layer.visible_count = 0;
	layer.z_order = 1;
	layer.alpha = 255;
	layer.flags = 0;
	return layer;
}


static void
TestHookPresenceRequirement()
{
	CHECK(!composition_layers_hooks_usable(false, false, false));
	CHECK(!composition_layers_hooks_usable(true, true, false));
	CHECK(!composition_layers_hooks_usable(true, false, true));
	CHECK(!composition_layers_hooks_usable(false, true, true));
	CHECK(composition_layers_hooks_usable(true, true, true));
}


static void
TestClearAllLayersWithCountZero()
{
	FakeAccelerant acc = { 0x100, 42, 0, 99, 0 };
	composition_layer_caps caps = { 4, 0 };
	uint64_t seq = 0;

	int32_t rc = composition_layers_commit(&caps, 1920, 1080,
		sizeof(composition_layer_desc), NULL, NULL, 0, FakeValidate, FakeCommit,
		&acc, &seq, kNotSupported, kBadValue, kPerm);
	CHECK(rc == kOK);
	CHECK(acc.commitCalls == 1);
	CHECK(acc.lastCommittedCount == 0);
	CHECK(seq == 1);
}


static void
TestRejectsUnauthorizedTeamWithoutCommitting()
{
	FakeAccelerant acc = { 0x100, 42, 0, 0, 0 };
	composition_layer_caps caps = { 4, 0 };
	composition_layer_desc layer = MakeValidLayer(0x100);
	int32_t wrongTeam = 99;

	int32_t rc = composition_layers_commit(&caps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &wrongTeam, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm);
	CHECK(rc == kPerm);
	CHECK(acc.commitCalls == 0);
}


static void
TestRejectsZeroHandleAndTooManyLayersAndZeroCap()
{
	FakeAccelerant acc = { 0x100, 42, 0, 0, 0 };
	composition_layer_caps zeroCaps = { 0, 0 };
	composition_layer_caps oneCap = { 1, 0 };
	composition_layer_desc layers[2] = { MakeValidLayer(0x100), MakeValidLayer(0x100) };
	int32_t teams[2] = { 42, 42 };

	// max_layers == 0 -> unsupported
	CHECK(composition_layers_commit(&zeroCaps, 1920, 1080,
		sizeof(composition_layer_desc), NULL, NULL, 0, FakeValidate, FakeCommit,
		&acc, NULL, kNotSupported, kBadValue, kPerm) == kNotSupported);

	// count > max_layers -> bad value
	CHECK(composition_layers_commit(&oneCap, 1920, 1080,
		sizeof(composition_layer_desc), layers, teams, 2, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);

	// handle == 0 -> bad value
	layers[0].buffer = 0;
	CHECK(composition_layers_commit(&oneCap, 1920, 1080,
		sizeof(composition_layer_desc), &layers[0], &teams[0], 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);
	CHECK(acc.commitCalls == 0);
}


static void
TestCapabilityEnforcementAndBounds()
{
	FakeAccelerant acc = { 0x100, 42, 0, 0, 0 };
	composition_layer_caps basicCaps = { 4, 0 };
	composition_layer_caps fullCaps = {
		4,
		RENKU_LAYER_CAP_ALPHA | RENKU_LAYER_CAP_SCALING | RENKU_LAYER_CAP_CLIP_REGION
	};
	int32_t team = 42;

	// Alpha < 255 rejected without CAP_ALPHA, accepted with it.
	composition_layer_desc layer = MakeValidLayer(0x100);
	layer.alpha = 200;
	CHECK(composition_layers_commit(&basicCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);
	CHECK(composition_layers_commit(&fullCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kOK);

	// Scaling rejected without CAP_SCALING, accepted with it.
	layer = MakeValidLayer(0x100);
	layer.destination = { 0, 0, 1279, 959 };
	CHECK(composition_layers_commit(&basicCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);
	CHECK(composition_layers_commit(&fullCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kOK);

	// Out-of-bounds destination rejected even with full caps.
	layer = MakeValidLayer(0x100);
	layer.destination = { 1500, 0, 2000, 479 };
	CHECK(composition_layers_commit(&fullCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);

	// Clip region requires CAP_CLIP_REGION, non-NULL pointer, and valid rects.
	composition_rect clip = { 100, 100, 500, 400 };
	composition_rect badClip = { 100, 100, 2000, 400 };
	layer = MakeValidLayer(0x100);
	layer.visible = &clip;
	layer.visible_count = 1;
	CHECK(composition_layers_commit(&basicCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);
	CHECK(composition_layers_commit(&fullCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kOK);
	layer.visible = &badClip;
	CHECK(composition_layers_commit(&fullCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);
	layer.visible = NULL;
	CHECK(composition_layers_commit(&fullCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);
}


int
main()
{
	TestHookPresenceRequirement();
	TestClearAllLayersWithCountZero();
	TestRejectsUnauthorizedTeamWithoutCommitting();
	TestRejectsZeroHandleAndTooManyLayersAndZeroCap();
	TestCapabilityEnforcementAndBounds();

	printf("%d of %d checks failed\n", sFailures, sChecks);
	return sFailures == 0 ? 0 : 1;
}

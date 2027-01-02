/*
 * Copyright 2027, RenkuOS Contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _KDL_KEYBOARD_REGISTRY_H
#define _KDL_KEYBOARD_REGISTRY_H


#if defined(_KERNEL_MODE) || defined(__HAIKU__)
#	include <SupportDefs.h>
#else
#	include <stddef.h>
#	include <stdint.h>
typedef uint8_t uint8;
typedef uint32_t uint32;
#endif


struct kdl_keyboard_config {
	const void*	owner;
	uint32		pipe;
	size_t		reportSize;
	uint8		reportID;
	bool		hasReportID;
	uint8		modifierOffset;
	uint8		keyOffset;
	uint8		keyCount;
	bool		hasOutputReport;
};


// Trivially zero-initializable (.bss-safe for kernel add-ons, whose global
// C++ constructors are not invoked by load_kernel_add_on()).
class KdlKeyboardRegistry {
public:
	enum { kMaxEntries = 16 };

	void Reset()
	{
		fCount = 0;
		fActiveIndex = 0;
		fHasActive = false;
	}

	void Register(const kdl_keyboard_config& config)
	{
		if (config.owner == NULL || config.pipe == 0 || config.reportSize == 0)
			return;

		int index = _FindByOwner(config.owner);
		if (index >= 0) {
			fEntries[index] = config;
		} else if (fCount < kMaxEntries) {
			index = (int)fCount;
			fEntries[fCount++] = config;
		} else if (config.hasOutputReport) {
			// If full, allow a full keyboard with LEDs to evict a non-active
			// LED-less entry so button/keypad collections cannot starve it.
			int evict = _FindEvictable();
			if (evict < 0)
				return;
			index = evict;
			fEntries[index] = config;
		} else {
			return;
		}

		if (!fHasActive || fActiveIndex >= fCount) {
			fActiveIndex = (size_t)index;
			fHasActive = true;
		} else if (!fEntries[fActiveIndex].hasOutputReport
			&& config.hasOutputReport) {
			fActiveIndex = (size_t)index;
		}
	}

	void Promote(const void* owner)
	{
		int index = _FindByOwner(owner);
		if (index >= 0) {
			fActiveIndex = (size_t)index;
			fHasActive = true;
		}
	}

	void Unregister(const void* owner)
	{
		int index = _FindByOwner(owner);
		if (index < 0)
			return;

		const size_t removedIndex = (size_t)index;
		const bool removedWasActive = fHasActive
			&& removedIndex == fActiveIndex;
		for (size_t i = removedIndex + 1; i < fCount; i++)
			fEntries[i - 1] = fEntries[i];
		fCount--;

		if (fCount == 0) {
			fActiveIndex = 0;
			fHasActive = false;
			return;
		}

		if (removedWasActive || !fHasActive || fActiveIndex >= fCount) {
			fActiveIndex = _SelectBest();
			fHasActive = true;
		} else if (fActiveIndex > removedIndex) {
			fActiveIndex--;
		}
	}

	bool Active(kdl_keyboard_config& outConfig) const
	{
		if (!fHasActive || fCount == 0 || fActiveIndex >= fCount)
			return false;

		outConfig = fEntries[fActiveIndex];
		return true;
	}

private:
	int _FindByOwner(const void* owner) const
	{
		if (owner == NULL)
			return -1;

		for (size_t i = 0; i < fCount; i++) {
			if (fEntries[i].owner == owner)
				return (int)i;
		}
		return -1;
	}

	int _FindEvictable() const
	{
		for (size_t i = 0; i < fCount; i++) {
			if (!fEntries[i].hasOutputReport
				&& (!fHasActive || i != fActiveIndex)) {
				return (int)i;
			}
		}
		for (size_t i = 0; i < fCount; i++) {
			if (!fEntries[i].hasOutputReport)
				return (int)i;
		}
		return -1;
	}

	size_t _SelectBest() const
	{
		for (size_t i = 0; i < fCount; i++) {
			if (fEntries[i].hasOutputReport)
				return i;
		}
		return 0;
	}

private:
	kdl_keyboard_config	fEntries[kMaxEntries];
	size_t				fCount;
	size_t				fActiveIndex;
	bool				fHasActive;
};


#endif	// _KDL_KEYBOARD_REGISTRY_H

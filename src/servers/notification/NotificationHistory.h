/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 *
 * Bounded notification history ring buffer, message-ID deduplication,
 * per-app group dismissal, unread counter, and Do Not Disturb state for
 * notification_server. Pure C++98 header (x86_gcc2h-safe).
 */
#ifndef _NOTIFICATION_HISTORY_H
#define _NOTIFICATION_HISTORY_H


#include <stddef.h>
#include <deque>
#include <set>
#include <string>

#ifndef NOTIFICATION_HISTORY_HOST_TEST
#include <SupportDefs.h>
#endif


static const size_t kDefaultMaxNotificationHistory = 100;
static const size_t kMaxMutedNotificationApps = 128;
static const size_t kMaxMutedAppKeyLength = 256;
static const size_t kMaxPersistedNotificationBytes = 512 * 1024;


struct NotificationHistoryEntry {
	int64		id;
	int64		timestamp;
	int32		type;
	std::string	group;
	std::string	title;
	std::string	content;
	std::string	sourceSignature;
	std::string	sourceName;
	std::string	messageID;
	std::string	onClickApp;
	bool		read;

	NotificationHistoryEntry()
		:
		id(0),
		timestamp(0),
		type(0),
		read(false)
	{
	}
};


class NotificationHistoryStore {
public:
	explicit NotificationHistoryStore(
		size_t capacity = kDefaultMaxNotificationHistory)
		:
		fCapacity(capacity > 0 ? capacity : 1),
		fNextID(0),
		fDnd(false),
		fDndUntil(0)
	{
	}

	int64 Record(const NotificationHistoryEntry& raw,
		NotificationHistoryEntry* outRecorded = NULL)
	{
		NotificationHistoryEntry entry = raw;
		_NormalizeGroup(entry);
		entry.read = false;

		if (!entry.messageID.empty()) {
			for (std::deque<NotificationHistoryEntry>::iterator it
					= fEntries.begin();
				it != fEntries.end(); ++it) {
				if (it->messageID == entry.messageID
					&& it->sourceSignature == entry.sourceSignature
					&& it->group == entry.group) {
					entry.id = it->id;
					fEntries.erase(it);
					fEntries.push_front(entry);
					if (outRecorded != NULL)
						*outRecorded = entry;
					return entry.id;
				}
			}
		}

		entry.id = ++fNextID;
		fEntries.push_front(entry);
		while (fEntries.size() > fCapacity)
			fEntries.pop_back();
		if (outRecorded != NULL)
			*outRecorded = entry;
		return entry.id;
	}

	void RestoreEntry(const NotificationHistoryEntry& raw)
	{
		if (fEntries.size() >= fCapacity)
			return;
		NotificationHistoryEntry entry = raw;
		_NormalizeGroup(entry);
		if (entry.id <= 0)
			entry.id = ++fNextID;
		else if (entry.id > fNextID)
			fNextID = entry.id;
		fEntries.push_back(entry);
	}

	bool DismissByID(int64 id)
	{
		for (std::deque<NotificationHistoryEntry>::iterator it
				= fEntries.begin();
			it != fEntries.end(); ++it) {
			if (it->id == id) {
				fEntries.erase(it);
				return true;
			}
		}
		return false;
	}

	size_t DismissByGroup(const std::string& group)
	{
		size_t removed = 0;
		for (std::deque<NotificationHistoryEntry>::iterator it
				= fEntries.begin();
			it != fEntries.end(); ) {
			if (it->group == group) {
				it = fEntries.erase(it);
				++removed;
			} else {
				++it;
			}
		}
		return removed;
	}

	void Clear()
	{
		fEntries.clear();
	}

	void MarkAllRead()
	{
		for (size_t i = 0; i < fEntries.size(); ++i)
			fEntries[i].read = true;
	}

	size_t Count() const
	{
		return fEntries.size();
	}

	size_t UnreadCount() const
	{
		size_t unread = 0;
		for (size_t i = 0; i < fEntries.size(); ++i) {
			if (!fEntries[i].read)
				++unread;
		}
		return unread;
	}

	const NotificationHistoryEntry* EntryAt(size_t index) const
	{
		if (index >= fEntries.size())
			return NULL;
		return &fEntries[index];
	}

	bool IsDnd() const
	{
		return fDnd;
	}

	int64 DndUntil() const
	{
		return fDndUntil;
	}

	bool IsDndAt(int64 nowSecs) const
	{
		if (!fDnd)
			return false;
		return fDndUntil <= 0 || nowSecs < fDndUntil;
	}

	bool ExpireDndIfNeeded(int64 nowSecs)
	{
		if (fDnd && !IsDndAt(nowSecs)) {
			fDnd = false;
			fDndUntil = 0;
			return true;
		}
		return false;
	}

	void SetDnd(bool dnd, int64 untilSecs = 0)
	{
		fDnd = dnd;
		fDndUntil = (dnd && untilSecs > 0) ? untilSecs : 0;
	}

	bool ShouldSuppressDelivery(int64 nowSecs, const std::string& sourceSig,
		const std::string& group) const
	{
		return IsDndAt(nowSecs) || IsMuted(sourceSig, group);
	}

	bool IsMuted(const std::string& sourceSig, const std::string& group) const
	{
		if (!sourceSig.empty()
			&& fMutedApps.find(sourceSig) != fMutedApps.end()) {
			return true;
		}
		if (!group.empty() && fMutedApps.find(group) != fMutedApps.end())
			return true;
		return sourceSig.empty() && group.empty()
			&& fMutedApps.find("System") != fMutedApps.end();
	}

	bool SetMuted(const std::string& appKey, bool muted,
		bool* outChanged = NULL)
	{
		if (outChanged != NULL)
			*outChanged = false;
		if (appKey.empty() || appKey.size() > kMaxMutedAppKeyLength)
			return false;
		if (muted) {
			if (fMutedApps.find(appKey) != fMutedApps.end())
				return true;
			if (fMutedApps.size() >= kMaxMutedNotificationApps)
				return false;
			fMutedApps.insert(appKey);
			if (outChanged != NULL)
				*outChanged = true;
			return true;
		}
		size_t erased = fMutedApps.erase(appKey);
		if (outChanged != NULL)
			*outChanged = erased > 0;
		return true;
	}

	void ClearMuted()
	{
		fMutedApps.clear();
	}

	size_t DismissByAppKey(const std::string& appKey)
	{
		if (appKey.empty())
			return 0;
		size_t removed = 0;
		for (std::deque<NotificationHistoryEntry>::iterator it
				= fEntries.begin();
			it != fEntries.end(); ) {
			if (it->sourceSignature == appKey || it->group == appKey) {
				it = fEntries.erase(it);
				++removed;
			} else {
				++it;
			}
		}
		return removed;
	}

	const std::set<std::string>& MutedApps() const
	{
		return fMutedApps;
	}

private:
	static void _NormalizeGroup(NotificationHistoryEntry& entry)
	{
		if (entry.group.empty()) {
			if (!entry.sourceName.empty())
				entry.group = entry.sourceName;
			else if (!entry.sourceSignature.empty())
				entry.group = entry.sourceSignature;
			else
				entry.group = "System";
		}
	}

	size_t								fCapacity;
	int64								fNextID;
	bool								fDnd;
	int64								fDndUntil;
	std::deque<NotificationHistoryEntry> fEntries;
	std::set<std::string>				fMutedApps;
};


#endif	// _NOTIFICATION_HISTORY_H

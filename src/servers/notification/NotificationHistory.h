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
#include <string>

#ifndef NOTIFICATION_HISTORY_HOST_TEST
#include <SupportDefs.h>
#endif


static const size_t kDefaultMaxNotificationHistory = 100;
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
		fDnd(false)
	{
	}

	int64 Record(const NotificationHistoryEntry& raw)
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
					return entry.id;
				}
			}
		}

		entry.id = ++fNextID;
		fEntries.push_front(entry);
		while (fEntries.size() > fCapacity)
			fEntries.pop_back();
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

	void SetDnd(bool dnd)
	{
		fDnd = dnd;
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
	std::deque<NotificationHistoryEntry> fEntries;
};


#endif	// _NOTIFICATION_HISTORY_H

/*
 * Copyright 2010 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Alex Wilson, yourpalal2@gmail.com
 */


#include "ArchivingManagers.h"

#include <syslog.h>
#include <typeinfo>

#include <Layout.h>
#include <StackOrHeapArray.h>
#include <UnarchivingPrivate.h>


namespace BPrivate {
namespace Archiving {
	const char* kArchivableField = "_managed_archivable";
	const char* kManagedField = "_managed_archive";
}
}


using namespace BPrivate::Archiving;


BArchiveManager*
BManagerBase::ArchiveManager(const BMessage* archive)
{
	BManagerBase* manager = ManagerPointer(archive);
	if (!manager)
		return NULL;

	if (manager->fType == ARCHIVE_MANAGER)
		return static_cast<BArchiveManager*>(manager);

	debugger("Overlapping managed unarchive/archive sessions.");
	return NULL;
}


BUnarchiveManager*
BManagerBase::UnarchiveManager(const BMessage* archive)
{
	BManagerBase* manager = ManagerPointer(archive);
	if (!manager)
		return NULL;

	if (manager->fType == UNARCHIVE_MANAGER)
		return static_cast<BUnarchiveManager*>(manager);

	debugger("More calls to BUnarchiver::PrepareArchive()"
		" than BUnarchivers created.");

	return NULL;
}


// #pragma mark -


struct BArchiveManager::ArchiveInfo {
	ArchiveInfo()
		:
		token(-1),
		archive(NULL)
	{
	}


	~ArchiveInfo()
	{
		delete archive;
	}


	int32		token;
	BMessage*	archive;
};


BArchiveManager::BArchiveManager(const BArchiver* creator)
	:
	BManagerBase(creator->ArchiveMessage(), BManagerBase::ARCHIVE_MANAGER),
	fTokenMap(),
	fCreator(creator),
	fError(B_OK)
{
}


BArchiveManager::~BArchiveManager()
{
	// The top-level archive belongs to the caller: don't let fTokenMap
	// delete it. ArchiverLeaving() only takes care of that on success.
	for (TokenMap::iterator it = fTokenMap.begin(); it != fTokenMap.end();
			it++) {
		if (it->second.archive == fTopLevelArchive)
			it->second.archive = NULL;
	}

	fTopLevelArchive->AddBool(kManagedField, true);
}


status_t
BArchiveManager::GetTokenForArchivable(BArchivable* archivable, int32& _token)
{
	if (!archivable) {
		_token = NULL_TOKEN;
		return B_OK;
	}

	TokenMap::iterator it = fTokenMap.find(archivable);

	if (it == fTokenMap.end())
		return B_ENTRY_NOT_FOUND;

	_token = it->second.token;
	return B_OK;
}


status_t
BArchiveManager::ArchiveObject(BArchivable* archivable,
	bool deep, int32& _token)
{
	if (!archivable) {
		_token = NULL_TOKEN;
		return B_OK;
	}

	ArchiveInfo& info = fTokenMap[archivable];

	status_t err = B_OK;

	if (!info.archive) {
		info.archive = new BMessage();
		info.token = fTokenMap.size() - 1;

		MarkArchive(info.archive);
		err = archivable->Archive(info.archive, deep);
	}

	if (err != B_OK) {
		// Objects that archivable archived before failing took the tokens
		// after its own. Dropping it leaves a hole, and the next object
		// would get a token that is in use: the whole archive is broken.
		if (info.token != (int32)fTokenMap.size() - 1 && fError == B_OK)
			fError = err;

		fTokenMap.erase(archivable);
			// info.archive gets deleted here
		_token = NULL_TOKEN;
	} else
		_token = info.token;

	return err;
}


bool
BArchiveManager::IsArchived(BArchivable* archivable)
{
	if (!archivable)
		return true;

	return fTokenMap.find(archivable) != fTokenMap.end();
}


status_t
BArchiveManager::ArchiverLeaving(const BArchiver* archiver, status_t err)
{
	if (fError == B_OK)
		fError = err;

	if (archiver == fCreator && fError == B_OK) {
		// first, we must sort the objects into the order they were archived in
		typedef std::pair<BMessage*, const BArchivable*> ArchivePair;
		BStackOrHeapArray<ArchivePair, 64> pairs(fTokenMap.size());
		if (!pairs.IsValid())
			fError = B_NO_MEMORY;

		for(TokenMap::iterator it = fTokenMap.begin(), end = fTokenMap.end();
				it != end && fError == B_OK; it++) {
			ArchiveInfo& info = it->second;
			pairs[info.token].first = info.archive;
			pairs[info.token].second = it->first;

			// make sure fTopLevelArchive isn't deleted
			if (info.archive == fTopLevelArchive)
				info.archive = NULL;
		}

		int32 count = fTokenMap.size();
		for (int32 i = 0; i < count && fError == B_OK; i++) {
			const ArchivePair& pair = pairs[i];
			fError = pair.second->AllArchived(pair.first);

			if (fError == B_OK && i > 0) {
				fError = fTopLevelArchive->AddMessage(kArchivableField,
					pair.first);
			}

			if (fError != B_OK) {
				syslog(LOG_ERR, "AllArchived failed for object of type %s.",
					typeid(*pairs[i].second).name());
				break;
			}
		}
	}

	status_t result = fError;
	if (archiver == fCreator) 
		delete this;

	return result;
}


void
BArchiveManager::RegisterArchivable(const BArchivable* archivable)
{
	if (fTokenMap.size() == 0) {
		ArchiveInfo& info = fTokenMap[archivable];
		info.archive = fTopLevelArchive;
		info.token = 0;
	}
}


// #pragma mark -


struct BUnarchiveManager::ArchiveInfo {
	ArchiveInfo()
		:
		archivable(NULL),
		archive(),
		adopted(false)
	{
	}

	bool
	operator<(const ArchiveInfo& other)
	{
		return archivable < other.archivable;
	}

	BArchivable*	archivable;
	BMessage		archive;
	bool			adopted;
};


// #pragma mark -


BUnarchiveManager::BUnarchiveManager(BMessage* archive)
	:
	BManagerBase(archive, BManagerBase::UNARCHIVE_MANAGER),
	fObjects(NULL),
	fTopLevelObject(NULL),
	fObjectCount(0),
	fTokenInProgress(0),
	fRefCount(0),
	fNestingDepth(0),
	fError(B_OK)
{
	archive->GetInfo(kArchivableField, NULL, &fObjectCount);
	fObjectCount++;
		// root object needs a spot too
	fObjects = new ArchiveInfo[fObjectCount];

	// fObjects[0] is a placeholder for the object that started
	// this unarchiving session.
	for (int32 i = 0; i < fObjectCount - 1; i++) {
		BMessage* into = &fObjects[i + 1].archive;
		status_t err = archive->FindMessage(kArchivableField, i, into);
		MarkArchive(into);

		if (err != B_OK)
			syslog(LOG_ERR, "Failed to find managed archivable");
	}
}


BUnarchiveManager::~BUnarchiveManager()
{
	delete[] fObjects;
}


status_t
BUnarchiveManager::GetArchivableForToken(int32 token,
	BUnarchiver::ownership_policy owning, BArchivable*& _archivable)
{
	if (token >= fObjectCount)
		return B_BAD_VALUE;

	if (token < 0) {
		_archivable = NULL;
		return B_OK;
	}

	status_t err = B_OK;
	ArchiveInfo& info = fObjects[token];
	if (!info.archivable) {
		if (fRefCount > 0 && fNestingDepth >= kMaxNestingDepth) {
			// Each object instantiates the ones it refers to from its
			// constructor, one level deeper on the stack: a long enough
			// chain of references would overflow it.
			syslog(LOG_ERR, "Managed archive nests objects deeper than %d "
				"levels", kMaxNestingDepth);
			fError = B_BAD_DATA;
			err = B_BAD_DATA;
		} else if (fRefCount > 0) {
			fNestingDepth++;
			fTokenInProgress = token;
			if(!instantiate_object(&info.archive))
				err = B_ERROR;
			fNestingDepth--;
		} else {
			syslog(LOG_ERR, "Object requested from AllUnarchived()"
				" was not previously instantiated");
			err = B_ERROR;
		}
	}

	if (owning == BUnarchiver::B_ASSUME_OWNERSHIP)
		info.adopted = true;

	_archivable = info.archivable;
	return err;
}


bool
BUnarchiveManager::IsInstantiated(int32 token)
{
	if (token < 0 || token >= fObjectCount)
		return false;
	return fObjects[token].archivable;
}


void
BUnarchiveManager::RegisterArchivable(BArchivable* archivable)
{
	if (!archivable)
		debugger("Cannot register NULL pointer");

	fObjects[fTokenInProgress].archivable = archivable;
	archivable->fArchivingToken = fTokenInProgress;
}


status_t
BUnarchiveManager::UnarchiverLeaving(const BUnarchiver* unarchiver,
	status_t err)
{
	if (--fRefCount >= 0 && fError == B_OK)
		fError = err;

	if (fRefCount != 0)
		return fError;

	if (fError == B_OK) {
		BArchivable* archivable = fObjects[0].archivable;
		if (archivable) {
			fError = archivable->AllUnarchived(fTopLevelArchive);
			archivable->fArchivingToken = NULL_TOKEN;
		}

		for (int32 i = 1; i < fObjectCount && fError == B_OK; i++) {
			archivable = fObjects[i].archivable;
			if (archivable) {
				fError = archivable->AllUnarchived(&fObjects[i].archive);
				archivable->fArchivingToken = NULL_TOKEN;
			}
		}
		if (fError != B_OK) {
			syslog(LOG_ERR, "Error in AllUnarchived"
				" method of object of type %s", typeid(*archivable).name());
		}
	}

	if (fError != B_OK) {
		syslog(LOG_ERR, "An error occured during unarchival, cleaning up.");
		for (int32 i = 1; i < fObjectCount; i++) {
			if (!fObjects[i].adopted)
				_ReleaseLayoutItems(fObjects[i].archivable);
		}
		if (fTopLevelObject != NULL && !fObjects[0].adopted)
			_ReleaseLayoutItems(fTopLevelObject);

		for (int32 i = 1; i < fObjectCount; i++) {
			if (!fObjects[i].adopted)
				delete fObjects[i].archivable;
		}

		// If another object of the session adopted the top-level object, it
		// was deleted with that one.
		if (fTopLevelObject != NULL && !fObjects[0].adopted)
			delete fTopLevelObject;
	}

	status_t result = fError;
	delete this;
	return result;
}


void
BUnarchiveManager::RelinquishOwnership(BArchivable* archivable)
{
	int32 token = _IndexOf(archivable);
	if (token != NULL_TOKEN)
		fObjects[token].adopted = false;
}


void
BUnarchiveManager::AssumeOwnership(BArchivable* archivable)
{
	int32 token = _IndexOf(archivable);
	if (token != NULL_TOKEN)
		fObjects[token].adopted = true;
}


/*!	The session was started by BUnarchiver::InstantiateObject(), which hands
	out \a object only when the session succeeds. When it fails, delete
	\a object with the other objects nobody took ownership of.
*/
void
BUnarchiveManager::DeleteTopLevelOnError(BArchivable* object)
{
	fTopLevelObject = object;
}


bool
BUnarchiveManager::IsOwned(const BArchivable* archivable)
{
	int32 token = _IndexOf(archivable);
	return token != NULL_TOKEN && fObjects[token].adopted;
}


int32
BUnarchiveManager::_IndexOf(const BArchivable* archivable)
{
	if (archivable == NULL)
		return NULL_TOKEN;

	int32 token = archivable->fArchivingToken;
	if (token >= 0 && token < fObjectCount
		&& fObjects[token].archivable == archivable) {
		return token;
	}

	// UnarchiverLeaving() clears the token of an object once its
	// AllUnarchived() has run, but the objects that come after it can still
	// take or give up ownership of it.
	for (int32 i = 0; i < fObjectCount; i++) {
		if (fObjects[i].archivable == archivable)
			return i;
	}

	return NULL_TOKEN;
}


/*!	A layout without a target view keeps its items when it is deleted, and
	calls debugger() if it still has any. Remove them, also from the layouts
	among them, and give up the layout's ownership of them, so that they are
	deleted with the other objects nobody owns.
*/
void
BUnarchiveManager::_ReleaseLayoutItems(BArchivable* archivable)
{
	BLayout* layout = dynamic_cast<BLayout*>(archivable);
	if (layout == NULL || layout->TargetView() != NULL)
		return;

	for (int32 i = layout->CountItems() - 1; i >= 0; i--) {
		BLayoutItem* item = layout->RemoveItem(i);
		_ReleaseLayoutItems(item);

		if (_IndexOf(item) != NULL_TOKEN)
			RelinquishOwnership(item);
		else
			delete item;
	}
}


void
BUnarchiveManager::Acquire()
{
	if (fRefCount >= 0)
		fRefCount++;
}


// #pragma mark - private


bool
BPrivate::Archiving::IsOwned(const BMessage* archive,
	const BArchivable* object)
{
	BUnarchiveManager* manager = BManagerBase::UnarchiveManager(archive);
	return manager != NULL && manager->IsOwned(object);
}

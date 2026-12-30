/*
 * Copyright 2018-2026, Andrew Lindesay <apl@lindesay.co.nz>.
 * All rights reserved. Distributed under the terms of the MIT License.
 */


#include "LocalRepositoryUpdateProcess.h"

#include <Catalog.h>
#include <Roster.h>
#include <String.h>
#include <StringList.h>

#include <package/Context.h>
#include <package/manager/Exceptions.h>
#include <package/PackageRoster.h>
#include <package/RefreshRepositoryRequest.h>

#include "AppUtils.h"
#include "DecisionProvider.h"
#include "JobStateListener.h"
#include "Logger.h"
#include "HaikuDepotConstants.h"
#include "StorageUtils.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "LocalRepositoryUpdateProcess"


using namespace BPackageKit;
using namespace BPackageKit::BManager::BPrivate;


/*!	This file has the names of the repositories that were refreshed successfully
	at least once, one in each line. The caches that are part of an installation
	image only cover the packages of that image, so that until then, the existing
	cache of a repository is not good enough.
*/
static const char* const kRefreshedFileName = "repositories-refreshed.txt";


LocalRepositoryUpdateProcess::LocalRepositoryUpdateProcess(
	Model *model, bool force)
	:
	AbstractProcess(),
	fModel(model),
	fForce(force),
	fFailureCount(0)
{
}


LocalRepositoryUpdateProcess::~LocalRepositoryUpdateProcess()
{
}


const char*
LocalRepositoryUpdateProcess::Name() const
{
	return "LocalRepositoryUpdateProcess";
}


const char*
LocalRepositoryUpdateProcess::Description() const
{
	return B_TRANSLATE("Fetching remote repository data");
}


status_t
LocalRepositoryUpdateProcess::RunInternal()
{
	BPackageRoster roster;
	BStringList repoNames;
	HDINFO("[%s] will update local repositories' caches", Name());

	_LoadRefreshedNames();
	fFailureCount = 0;

	status_t result = roster.GetRepositoryNames(repoNames);

	if (result == B_OK) {
		DecisionProvider decisionProvider;
		JobStateListener listener;
		BContext context(decisionProvider, listener);
		BRepositoryCache cache;

		for (
			int32 i = 0;
			result == B_OK && i < repoNames.CountStrings() && !WasStopped();
			++i) {
			result = _RunForRepositoryName(repoNames.StringAt(i), context,
				roster, &cache);
		}
	} else {
		_NotifyError(strerror(result));
		result = B_ERROR;
	}

	if (result == B_OK) {
		HDINFO("[%s] did process %" B_PRIi32 " local repositories' caches; %" B_PRIi32 " failed",
			Name(), repoNames.CountStrings(), fFailureCount);
	}

	return result;
}


bool
LocalRepositoryUpdateProcess::_ShouldRunForRepositoryName(
	const BString& repoName, BPackageKit::BPackageRoster& roster,
	BPackageKit::BRepositoryCache* cache)
{
	if (fForce) {
		HDINFO("[%s] am refreshing cache for repo [%s] as it was forced",
			Name(), repoName.String());
		return true;
	}

	if (roster.GetRepositoryCache(repoName, cache) != B_OK) {
		HDINFO("[%s] am updating cache for repo [%s] as there was no cache",
			Name(), repoName.String());
		return true;
	}

	// If it could not be refreshed, for example because there was no network yet,
	// it is tried again each time the application is started.
	if (!fRefreshedNames.HasString(repoName)) {
		HDINFO("[%s] am updating cache for repo [%s] as it has not been refreshed yet",
			Name(), repoName.String());
		return true;
	}

	HDDEBUG("[%s] skipped update local repo [%s] cache", Name(),
		repoName.String());

	return false;
}


status_t
LocalRepositoryUpdateProcess::_RunForRepositoryName(const BString& repoName,
	BPackageKit::BContext& context, BPackageKit::BPackageRoster& roster,
	BPackageKit::BRepositoryCache* cache)
{
	HDINFO("[%s] will update local repo [%s] cache", Name(), repoName.String());

	status_t result = B_ERROR;
	BRepositoryConfig repoConfig;
	result = roster.GetRepositoryConfig(repoName, &repoConfig);
	if (result == B_OK) {
		if (_ShouldRunForRepositoryName(repoName, roster, cache)) {
			try {
				BRefreshRepositoryRequest refreshRequest(context, repoConfig);
				status_t refreshResult = refreshRequest.Process();
				if (refreshResult == B_OK) {
					HDINFO("[%s] did update local repo [%s] cache", Name(), repoName.String());
					_StoreRefreshedName(repoName);
				} else {
					// carry on with the cache that is there already
					HDERROR("[%s] failed to update local repo [%s] cache: %s", Name(),
						repoName.String(), strerror(refreshResult));
					fFailureCount++;
				}
			} catch (BFatalErrorException& ex) {
				fFailureCount++;
				_NotifyError(ex.Message(), ex.Details());
			} catch (BException& ex) {
				fFailureCount++;
				_NotifyError(ex.Message());
			}
		}
	} else {
		_NotifyError(strerror(result));
	}

	return result;
}


void
LocalRepositoryUpdateProcess::_LoadRefreshedNames()
{
	fRefreshedNames.MakeEmpty();

	BPath path;
	bool exists = false;
	if (StorageUtils::LocalWorkingFilesPath(kRefreshedFileName, path, false) != B_OK
		|| StorageUtils::ExistsObject(path, &exists, NULL, NULL) != B_OK || !exists) {
		return;
	}

	BString names;
	if (StorageUtils::AppendToString(path, names) == B_OK)
		names.Split("\n", true, fRefreshedNames);
}


void
LocalRepositoryUpdateProcess::_StoreRefreshedName(const BString& repoName)
{
	if (fRefreshedNames.HasString(repoName))
		return;

	fRefreshedNames.Add(repoName);

	BString line(repoName);
	line << "\n";

	BPath path;
	if (StorageUtils::LocalWorkingFilesPath(kRefreshedFileName, path, false) != B_OK
		|| StorageUtils::AppendToFile(line, path) != B_OK) {
		HDERROR("unable to store that the repo [%s] has been refreshed", repoName.String());
	}
}


void
LocalRepositoryUpdateProcess::_NotifyError(const BString& error) const
{
	_NotifyError(error, "");
}


void
LocalRepositoryUpdateProcess::_NotifyError(const BString& error,
	const BString& details) const
{
	HDINFO("an error has arisen updating the local repositories : %s",
		error.String());

	BString alertText(B_TRANSLATE("An error occurred while refreshing the "
		"repository: %error%"));
	alertText.ReplaceFirst("%error%", error);

	if (!details.IsEmpty()) {
		alertText.Append(" (");
		alertText.Append(details);
		alertText.Append(")");
	}

	AppUtils::NotifySimpleError(SimpleAlert(B_TRANSLATE("Repository update error"), alertText));
}

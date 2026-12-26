/*
 * Copyright 2011, Oliver Tappe <zooey@hirschkaefere.de>
 * Distributed under the terms of the MIT License.
 */


#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>

#include <Directory.h>
#include <Entry.h>
#include <Errors.h>
#include <Path.h>
#include <StringList.h>
#include <SupportDefs.h>
#include <Url.h>

#include <package/AddRepositoryRequest.h>
#include <package/Context.h>
#include <package/RefreshRepositoryRequest.h>
#include <package/PackageRoster.h>
#include <package/RepositoryConfig.h>

#include "Command.h"
#include "DecisionProvider.h"
#include "JobStateListener.h"
#include "pkgman.h"


using namespace BPackageKit;


// TODO: internationalization!


static const char* const kShortUsage =
	"  %command% <repo-base-url>\n"
	"    Adds the repository with the given <repo-base-URL>.\n";

static const char* const kLongUsage =
	"Usage: %program% %command% <repo-URL> [<repo-URL> ...]\n"
	"Adds one or more repositories by downloading them from the given URL(s).\n"
	"\n"
	"Options:\n"
	"  -u, --user\n"
	"    Add the repositories for the current user only.\n"
	"  -y, --yes\n"
	"    Non-interactive mode. Overwrite an existing repository configuration\n"
	"    of the same name without asking.\n"
	"\n";


DEFINE_COMMAND(AddRepoCommand, "add-repo", kShortUsage, kLongUsage,
	COMMAND_CATEGORY_REPOSITORIES)


int
AddRepoCommand::Execute(int argc, const char* const* argv)
{
	bool asUserRepository = false;
	bool interactive = true;

	while (true) {
		static struct option sLongOptions[] = {
			{ "help", no_argument, 0, 'h' },
			{ "user", no_argument, 0, 'u' },
			{ "yes", no_argument, 0, 'y' },
			{ 0, 0, 0, 0 }
		};

		opterr = 0; // don't print errors
		int c = getopt_long(argc, (char**)argv, "huy", sLongOptions, NULL);
		if (c == -1)
			break;

		switch (c) {
			case 'h':
				PrintUsageAndExit(false);
				break;

			case 'u':
				asUserRepository = true;
				break;

			case 'y':
				interactive = false;
				break;

			default:
				PrintUsageAndExit(true);
				break;
		}
	}

	// The remaining arguments are repo URLs, i. e. at least one more argument.
	if (argc < optind + 1)
		PrintUsageAndExit(true);

	const char* const* repoURLs = argv + optind;
	int urlCount = argc - optind;

	DecisionProvider decisionProvider(interactive);
	JobStateListener listener;
	BContext context(decisionProvider, listener);
	// a failed refresh must come back here to remove the repository again
	JobStateListener refreshListener(0);
	BContext refreshContext(decisionProvider, refreshListener);
	BPackageRoster roster;

	status_t result;
	for (int i = 0; i < urlCount; ++i) {
		// Test if a valid URL has been supplied before attempting to add
		BUrl repoURL(repoURLs[i], true);
		if (!repoURL.IsValid()) {
			result = B_BAD_VALUE;
			DIE(result, "request for adding repository \"%s\" failed",
				repoURLs[i]);
		}
		// the configurations already in the location written to
		BPath configDirectoryPath;
		result = asUserRepository
			? roster.GetUserRepositoryConfigPath(&configDirectoryPath, true)
			: roster.GetCommonRepositoryConfigPath(&configDirectoryPath, true);
		if (result != B_OK)
			DIE(result, "failed to get the repository configuration directory");
		BStringList existingNames;
		BDirectory configDirectory(configDirectoryPath.Path());
		BEntry existingEntry;
		while (configDirectory.GetNextEntry(&existingEntry) == B_OK) {
			if (!existingNames.Add(existingEntry.Name()))
				DIE(B_NO_MEMORY, "failed to get the list of repositories");
		}

		AddRepositoryRequest addRequest(context, repoURLs[i], asUserRepository);
		result = addRequest.Process(true);
		if (result != B_OK) {
			if (result != B_CANCELED) {
				DIE(result, "request for adding repository \"%s\" failed",
					repoURLs[i]);
			}
			return 1;
		}

		// now refresh the repo-cache of the new repository
		BString repoName = addRequest.RepositoryName();
		// the configuration just written, not one of the same name that
		// GetRepositoryConfig() might prefer (the user's over the system's)
		BRepositoryConfig repoConfig;
		BEntry writtenEntry(&configDirectory, repoName.String());
		result = repoConfig.SetTo(writtenEntry);
		if (result != B_OK) {
			DIE(result, "failed to get the configuration of repository \"%s\"",
				repoName.String());
		}

		BRefreshRepositoryRequest refreshRequest(refreshContext, repoConfig);
		result = refreshRequest.Process(false);
		if (result != B_OK) {
			// Don't leave a repository behind that has no cache. One that
			// was overwritten has lost its old configuration already.
			if (!existingNames.HasString(repoName)) {
				BEntry entry(&configDirectory, repoName.String());
				entry.Remove();
			}
			if (result != B_CANCELED) {
				DIE(result, "request for refreshing repository \"%s\" failed",
					repoName.String());
			}
			return 1;
		}
	}

	return 0;
}

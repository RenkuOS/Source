/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <Entry.h>
#include <String.h>

#include "InitialIterator.h"
#include "Model.h"


static bool
create_file(const char* name)
{
	FILE* file = fopen(name, "w");
	return file != NULL && fclose(file) == 0;
}


static bool
check(Model& model, const char* base, bool followLinks)
{
	model.fRecurseLinks = followLinks;
	InitialIterator iterator(&model);
	char path[B_PATH_NAME_LENGTH];
	int files = 0;
	int nested = 0;
	int targets = 0;
	while (iterator.GetNextName(path)) {
		if (strcmp(path, (BString(base) << "/search/file").String()) == 0)
			files++;
		else if (strcmp(path, (BString(base) << "/search/sub/file").String()) == 0)
			nested++;
		else if (strcmp(path, (BString(base) << "/target").String()) == 0)
			targets++;
		else {
			fprintf(stderr, "Unexpected entry: %s\n", path);
			return false;
		}
	}

	printf("Follow links %s: file %d, nested file %d, link target %d\n",
		followLinks ? "on" : "off", files, nested, targets);
	return files == 1 && nested == 1 && targets == (followLinks ? 1 : 0);
}


int
main()
{
	char dir[] = "/tmp/text_search_links_XXXXXX";
	if (mkdtemp(dir) == NULL || chdir(dir) != 0) {
		perror("create test directory");
		return 2;
	}

	// BFS lists "broken" before "file". Keep the valid link's target
	// outside the search so it can only be found through the link.
	char base[PATH_MAX];
	Model model;
	model.fTextOnly = false;
	int result = 2;
	if (getcwd(base, sizeof(base)) == NULL || mkdir("search", 0700) != 0
		|| mkdir("search/sub", 0700) != 0
		|| symlink("missing", "search/broken") != 0
		|| symlink("missing", "search/sub/broken") != 0
		|| symlink("../target", "search/link") != 0
		|| !create_file("search/file")
		|| !create_file("search/sub/file")
		|| !create_file("target")) {
		perror("create test entries");
	} else if (get_ref_for_path("search", &model.fDirectory) != B_OK) {
		fprintf(stderr, "Cannot open search folder\n");
	} else {
		bool withoutLinks = check(model, base, false);
		bool withLinks = check(model, base, true);
		result = withoutLinks && withLinks ? 0 : 1;
	}

	unlink("search/sub/broken");
	unlink("search/sub/file");
	rmdir("search/sub");
	unlink("search/broken");
	unlink("search/link");
	unlink("search/file");
	rmdir("search");
	unlink("target");
	chdir("/");
	rmdir(dir);
	return result;
}

/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 */

/*!	Tests BShareRegistry: share-name and path validation, write/read
	round-trips through the Samba usershare file format, case-insensitive
	lookup, removal, and tolerance of malformed foreign files.
*/


#include <ShareRegistry.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <File.h>
#include <Path.h>


using namespace BPrivate;


static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		sFailures++;
}


static const char* kTestDir = "/tmp/shareregistry-test";
static const char* kSharedFolder = "/tmp/shareregistry-test-target";


static void
write_foreign_file(const char* name, const char* content)
{
	BString path;
	path.SetToFormat("%s/%s", kTestDir, name);
	BFile file(path.String(), B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	if (file.InitCheck() == B_OK)
		file.Write(content, strlen(content));
}


int
main()
{
	// playground
	BString command;
	command.SetToFormat("rm -rf %s %s; mkdir -p %s %s", kTestDir, kSharedFolder,
		kTestDir, kSharedFolder);
	system(command.String());

	BShareRegistry registry(kTestDir);
	check(registry.InitCheck() == B_OK, "registry with explicit dir initializes");

	// --- name validation
	check(BShareRegistry::IsValidShareName("music"), "plain name valid");
	check(BShareRegistry::IsValidShareName("My Share 2"), "name with spaces valid");
	check(!BShareRegistry::IsValidShareName(""), "empty name rejected");
	check(!BShareRegistry::IsValidShareName(NULL), "NULL name rejected");
	check(!BShareRegistry::IsValidShareName("a/b"), "slash rejected");
	check(!BShareRegistry::IsValidShareName("global"), "\"global\" reserved");
	check(!BShareRegistry::IsValidShareName("HOMES"), "\"HOMES\" reserved");
	check(!BShareRegistry::IsValidShareName(" leading"), "leading space rejected");
	check(!BShareRegistry::IsValidShareName("trailing "), "trailing space rejected");
	{
		BString error;
		BShareRegistry::IsValidShareName("global", &error);
		check(error.Length() > 0, "error message provided for bad name");
	}

	// --- share validation
	BShareInfo info;
	info.name = "music";
	info.path = kSharedFolder;
	info.comment = "my tunes";
	info.writeAccess = true;
	info.guestAccess = true;
	check(BShareRegistry::ValidateShare(info) == B_OK, "valid share validates");

	BShareInfo badPath = info;
	badPath.path = "relative/path";
	check(BShareRegistry::ValidateShare(badPath) != B_OK, "relative path rejected");
	BShareInfo missingPath = info;
	missingPath.path = "/tmp/definitely-not-existing-shareregistry";
	check(BShareRegistry::ValidateShare(missingPath) != B_OK,
		"missing folder rejected");
	BShareInfo filePath = info;
	filePath.path = "/boot/system/kernel";
	struct stat kernelStat;
	bool kernelExists = stat("/boot/system/kernel", &kernelStat) == 0
		&& !S_ISDIR(kernelStat.st_mode);
	if (kernelExists)
		check(BShareRegistry::ValidateShare(filePath) != B_OK,
			"non-folder path rejected");

	// --- write and read back
	check(registry.WriteShare(info) == B_OK, "write share");
	{
		BShareInfo readBack;
		check(registry.GetShare("music", readBack) == B_OK, "read back share");
		check(readBack.name == "music", "name round-trips");
		check(readBack.path == kSharedFolder, "path round-trips");
		check(readBack.comment == "my tunes", "comment round-trips");
		check(readBack.writeAccess, "write access round-trips");
		check(readBack.guestAccess, "guest access round-trips");
	}

	// exact samba-format file content check
	{
		BString expected =
			"#VERSION 2\n"
			"path=/tmp/shareregistry-test-target\n"
			"comment=my tunes\n"
			"usershare_acl=Everyone:F\n"
			"guest_ok=y\n"
			"sharename=music\n";
		BFile file("/tmp/shareregistry-test/music", B_READ_ONLY);
		char buffer[512] = {0};
		bool contentMatches = file.InitCheck() == B_OK
			&& file.Read(buffer, sizeof(buffer) - 1) > 0
			&& strcmp(buffer, expected.String()) == 0;
		check(contentMatches, "on-disk format is samba usershare compatible");
	}

	// case-insensitive lookup and lowercase file name
	{
		BShareInfo readBack;
		check(registry.GetShare("MUSIC", readBack) == B_OK,
			"lookup is case-insensitive");
		check(access("/tmp/shareregistry-test/music", F_OK) == 0,
			"file stored lowercased");
	}

	// read-only share round-trip
	BShareInfo readOnly;
	readOnly.name = "photos";
	readOnly.path = kSharedFolder;
	readOnly.writeAccess = false;
	readOnly.guestAccess = false;
	check(registry.WriteShare(readOnly) == B_OK, "write read-only share");
	{
		BShareInfo back;
		registry.GetShare("photos", back);
		check(!back.writeAccess, "read-only round-trips");
		check(!back.guestAccess, "no-guest round-trips");
		check(back.comment.IsEmpty(), "empty comment round-trips");
	}

	// overwrite semantics
	info.comment = "updated";
	info.writeAccess = false;
	check(registry.WriteShare(info) == B_OK, "overwrite share");
	{
		BShareInfo back;
		registry.GetShare("music", back);
		check(back.comment == "updated", "overwrite updates comment");
		check(!back.writeAccess, "overwrite updates access");
	}

	// --- foreign samba-format files are read correctly
	write_foreign_file("vidos",
		"#VERSION 2\n"
		"path=/tmp/shareregistry-test-target\n"
		"comment=from gnome\n"
		"usershare_acl=Everyone:R\n"
		"guest_ok=y\n"
		"sharename=vidos\n");
	{
		BShareInfo foreign;
		check(registry.GetShare("vidos", foreign) == B_OK,
			"foreign usershare file read");
		check(!foreign.writeAccess, "Everyone:R means read-only");
		check(foreign.guestAccess, "foreign guest_ok honored");
		check(foreign.comment == "from gnome", "foreign comment read");
	}

	// unknown keys and a SID-style ACL are tolerated
	write_foreign_file("odd",
		"#VERSION 2\n"
		"path=/tmp/shareregistry-test-target\n"
		"usershare_acl=S-1-1-0:F,Everyone:F\n"
		"guest_ok=n\n"
		"some_future_key=whatever\n");
	{
		BShareInfo odd;
		check(registry.GetShare("odd", odd) == B_OK, "share without sharename key read");
		check(odd.name == "odd", "file name used as fallback share name");
		check(odd.writeAccess, "world SID :F means write");
		check(!odd.guestAccess, "guest_ok=n honored");
	}

	// malformed files are skipped, not fatal
	write_foreign_file("broken", "no keys here at all\n");
	write_foreign_file("emptyfile", "");
	{
		std::vector<BShareInfo> shares;
		check(registry.ListShares(shares) == B_OK, "list with broken files succeeds");
		size_t count = 0;
		bool sawBroken = false;
		for (size_t i = 0; i < shares.size(); i++) {
			count++;
			if (shares[i].name == "broken" || shares[i].name == "emptyfile")
				sawBroken = true;
		}
		check(count == 4, "all valid shares listed");
		check(!sawBroken, "broken files skipped");
	}

	// removal
	check(registry.RemoveShare("music") == B_OK, "remove share");
	check(registry.RemoveShare("music") == B_ENTRY_NOT_FOUND,
		"second remove reports not-found");
	{
		BShareInfo gone;
		check(registry.GetShare("music", gone) == B_ENTRY_NOT_FOUND,
			"removed share is gone");
	}

	// empty registry lists fine
	{
		BShareRegistry empty("/tmp/shareregistry-test-empty");
		std::vector<BShareInfo> shares;
		check(empty.ListShares(shares) == B_OK && shares.empty(),
			"missing dir means zero shares, no error");
	}

	// input validation on write
	BShareInfo invalid = info;
	invalid.name = "has/slash";
	check(registry.WriteShare(invalid) != B_OK, "invalid share not written");

	// --- mixed-ACL interpretation matrix, in a separate registry so the
	// counts above are undisturbed: only the permission of the Everyone /
	// S-1-1-0 entry itself may decide access for the world
	{
		const char* aclDir = "/tmp/shareregistry-test-acl";
		BString setup;
		setup.SetToFormat("rm -rf %s; mkdir -p %s", aclDir, aclDir);
		system(setup.String());

		struct {
			const char* fileName;
			const char* acl;
			const char* guestOk;
			bool expectWrite;
			bool expectGuest;
		} cases[] = {
			// the leak this guards against: alice's :F must not
			// turn the share writable for everyone
			{ "mixedro", "Everyone:R,alice:F", "y", false, true },
			// deny for the world wins over guest_ok and other grants
			{ "denied", "Everyone:D,bob:F", "y", false, false },
			// no world entry at all: nothing granted to guests
			{ "noaclentry", "alice:F", "y", false, false },
			// a full grant to the world means write access
			{ "fullworld", "Everyone:F", "y", true, true },
			// world SID form behaves like Everyone
			{ "worldsid", "S-1-1-0:R", "y", false, true },
			// read-only world with guest_ok=n: no guests
			{ "noguest", "Everyone:R", "n", false, false },
			// lowercase permission letters are honored
			{ "lowercase", "everyone:f", "y", true, true },
		};

		BShareRegistry aclRegistry(aclDir);
		for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
			BString content;
			content << "#VERSION 2\n"
				<< "path=" << kSharedFolder << "\n"
				<< "usershare_acl=" << cases[i].acl << "\n"
				<< "guest_ok=" << cases[i].guestOk << "\n";
			BString filePath;
			filePath.SetToFormat("%s/%s", aclDir, cases[i].fileName);
			BFile file(filePath.String(),
				B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
			if (file.InitCheck() == B_OK)
				file.Write(content.String(), content.Length());

			BShareInfo parsed;
			bool ok = aclRegistry.GetShare(cases[i].fileName, parsed) == B_OK;
			check(ok, "acl matrix case readable");
			check(parsed.writeAccess == cases[i].expectWrite,
				cases[i].expectWrite
					? "acl matrix: write granted where expected"
					: "acl matrix: write not leaked onto everyone");
			check(parsed.guestAccess == cases[i].expectGuest,
				cases[i].expectGuest
					? "acl matrix: guests admitted where expected"
					: "acl matrix: guests refused without world grant");
		}

		// a foreign file whose name differs from its sharename must be
		// removable by share name -- and must not take another share with it
		BFile foreignFile("/tmp/shareregistry-test-acl/strangefile",
			B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
		BString foreignContent;
		foreignContent << "#VERSION 2\npath=" << kSharedFolder
			<< "\nusershare_acl=Everyone:R\nguest_ok=y\nsharename=realname\n";
		if (foreignFile.InitCheck() == B_OK)
			foreignFile.Write(foreignContent.String(), foreignContent.Length());
		check(aclRegistry.RemoveShare("realname") == B_OK,
			"share removable when file name differs from share name");
		BShareInfo goneCheck;
		check(aclRegistry.GetShare("realname", goneCheck) == B_ENTRY_NOT_FOUND,
			"removed oddly-named share is gone");
	}

	printf("%s\n", sFailures == 0 ? "ALL TESTS PASSED" : "TESTS FAILED");
	return sFailures == 0 ? 0 : 1;
}

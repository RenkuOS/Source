/*
 * Copyright 2026, Alan Shearer, <sakison@gmail.com>.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that others can't open the copy of a private file while BCopyEngine
	is still copying it, and that the copy gets the permissions of the source,
	even if an attribute can't be copied.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <CopyEngine.h>
#include <File.h>
#include <Path.h>
#include <TypeConstants.h>


static int
mode_of(const char* path)
{
	struct stat st;
	return stat(path, &st) == 0 ? (int)(st.st_mode & ALLPERMS) : -1;
}


/*!	The attributes are copied after the data and before the permissions are
	set, so AttributeStarted() sees the copy as it is in between.
*/
class Controller : public BCopyEngine::BController {
public:
	Controller(const char* destination, bool fail = false)
		:
		fDestination(destination),
		fFail(fail),
		fMode(-1)
	{
	}

	virtual bool AttributeStarted(const char* path, const char* attribute,
		uint32 attributeType)
	{
		fMode = mode_of(fDestination);
		// without the attribute, reading it fails, and so does CopyEntry()
		if (fFail)
			BNode(path).RemoveAttr(attribute);
		return true;
	}

	int Mode() const
	{
		return fMode;
	}

private:
	const char*	fDestination;
	bool		fFail;
	int			fMode;
};


static bool
create_source(const char* path, int mode)
{
	BFile file(path, B_READ_WRITE | B_CREATE_FILE);
	if (file.Write("private", 7) != 7
		|| file.WriteAttr("test", B_STRING_TYPE, 0, "value", 6) != 6
		|| file.SetPermissions(mode) != B_OK) {
		fprintf(stderr, "could not create the source file\n");
		return false;
	}
	return true;
}


static bool
test_mode(const char* directory, int mode)
{
	BPath source(directory, "source");
	BPath destination(directory, "destination");
	unlink(source.Path());
	unlink(destination.Path());

	if (!create_source(source.Path(), mode))
		return false;

	Controller controller(destination.Path());
	BCopyEngine engine;
	engine.SetController(&controller);
	status_t error = engine.CopyEntry(source.Path(), destination.Path());

	char data[8];
	BFile copy(destination.Path(), B_READ_ONLY);
	bool sameData = copy.Read(data, sizeof(data)) == 7
		&& memcmp(data, "private", 7) == 0;

	int finalMode = mode_of(destination.Path());
	bool ok = error == B_OK && controller.Mode() >= 0
		&& (controller.Mode() & (S_IRWXG | S_IRWXO)) == 0
		&& finalMode == mode && sameData;
	printf("source %04o: copy %04o while copying, %04o at the end, data %s, "
		"%s: %s\n", mode, controller.Mode(), finalMode,
		sameData ? "same" : "different", strerror(error),
		ok ? "ok" : "WRONG");

	unlink(source.Path());
	unlink(destination.Path());
	return ok;
}


static bool
test_attribute_failure(const char* directory, int sourceMode)
{
	BPath source(directory, "source");
	BPath destination(directory, "destination");
	if (!create_source(source.Path(), sourceMode))
		return false;

	Controller controller(destination.Path(), true);
	BCopyEngine engine;
	engine.SetController(&controller);
	status_t error = engine.CopyEntry(source.Path(), destination.Path());

	int mode = mode_of(destination.Path());
	bool ok = error != B_OK && controller.Mode() >= 0 && mode == sourceMode;
	printf("source %04o, attribute fails: %04o at the end, %s: %s\n",
		sourceMode, mode, strerror(error), ok ? "ok" : "WRONG");

	unlink(source.Path());
	unlink(destination.Path());
	return ok;
}


int
main()
{
	umask(022);

	char directory[] = "/tmp/copy_engine_mode_test_XXXXXX";
	if (mkdtemp(directory) == NULL) {
		perror("mkdtemp");
		return 1;
	}

	bool ok = test_mode(directory, 0600);
	ok = test_mode(directory, 0644) && ok;
	ok = test_mode(directory, 0755) && ok;
	ok = test_attribute_failure(directory, 0600) && ok;
	ok = test_attribute_failure(directory, 0755) && ok;
	rmdir(directory);

	printf(ok ? "PASS\n" : "FAIL\n");
	return ok ? 0 : 1;
}

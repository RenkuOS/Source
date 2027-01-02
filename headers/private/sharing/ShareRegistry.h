/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */
#ifndef _SHARE_REGISTRY_H
#define _SHARE_REGISTRY_H


#include <String.h>

#include <vector>


class BPath;


namespace BPrivate {


enum share_write_access {
	B_SHARE_READ_ONLY = 0,
	B_SHARE_READ_WRITE
};


struct BShareInfo {
	BString		name;
	BString		path;
	BString		comment;
	bool		writeAccess;
	bool		guestAccess;

				BShareInfo()
					:
					writeAccess(false),
					guestAccess(false)
				{
				}
};


// BShareRegistry manages the on-disk registry of folders the user has
// shared with the local network. The registry is a directory of small
// text files, one per share, in a format compatible with Samba's
// "usershare" files: the same wire contract GNOME Files uses, so that
// share definitions stay tool-compatible and the UI layer is fully
// decoupled from whatever server implementation consumes them.
class BShareRegistry {
public:
								BShareRegistry();
								// Uses the default per-user location:
								// ~/config/settings/sharing/usershares
	explicit					BShareRegistry(const char* usershareDir);
								// Explicit directory, for tests and tools.

			status_t			InitCheck() const;

			status_t			ListShares(
									std::vector<BShareInfo>& shares) const;
			status_t			GetShare(const char* name,
									BShareInfo& info) const;

			status_t			WriteShare(const BShareInfo& info);
								// Creates or replaces the share definition.
			status_t			RemoveShare(const char* name);

	static	bool				IsValidShareName(const char* name,
									BString* error = NULL);
	static	status_t			ValidateShare(const BShareInfo& info,
									BString* error = NULL);

private:
			status_t			_ReadShareFile(const char* fileName,
									BShareInfo& info) const;
			status_t			_EnsureDirectory() const;

			BString				fDirectory;
			status_t			fInitCheck;
};


} // namespace BPrivate


#endif // _SHARE_REGISTRY_H

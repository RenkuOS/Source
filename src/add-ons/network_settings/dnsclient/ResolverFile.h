/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef RESOLVER_FILE_H
#define RESOLVER_FILE_H


#include <String.h>
#include <StringList.h>


/*!	The contents of resolv.conf, as far as the DNS settings edit them. Lines
	they do not know, such as "options", are kept in a static file. net_server
	removes them from an automatic one.
*/
class ResolverFile {
public:
								ResolverFile();

			void				SetTo(const char* text);
			BString				ToString() const;

			bool				IsStatic() const { return fStatic; }
			void				SetStatic(bool isStatic)
									{ fStatic = isStatic; }

			bool				IsFromNetServer() const
									{ return fFromNetServer; }

			const BStringList&	Servers() const { return fServers; }
			void				SetServers(const BStringList& servers)
									{ fServers = servers; }
			const BStringList&	InvalidServers() const
									{ return fInvalidServers; }

			const BString&		Domain() const { return fDomain; }
			void				SetDomain(const char* domain);

	static	bool				IsValidServer(const char* server);
	static	bool				IsValidDomain(const char* domain);

	static	status_t			GetPath(BString& path);
	static	status_t			Read(const char* path, BString& text);
	static	status_t			Write(const char* path, const BString& text);

private:
			bool				fStatic;
			bool				fFromNetServer;
			bool				fIsSearch;
			BStringList			fServers;
			BStringList			fInvalidServers;
			BString				fDomain;
			BStringList			fOtherLines;
};


#endif // RESOLVER_FILE_H

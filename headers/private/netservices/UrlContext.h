/*
 * Copyright 2010-2015 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#ifndef _B_URL_CONTEXT_H_
#define _B_URL_CONTEXT_H_


#include <Certificate.h>
#include <HttpAuthentication.h>
#include <NetworkCookieJar.h>
#include <Referenceable.h>
#include <StringList.h>


namespace BPrivate {

namespace Network {


class BUrlContext: public BReferenceable {
public:
								BUrlContext();
								~BUrlContext();

	// Context modifiers
			void				SetCookieJar(
									const BNetworkCookieJar& cookieJar);
			void				AddAuthentication(const BUrl& url,
									const BHttpAuthentication& authentication);
			void				SetProxy(BString host, uint16 port);
			void				AddCertificateException(const BCertificate& certificate);
									// for any host; prefer the BUrl version
			void				AddCertificateException(const BCertificate& certificate,
									const BUrl& url);

	// Context accessors
			BNetworkCookieJar&	GetCookieJar();
			BHttpAuthentication& GetAuthentication(const BUrl& url);
			bool				UseProxy();
			BString				GetProxyHost();
			uint16				GetProxyPort();
			bool				HasCertificateException(const BCertificate& certificate);
									// for any host; prefer the BUrl version
			bool				HasCertificateException(const BCertificate& certificate,
									const BUrl& url);

private:
			class 				BHttpAuthenticationMap;

			void				_AddCertificateException(
									const BCertificate& certificate,
									const BString& origin);

private:
			BNetworkCookieJar	fCookieJar;
			BHttpAuthenticationMap* fAuthenticationMap;
			typedef BObjectList<const BCertificate, true> BCertificateSet;
			BCertificateSet		fCertificates;
			BStringList			fCertificateOrigins;
									// per certificate: the origin it was
									// accepted for, or empty for any

			BString				fProxyHost;
			uint16				fProxyPort;
};


} // namespace Network

} // namespace BPrivate

#endif // _B_URL_CONTEXT_H_

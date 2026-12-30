/*
 * Copyright 2010-2015 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Christophe Huriaux, c.huriaux@gmail.com
 *		Adrien Destugues, pulkomandy@pulkomandy.tk
 */


#include <UrlContext.h>

#include <stdio.h>

#include <HashMap.h>
#include <HashString.h>

using namespace BPrivate::Network;


// Authentications are kept per protection space: scheme, host and port
// (RFC 9110 section 11.5), then the path (RFC 7617 section 2.2).
static BString
authentication_origin(const BUrl& url)
{
	int port = url.HasPort() ? url.Port()
		: (url.Protocol() == "https" ? 443 : 80);
	BString origin;
	origin.SetToFormat("%s://%s:%d", url.Protocol().String(),
		url.Host().String(), port);
	return origin;
}


class BUrlContext::BHttpAuthenticationMap : public
	SynchronizedHashMap<BPrivate::HashString, BHttpAuthentication*> {};


BUrlContext::BUrlContext()
	:
	fCookieJar(),
	fAuthenticationMap(NULL),
	fCertificates(20),
	fProxyHost(),
	fProxyPort(0)
{
	fAuthenticationMap = new(std::nothrow) BHttpAuthenticationMap();

	// This is the default authentication, used when nothing else is found.
	// The empty string used as a key will match all the domain strings, once
	// we have removed all components.
	fAuthenticationMap->Put(HashString("", 0), new BHttpAuthentication());
}


BUrlContext::~BUrlContext()
{
	BHttpAuthenticationMap::Iterator iterator
		= fAuthenticationMap->GetIterator();
	while (iterator.HasNext())
		delete iterator.Next().value;

	delete fAuthenticationMap;
}


// #pragma mark Context modifiers


void
BUrlContext::SetCookieJar(const BNetworkCookieJar& cookieJar)
{
	fCookieJar = cookieJar;
}


void
BUrlContext::AddAuthentication(const BUrl& url,
	const BHttpAuthentication& authentication)
{
	BString domain = authentication_origin(url);
	domain += url.Path();
	BPrivate::HashString hostHash(domain.String(), domain.Length());

	fAuthenticationMap->Lock();

	BHttpAuthentication* previous = fAuthenticationMap->Get(hostHash);

	if (previous)
		*previous = authentication;
	else {
		BHttpAuthentication* copy
			= new(std::nothrow) BHttpAuthentication(authentication);
		fAuthenticationMap->Put(hostHash, copy);
	}

	fAuthenticationMap->Unlock();
}


void
BUrlContext::SetProxy(BString host, uint16 port)
{
	fProxyHost = host;
	fProxyPort = port;
}


// The origin a certificate exception is bound to: scheme, host and port.
static BString
certificate_origin(const BUrl& url)
{
	if (!url.HasHost() || url.Host().IsEmpty())
		return BString();
	BString host(url.Host());
	host.ToLower();
	int port = url.HasPort() ? url.Port()
		: (url.Protocol() == "https" ? 443 : 80);
	BString origin;
	origin << url.Protocol() << "://" << host << ':' << port;
	return origin;
}


void
BUrlContext::AddCertificateException(const BCertificate& certificate)
{
	_AddCertificateException(certificate, BString());
}


/*!
	Accept \a certificate for the origin (scheme, host and port) of \a url
	only, as browsers do: a certificate accepted for one host must not let
	another host be impersonated with it.
*/
void
BUrlContext::AddCertificateException(const BCertificate& certificate,
	const BUrl& url)
{
	BString origin = certificate_origin(url);
	if (origin.IsEmpty())
		return;
	_AddCertificateException(certificate, origin);
}


// Keeps fCertificates and fCertificateOrigins the same length. The origin
// goes in first: an empty origin means any host, so a certificate must not
// be found before its origin is there.
void
BUrlContext::_AddCertificateException(const BCertificate& certificate,
	const BString& origin)
{
	BCertificate* copy = new(std::nothrow) BCertificate(certificate);
	if (copy == NULL)
		return;
	if (!fCertificateOrigins.Add(origin)) {
		delete copy;
		return;
	}
	if (!fCertificates.AddItem(copy)) {
		fCertificateOrigins.Remove(fCertificateOrigins.CountStrings() - 1);
		delete copy;
	}
}


// #pragma mark Context accessors


BNetworkCookieJar&
BUrlContext::GetCookieJar()
{
	return fCookieJar;
}


BHttpAuthentication&
BUrlContext::GetAuthentication(const BUrl& url)
{
	const BString origin = authentication_origin(url);
	BString path = url.Path();

	// Look for the longest path prefix with an authentication for this
	// origin: "/dir/x", "/dir/", "/dir", "/", then the origin alone (RFC 7617
	// section 2.2: a directory covers the paths below it). Then fall back to
	// the empty one added by the constructor.
	while (true) {
		BString key = origin;
		key += path;
		BHttpAuthentication* authentication
			= fAuthenticationMap->Get(HashString(key.String(), key.Length()));
		if (authentication != NULL)
			return *authentication;
		if (path.IsEmpty())
			break;
		if (path.EndsWith("/"))
			path.Truncate(path.Length() - 1);
		else
			path.Truncate(path.FindLast('/') + 1);
	}

	return *fAuthenticationMap->Get(HashString("", 0));
}


bool
BUrlContext::UseProxy()
{
	return !fProxyHost.IsEmpty();
}


BString
BUrlContext::GetProxyHost()
{
	return fProxyHost;
}


uint16
BUrlContext::GetProxyPort()
{
	return fProxyPort;
}


bool
BUrlContext::HasCertificateException(const BCertificate& certificate)
{
	struct Equals: public UnaryPredicate<const BCertificate> {
		Equals(const BCertificate& itemToMatch)
			:
			fItemToMatch(itemToMatch)
		{
		}

		int operator()(const BCertificate* item) const
		{
			/* Must return 0 if there is a match! */
			return !(*item == fItemToMatch);
		}

		const BCertificate& fItemToMatch;
	} comparator(certificate);

	return fCertificates.FindIf(comparator) != NULL;
}


bool
BUrlContext::HasCertificateException(const BCertificate& certificate,
	const BUrl& url)
{
	BString origin = certificate_origin(url);
	for (int32 i = 0; i < fCertificates.CountItems(); i++) {
		const BString& accepted = fCertificateOrigins.StringAt(i);
		if (*fCertificates.ItemAt(i) == certificate
			&& (accepted.IsEmpty() || accepted == origin))
			return true;
	}
	return false;
}

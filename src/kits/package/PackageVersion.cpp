/*
 * Copyright 2011, Oliver Tappe <zooey@hirschkaefer.de>
 * Distributed under the terms of the MIT License.
 */


#include <package/PackageVersion.h>

#include <ctype.h>
#include <string.h>

#include <package/PackageInfo.h>
#include <package/hpkg/PackageInfoAttributeValue.h>


namespace BPackageKit {


/*
 * CompareVersionPart() is ported from solv_cmp_version_part_haiku() in
 * libsolv 0.3.0 (src/libs/libsolv/solv/evr.c), under libsolv's licence:
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 2007-2009, Novell Inc.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * 3. Neither the name of Novell nor the names of its contributors may
 *    be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT,
 * INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
 * STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING
 * IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */


/*!	Compares two version parts like libsolv's solv_cmp_version_part_haiku(),
	so that the solver installs what this reports as the newest version:
	runs of digits compare as numbers, everything else byte by byte.
*/
static int
CompareVersionPart(const char* a, const char* b)
{
	while (*a != '\0' && *b != '\0') {
		const char* partA = a;
		const char* partB = b;
		while (*a != '\0' && !isdigit((unsigned char)*a))
			a++;
		while (*b != '\0' && !isdigit((unsigned char)*b))
			b++;

		if (partA != a) {
			if (partB == b)
				return 1;
			size_t lengthA = a - partA;
			size_t lengthB = b - partB;
			int diff = strncmp(partA, partB, min_c(lengthA, lengthB));
			if (diff != 0)
				return diff;
			if (lengthA != lengthB)
				return lengthA < lengthB ? -1 : 1;
		} else if (partB != b)
			return -1;

		partA = a;
		partB = b;
		while (isdigit((unsigned char)*a))
			a++;
		while (isdigit((unsigned char)*b))
			b++;
		while (partA + 1 < a && *partA == '0')
			partA++;
		while (partB + 1 < b && *partB == '0')
			partB++;

		size_t lengthA = a - partA;
		size_t lengthB = b - partB;
		if (lengthA != lengthB)
			return lengthA < lengthB ? -1 : 1;
		int diff = strncmp(partA, partB, lengthA);
		if (diff != 0)
			return diff;
	}

	return *a != '\0' ? 1 : *b != '\0' ? -1 : 0;
}



BPackageVersion::BPackageVersion()
	:
	fRevision(0)
{
}


BPackageVersion::BPackageVersion(const BPackageVersionData& data)
{
	SetTo(data.major, data.minor, data.micro, data.preRelease, data.revision);
}


BPackageVersion::BPackageVersion(const BString& versionString,
	bool revisionIsOptional)
{
	SetTo(versionString, revisionIsOptional);
}


BPackageVersion::BPackageVersion(const BString& major, const BString& minor,
	const BString& micro, const BString& preRelease, uint32 revision)
{
	SetTo(major, minor, micro, preRelease, revision);
}


status_t
BPackageVersion::InitCheck() const
{
	return fMajor.Length() > 0 ? B_OK : B_NO_INIT;
}


const BString&
BPackageVersion::Major() const
{
	return fMajor;
}


const BString&
BPackageVersion::Minor() const
{
	return fMinor;
}


const BString&
BPackageVersion::Micro() const
{
	return fMicro;
}


const BString&
BPackageVersion::PreRelease() const
{
	return fPreRelease;
}


uint32
BPackageVersion::Revision() const
{
	return fRevision;
}


//! Joins the parts as ToString() does.
static BString
MainVersion(const BString& major, const BString& minor, const BString& micro)
{
	BString version = major;
	if (minor.Length() > 0) {
		version << '.' << minor;
		if (micro.Length() > 0)
			version << '.' << micro;
	}
	return version;
}


int
BPackageVersion::Compare(const BPackageVersion& other) const
{
	// libsolv compares "major.minor.micro" in one go, separators included
	int diff = CompareVersionPart(
		MainVersion(fMajor, fMinor, fMicro).String(),
		MainVersion(other.fMajor, other.fMinor, other.fMicro).String());
	if (diff != 0)
		return diff;

	// The pre-version works differently: The empty string is greater than any
	// non-empty string (e.g. "R1" is newer than "R1-rc2"). So we catch the
	// empty string cases first.
	if (fPreRelease.IsEmpty()) {
		if (!other.fPreRelease.IsEmpty())
			return 1;
	} else if (other.fPreRelease.IsEmpty()) {
		return -1;
	} else {
		// both are non-null -- compare normally
		diff = CompareVersionPart(fPreRelease.String(),
			other.fPreRelease.String());
		if (diff != 0)
			return diff;
	}

	return (int)fRevision - (int)other.fRevision;
}


BString
BPackageVersion::ToString() const
{
	if (InitCheck() != B_OK)
		return BString();

	BString string = fMajor;

	if (fMinor.Length() > 0) {
		string << '.' << fMinor;
		if (fMicro.Length() > 0)
			string << '.' << fMicro;
	}

	if (!fPreRelease.IsEmpty())
		string << '~' << fPreRelease;

	if (fRevision > 0)
		string << '-' << fRevision;

	return string;
}


void
BPackageVersion::SetTo(const BString& major, const BString& minor,
	const BString& micro, const BString& preRelease, uint32 revision)
{
	fMajor = major;
	fMinor = minor;
	fMicro = micro;
	fPreRelease = preRelease;
	fRevision = revision;

	fMajor.ToLower();
	fMinor.ToLower();
	fMicro.ToLower();
	fPreRelease.ToLower();
}


status_t
BPackageVersion::SetTo(const BString& versionString, bool revisionIsOptional)
{
	Clear();
	return BPackageInfo::ParseVersionString(versionString, revisionIsOptional,
		*this);
}


void
BPackageVersion::Clear()
{
	fMajor.Truncate(0);
	fMinor.Truncate(0);
	fMicro.Truncate(0);
	fPreRelease.Truncate(0);
	fRevision = 0;
}


}	// namespace BPackageKit

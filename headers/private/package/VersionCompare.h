/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef _PACKAGE__PRIVATE__VERSION_COMPARE_H_
#define _PACKAGE__PRIVATE__VERSION_COMPARE_H_


#include <ctype.h>

#include <SupportDefs.h>


// Compares package versions the way libsolv's solv_vercmp_haiku() does, so
// that code outside the solver agrees with what the solver installs. Kernel
// safe: no allocations, no locale.


namespace BPackageKit {
namespace BPrivate {


struct VersionParts {
	const char*	major;
	const char*	minor;
	const char*	micro;
	const char*	preRelease;
	uint32		revision;
};


/*!	Reads "major.minor.micro" as one lowercased string, joined the way
	BPackageVersion::ToString() joins it for the solver.
*/
class VersionStringReader {
public:
	VersionStringReader(const char* major, const char* minor = "",
		const char* micro = "")
	{
		bool hasMinor = minor[0] != '\0';
		fParts[0] = major;
		fParts[1] = hasMinor ? "." : "";
		fParts[2] = minor;
		fParts[3] = hasMinor && micro[0] != '\0' ? "." : "";
		fParts[4] = hasMinor ? micro : "";
		fIndex = 0;
		fNext = major;
		_SkipEmpty();
	}

	int Current() const { return tolower((unsigned char)*fNext); }
	bool IsDigit() const { return isdigit((unsigned char)*fNext); }
	bool IsOther() const { return *fNext != '\0' && !IsDigit(); }

	void Next()
	{
		fNext++;
		_SkipEmpty();
	}

private:
	void _SkipEmpty()
	{
		while (*fNext == '\0' && fIndex < 4)
			fNext = fParts[++fIndex];
	}

	const char*	fParts[5];
	int			fIndex;
	const char*	fNext;
};


/*!	Like libsolv's solv_cmp_version_part_haiku(): runs of digits compare as
	numbers, everything else byte by byte.
*/
static inline int
compare_version_strings(VersionStringReader a, VersionStringReader b)
{
	while (a.Current() != 0 && b.Current() != 0) {
		while (a.IsOther() && b.IsOther()) {
			if (a.Current() != b.Current())
				return a.Current() - b.Current();
			a.Next();
			b.Next();
		}
		if (a.IsOther() || b.IsOther())
			return a.IsOther() ? 1 : -1;

		if (a.IsDigit() != b.IsDigit())
			return a.IsDigit() ? 1 : -1;
		while (a.Current() == '0')
			a.Next();
		while (b.Current() == '0')
			b.Next();
		int diff = 0;
		while (a.IsDigit() && b.IsDigit()) {
			if (diff == 0)
				diff = a.Current() - b.Current();
			a.Next();
			b.Next();
		}
		if (a.IsDigit() || b.IsDigit())
			return a.IsDigit() ? 1 : -1;
		if (diff != 0)
			return diff;
	}

	return a.Current() != 0 ? 1 : b.Current() != 0 ? -1 : 0;
}


static inline int
compare_versions(const VersionParts& a, const VersionParts& b)
{
	int cmp = compare_version_strings(
		VersionStringReader(a.major, a.minor, a.micro),
		VersionStringReader(b.major, b.minor, b.micro));
	if (cmp != 0)
		return cmp;

	// no pre-release is newer than any pre-release
	cmp = (a.preRelease[0] == '\0') - (b.preRelease[0] == '\0');
	if (cmp == 0 && a.preRelease[0] != '\0') {
		cmp = compare_version_strings(VersionStringReader(a.preRelease),
			VersionStringReader(b.preRelease));
	}
	if (cmp != 0)
		return cmp;

	return a.revision == b.revision ? 0 : a.revision < b.revision ? -1 : 1;
}


}	// namespace BPrivate
}	// namespace BPackageKit


#endif	// _PACKAGE__PRIVATE__VERSION_COMPARE_H_

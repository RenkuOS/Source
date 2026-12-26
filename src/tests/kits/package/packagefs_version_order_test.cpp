/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

// Checks that packagefs orders versions (compare_versions(), used for
// package-links dependencies) the same way as the libsolv solver. If they
// disagree, a "requires" the solver considers met can stay unresolved in
// package-links. packagefs gets the version parts as stored in the package,
// not lowercased; the solver gets BPackageVersion::ToString().


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <package/PackageVersion.h>
#include <VersionCompare.h>

extern "C" {
#include <solv/evr.h>
#include <solv/pool.h>
}


using BPackageKit::BPackageVersion;
using namespace BPackageKit::BPrivate;


static const char* kVersions[] = {
	"1-1", "1.0-1", "1.0.0-1", "1_0-1", "1a-1", "1.a-1", "1.A-1",
	"1.0a-1", "1.0A-1", "1.0_1-1", "1.9-1", "1.10-1", "2-1", "10-1",
	"1.0~rc-1", "1.0~rc1-1", "1.0~rc01-1", "1.0~RC1-1", "1.0~rc2-1",
	"1.0~rc10-1", "1.0~rc.1-1", "1.0~rc.2-1", "1.0~rc_1-1", "1.0~rc1.1-1",
	"1.0~rc1_1-1", "1.0~alpha-1", "1.0~Alpha2-1", "1.0~alpha10-1",
	"1.0~beta.1-1", "1.0~beta_1-1", "1.0~beta2-1", "1.0~Beta-1",
	"1.0~pre.1-1", "1.0~pre_1-1", "1.0~a.b-1", "1.0~a_b-1", "1.0~ab-1",
	"1.0~1-1", "1.0~_1-1", "1.0.9-1", "1.0.9.1-1", "1.0.10-1",
	"1.2.3-1", "1.2.03-1", "1.2.3a-1", "1.2.3_a-1", "1.2.3.4-1",
	"1.2.3_4-1", "1.2.3.4a-1", "1.2.3a.4-1", "1.2.3~1-1", "1.2.3~a-1",
	"r1-1", "R1-1", "R1~beta4-1",
	"r1~alpha4_pm_hrev46213-1", "r1~beta4_hrev1-1", "1.0~rc1-2",
	"1.0~rc1-10", "1.0_rc.1-1", "1.0_rc1-1", "2.4a.1-1", "2.4a1-1",
	"2.4a-1", "r.1-1", "r_1-1", "r.a-1", "1a.2-1", "1a2-1",
	"1_.2-1", "1_2-1", "1.2a.3~rc1-1", "1.2a3~rc1-1", "1.0~.1-1",
	"1.0-2", "1.0", "1.0-0", "1.0~rc-2",
};


struct ParsedVersion {
	char			buffer[64];
	VersionParts	parts;
};


//! Splits a version the way BPackageInfo::ParseVersionString() does.
static void
Parse(const char* string, ParsedVersion& version)
{
	char* buffer = version.buffer;
	strlcpy(buffer, string, sizeof(version.buffer));
	VersionParts& parts = version.parts;
	parts.major = buffer;
	parts.minor = parts.micro = parts.preRelease = "";
	parts.revision = 0;

	char* separator = strrchr(buffer, '-');
	if (separator != NULL) {
		*separator = '\0';
		parts.revision = strtoul(separator + 1, NULL, 10);
	}
	separator = strrchr(buffer, '~');
	if (separator != NULL) {
		*separator = '\0';
		parts.preRelease = separator + 1;
	}
	separator = strchr(buffer, '.');
	if (separator != NULL) {
		*separator = '\0';
		parts.minor = separator + 1;
		separator = strchr(separator + 1, '.');
		if (separator != NULL) {
			*separator = '\0';
			parts.micro = separator + 1;
		}
	}
}


static int
Sign(int value)
{
	return value < 0 ? -1 : value > 0 ? 1 : 0;
}


int
main()
{
	Pool* pool = pool_create();
	const int count = sizeof(kVersions) / sizeof(kVersions[0]);
	int checked = 0;
	int failed = 0;

	for (int i = 0; i < count; i++) {
		ParsedVersion a;
		Parse(kVersions[i], a);
		BString solverA = BPackageVersion(kVersions[i]).ToString();
		for (int j = 0; j < count; j++) {
			ParsedVersion b;
			Parse(kVersions[j], b);
			BString solverB = BPackageVersion(kVersions[j]).ToString();
			int packagefs = Sign(compare_versions(a.parts, b.parts));
			int solver = Sign(pool_evrcmp_str(pool, solverA.String(),
				solverB.String(), EVRCMP_COMPARE));
			checked++;
			if (packagefs != solver) {
				printf("DIFF: %s vs %s: packagefs %d, libsolv %d\n",
					kVersions[i], kVersions[j], packagefs, solver);
				failed++;
			}
		}
	}

	pool_free(pool);
	printf("%s: %d of %d ordered pairs disagree\n", failed ? "FAIL" : "PASS",
		failed, checked);
	return failed ? 1 : 0;
}

/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

// Checks that BPackageVersion::Compare() orders versions the same way as
// the libsolv solver (pool_evrcmp_str() with the Haiku disttype). If they
// disagree, pkgman can show one version as the newest and install another.


#include <stdio.h>

#include <package/PackageVersion.h>

extern "C" {
#include <solv/evr.h>
#include <solv/pool.h>
}


using BPackageKit::BPackageVersion;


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
	"1_.2-1", "1_2-1", "1.2a.3~rc1-1", "1.2a3~rc1-1",
};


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
		BPackageVersion a(kVersions[i]);
		if (a.InitCheck() != B_OK) {
			printf("FAIL: can't parse %s\n", kVersions[i]);
			return 1;
		}
		for (int j = 0; j < count; j++) {
			BPackageVersion b(kVersions[j]);
			int kit = Sign(a.Compare(b));
			// the solver gets the versions as ToString() gives them
			int solver = Sign(pool_evrcmp_str(pool, a.ToString().String(),
				b.ToString().String(), EVRCMP_COMPARE));
			checked++;
			if (kit != solver) {
				printf("DIFF: %s vs %s: Compare %d, libsolv %d\n",
					kVersions[i], kVersions[j], kit, solver);
				failed++;
			}
		}
	}

	pool_free(pool);
	printf("%s: %d of %d ordered pairs disagree\n", failed ? "FAIL" : "PASS",
		failed, checked);
	return failed ? 1 : 0;
}

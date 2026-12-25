/* SPDX-License-Identifier: MIT */
/*
 * Built in three variants by test_tls_failed_load.sh: with
 * TLS_FAILED_LOAD_TOUCH_IN_INIT, an initializer uses the TLS variable and
 * records that it ran; with TLS_FAILED_LOAD_MISSING, the module needs a
 * symbol that nothing defines, so loading it fails during relocation.
 */
#include <stdlib.h>

static __thread long sValue = 17;

long
tls_failed_load_read(void)
{
	return sValue;
}

void
tls_failed_load_write(long value)
{
	sValue = value;
}

#ifdef TLS_FAILED_LOAD_TOUCH_IN_INIT
static void __attribute__((constructor))
touch_tls(void)
{
	sValue += 1000;
	setenv("TLS_FAILED_LOAD_INIT_RAN", "1", 1);
}
#endif

#ifdef TLS_FAILED_LOAD_MISSING
extern void tls_failed_load_missing_symbol(void);

void
tls_failed_load_unused(void)
{
	tls_failed_load_missing_symbol();
}
#endif

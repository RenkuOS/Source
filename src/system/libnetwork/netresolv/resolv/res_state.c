/*	$NetBSD: res_state.c,v 1.6 2008/04/28 20:23:02 martin Exp $	*/

/*-
 * Copyright (c) 2004 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * This code is derived from software contributed to The NetBSD Foundation
 * by Christos Zoulas.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE NETBSD FOUNDATION, INC. AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */
 
/* Note to Haiku Developers:
   -------------------------
   This file contains the thread-safe versions of res functions, taken from
   NetBSD's libpthread directory. Do *not* replace it with the legacy
   single-threaded version from NetBSD's netresolv directory.
*/

#include <sys/cdefs.h>
#if defined(LIBC_SCCS) && !defined(lint)
__RCSID("$NetBSD: res_state.c,v 1.6 2008/04/28 20:23:02 martin Exp $");
#endif

#include <sys/types.h>
#include <sys/queue.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <arpa/nameser.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <resolv.h>
#include <netdb.h>

#include <pthread.h>

#include <FindDirectory.h>

struct __res_state _nres
# if defined(__BIND_RES_TEXT)
	= { .retrans = RES_TIMEOUT, }	/*%< Motorola, et al. */
# endif
	;

static SLIST_HEAD(, _res_st) res_list = LIST_HEAD_INITIALIZER(&res_list);

/* Tells one version of resolv.conf from another. All 0 if there is none. */
struct _res_conf {
	dev_t			dev;
	ino_t			ino;
	off_t			size;
	struct timespec	mtime;
};

struct _res_st {
	/* __res_put_state() assumes st_res is the first member. */
	struct __res_state	st_res;
	struct _res_conf	st_conf;	/* what st_res was made from */

	SLIST_ENTRY(_res_st)	st_list;
};

static pthread_mutex_t res_mtx = PTHREAD_MUTEX_INITIALIZER;

res_state __res_state(void);
res_state __res_get_state(void);
res_state __res_get_state_unchecked(void);
void __res_put_state(res_state);

#ifdef RES_STATE_DEBUG
static void
res_state_debug(const char *msg, void *p)
{
	char buf[512];
	pthread_t self = pthread__self();
	int len = snprintf(buf, sizeof(buf), "%p: %s %p\n", self, msg, p);

	(void)write(STDOUT_FILENO, buf, (size_t)len);
}
#else
#define res_state_debug(a, b)
#endif


static void
get_conf(struct _res_conf *conf)
{
	char path[PATH_MAX];
	struct stat st;

	memset(conf, 0, sizeof(*conf));
	if (find_directory(B_SYSTEM_SETTINGS_DIRECTORY, -1, false, path,
			sizeof(path)) != B_OK) {
		return;
	}
	strlcat(path, "/network/resolv.conf", sizeof(path));
	if (stat(path, &st) != 0)
		return;
	conf->dev = st.st_dev;
	conf->ino = st.st_ino;
	conf->size = st.st_size;
	conf->mtime = st.st_mtim;
}


static int
same_conf(const struct _res_conf *a, const struct _res_conf *b)
{
	return a->dev == b->dev && a->ino == b->ino && a->size == b->size
		&& a->mtime.tv_sec == b->mtime.tv_sec
		&& a->mtime.tv_nsec == b->mtime.tv_nsec;
}


static res_state
get_state(int check)
{
	res_state res;
	struct _res_st *st;
	struct _res_conf conf;
	pthread_mutex_lock(&res_mtx);
	st = SLIST_FIRST(&res_list);
	if (st != NULL) {
		SLIST_REMOVE_HEAD(&res_list, st_list);
		pthread_mutex_unlock(&res_mtx);
		res = &st->st_res;
		res_state_debug("checkout from list", st);
	} else {
		pthread_mutex_unlock(&res_mtx);
		st = calloc(1, sizeof(*st));
		if (st == NULL) {
			h_errno = NETDB_INTERNAL;
			return NULL;
		}
		res = &st->st_res;
		res->options = 0;
		res_state_debug("alloc new", res);
	}

	/*
	 * NetBSD watches resolv.conf with a kqueue, in the parts of res_init.c
	 * that we leave out. Look whether it is still the one we have read, or a
	 * running program would never see the DNS servers of a new network or VPN.
	 * This comes before reading it: a change in between is seen next time.
	 */
	if ((res->options & RES_INIT) != 0 && !check)
		return res;
	get_conf(&conf);
	if ((res->options & RES_INIT) == 0 || !same_conf(&conf, &st->st_conf)) {
		/* res_ninit() keeps the old domain if the new file has none. */
		res->defdname[0] = '\0';
		if (res_ninit(res) == -1) {
			h_errno = NETDB_INTERNAL;
			free(st);
			return NULL;
		}
		st->st_conf = conf;
	}
	return res;
}

res_state
__res_get_state(void)
{
	return get_state(1);
}

/*
 * For callers that take a state very often and don't ask a server: this one
 * may come from an older resolv.conf.
 */
res_state
__res_get_state_unchecked(void)
{
	return get_state(0);
}

void
/*ARGSUSED*/
__res_put_state(res_state res)
{
	struct _res_st *st = (struct _res_st *)(void *)res;

	res_state_debug("free", res);
	pthread_mutex_lock(&res_mtx);
	SLIST_INSERT_HEAD(&res_list, st, st_list);
	pthread_mutex_unlock(&res_mtx);
}


/*
 * This is aliased via a macro to _res.
 * This function is not thread safe.
 */
res_state
__res_state(void)
{
	if ((_nres.options & RES_INIT) == 0 && res_ninit(&_nres) == -1) {
		h_errno = NETDB_INTERNAL;
		return NULL;
	}

	return &_nres;
}

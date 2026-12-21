/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef _SYSTEM_OOM_KILLER_DEFS_H
#define _SYSTEM_OOM_KILLER_DEFS_H


#include <OS.h>


// The kernel's OOM killer writes an oom_killer_notification to the port with
// this name, if there is one, for every team it kills. It never waits.
#define OOM_KILLER_PORT_NAME	"oom killer notifications"
#define OOM_KILLER_TEAM_KILLED	'oomk'


struct oom_killer_notification {
	team_id	team;
	int64	committed;	// bytes the team held
	char	name[B_OS_NAME_LENGTH];	// the team's name, its executable's leaf
	char	path[B_PATH_NAME_LENGTH];
		// its executable's absolute path, empty if unknown
};


#endif	/* _SYSTEM_OOM_KILLER_DEFS_H */

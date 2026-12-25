/*
 * Copyright 2013, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Ingo Weinhold <ingo_weinhold@gmx.de>
 */
#ifndef _PACKAGE__PRIVATE__PACKAGES_DIRECTORY_DEFS_H_
#define _PACKAGE__PRIVATE__PACKAGES_DIRECTORY_DEFS_H_


#define PACKAGES_DIRECTORY_ADMIN_DIRECTORY	"administrative"
#define PACKAGES_DIRECTORY_ACTIVATION_FILE	"activated-packages"

// held locked (flock()) by the process that owns a transaction directory
#define PACKAGES_DIRECTORY_TRANSACTION_LOCK_FILE	".lock"



#endif	// _PACKAGE__PRIVATE__PACKAGES_DIRECTORY_DEFS_H_


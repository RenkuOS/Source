/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _UNARCHIVING_PRIVATE_H
#define _UNARCHIVING_PRIVATE_H


class BArchivable;
class BMessage;


namespace BPrivate {
namespace Archiving {


// Whether an object of the managed archive that "archive" is part of has an
// owner: whether one of the objects took it with B_ASSUME_OWNERSHIP or
// BUnarchiver::AssumeOwnership(). Only valid while that archive is being
// unarchived, as in an AllUnarchived() hook.
bool IsOwned(const BMessage* archive, const BArchivable* object);


} // namespace Archiving
} // namespace BPrivate


#endif	// _UNARCHIVING_PRIVATE_H

/*
 * Copyright 2001-2018 Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Jérôme Duval
 *		Axel Dörfler
 *		Jeremy Rand, jrand@magma.ca
 *		John Scipione, jscipione@gmail.com
 */
#ifndef _DESKBAR_PRIVATE_H
#define _DESKBAR_PRIVATE_H


#ifndef kDeskbarSignature
#	define kDeskbarSignature "application/x-vnd.Be-TSKB"
#endif


static const uint32 kMsgIsAlwaysOnTop = 'gtop';
static const uint32 kMsgAlwaysOnTop = 'stop';
static const uint32 kMsgIsAutoRaise = 'grse';
static const uint32 kMsgAutoRaise = 'srse';
static const uint32 kMsgIsAutoHide = 'ghid';
static const uint32 kMsgAutoHide = 'shid';

static const uint32 kMsgAddView = 'icon';
static const uint32 kMsgAddAddOn = 'adon';
static const uint32 kMsgHasItem = 'exst';
static const uint32 kMsgGetItemInfo = 'info';
static const uint32 kMsgCountItems = 'cwnt';
static const uint32 kMsgMaxItemSize = 'mxsz';
static const uint32 kMsgRemoveItem = 'remv';
static const uint32 kMsgLocation = 'gloc';
static const uint32 kMsgIsExpanded = 'gexp';
static const uint32 kMsgSetLocation = 'sloc';
static const uint32 kMsgExpand = 'sexp';

/*
 * Set or replace the custom RGBA32 icon displayed by Deskbar and Switcher for
 * an existing team.
 *
 * Target: kDeskbarSignature ("application/x-vnd.Be-TSKB")
 * Fields (non-"be:" namespace):
 *   "team"   (B_INT32_TYPE, team_id, optional): target team_id; defaults to
 *            message->ReturnAddress().Team() as a convenience when omitted.
 *            Must refer to a team already tracked by Deskbar. Note that Haiku
 *            BMessage IPC does not carry kernel-authenticated sender identity,
 *            so Deskbar cannot verify the sending team (matching Deskbar's
 *            other private IPC messages).
 *   "width"  (B_INT32_TYPE, required): icon width in pixels (1..128).
 *   "height" (B_INT32_TYPE, required): icon height in pixels (1..128).
 *   "rgba"   (B_RAW_TYPE, required): raw B_RGBA32 pixel buffer of exactly
 *            width * height * 4 bytes (BGRA byte order).
 *
 * Producer contract:
 *   The application registers normally via BApplication so the registrar
 *   delivers B_SOME_APP_LAUNCHED with its real team_id and MIME signature.
 *   Because Deskbar learns about newly launched teams asynchronously from the
 *   registrar, producers sending immediately from ReadyToRun() should use a
 *   synchronous SendMessage() and retry briefly if B_ENTRY_NOT_FOUND is
 *   returned.
 *   Because Deskbar groups teams sharing the same signature under a single
 *   BarTeamInfo entry, the custom icon applies to that shared entry until all
 *   teams in the group quit; producers that want a distinct Deskbar entry and
 *   icon per hosted application should register each with a distinct
 *   signature.
 *   Non-square icons are letterboxed (aspect ratio preserved, centered on a
 *   transparent background) when scaled to Deskbar's icon size.
 *
 * Optional reply (B_REPLY):
 *   "error"  (B_INT32_TYPE, status_t): B_OK, B_BAD_VALUE, B_ENTRY_NOT_FOUND,
 *            or B_ERROR.
 */
static const uint32 kMsgSetTeamIcon = 'stti';


#endif	/* _DESKBAR_PRIVATE_H */

/*
 * Copyright 2026, Lionel Touati. All Rights Reserved.
 * SPDX-License-Identifier: MIT
 */
#ifndef AUTOCONFIG_POLICY_H
#define AUTOCONFIG_POLICY_H


#include <stdint.h>


struct InterfaceAutoconfigInput {
	bool sawIPv4;
	bool sawIPv6;
	bool explicitAutoIPv4;
	bool explicitAutoIPv6;
	bool isWireless;
	bool isEthernetOrWireless;
	bool isLoopback;
	bool fromSettings;
};


struct InterfaceAutoconfigDecision {
	bool autoIPv4;
	bool autoIPv6;
	bool needsLooper;
};


inline InterfaceAutoconfigDecision
resolve_interface_autoconfig(const InterfaceAutoconfigInput& input)
{
	InterfaceAutoconfigDecision decision;
	decision.autoIPv4 = input.explicitAutoIPv4;
	decision.autoIPv6 = input.explicitAutoIPv6;

	if (!input.isLoopback) {
		if (!input.sawIPv6)
			decision.autoIPv6 = true;

		// Settings entries for Ethernet/wireless interfaces that only
		// configure IPv6 (or interface options without any IPv4 address
		// block) leave IPv4 unspecified rather than disabled; keep default
		// IPv4 auto-configuration active without affecting tunnels or other
		// manually configured non-LAN interfaces.
		if (input.fromSettings && !input.sawIPv4 && input.isEthernetOrWireless)
			decision.autoIPv4 = true;
	}

	decision.needsLooper = decision.autoIPv4 || decision.autoIPv6
		|| (input.isWireless && !input.isLoopback);
	return decision;
}


static const int64_t kAutoJoinMinTimeout = 60000000LL;
static const int64_t kAutoJoinMaxTimeout = 300000000LL;
static const int64_t kAutoJoinUserTimeout = 120000000LL;
static const int64_t kAutoJoinRescanMinDelay = 1000000LL;
static const int64_t kAutoJoinRescanRetryDelay = 15000000LL;


class AutoJoinState {
public:
	AutoJoinState()
		:
		fJoiningNetwork(false),
		fConfigured(false),
		fJoinStarted(0),
		fJoinTimeout(kAutoJoinMinTimeout),
		fPreviousJoinTimeout(kAutoJoinMinTimeout),
		fSequence(0)
	{
	}

	bool OnScan(int64_t now, bool linkActive, uint32_t& outSequence)
	{
		if (linkActive
			|| (fJoiningNetwork && now - fJoinStarted < fJoinTimeout)) {
			return false;
		}

		fPreviousJoinTimeout = fJoinTimeout;
		if (fJoiningNetwork) {
			int64_t doubled = fJoinTimeout * 2;
			fJoinTimeout = doubled < kAutoJoinMaxTimeout
				? doubled : kAutoJoinMaxTimeout;
		}
		fJoiningNetwork = true;
		fJoinStarted = now;
		fSequence++;
		if (fSequence == 0)
			fSequence = 1;
		outSequence = fSequence;
		return true;
	}

	void OnAutoJoinNotStarted(uint32_t sequence)
	{
		if (!fJoiningNetwork || sequence == 0 || sequence != fSequence)
			return;

		fJoiningNetwork = false;
		fJoinTimeout = fPreviousJoinTimeout;
	}

	void OnUserJoining(int64_t now)
	{
		fSequence++;
		if (fSequence == 0)
			fSequence = 1;
		fJoiningNetwork = true;
		fJoinStarted = now;
		if (fJoinTimeout < kAutoJoinUserTimeout)
			fJoinTimeout = kAutoJoinUserTimeout;
		fPreviousJoinTimeout = fJoinTimeout;
	}

	void OnInterfaceConfigured()
	{
		fConfigured = true;
		fJoinTimeout = kAutoJoinMinTimeout;
		fPreviousJoinTimeout = kAutoJoinMinTimeout;
	}

	void OnLinkUp()
	{
		// Do not bump fSequence here: OnUserJoining() bumps it on manual
		// joins, OnScan() refuses while linked, and keeping fSequence allows
		// OnAutoJoinNotStarted() to clear the lockout if a WPA handshake drops
		// the link before configuration completes.
	}

	void OnLinkDown()
	{
		if (fConfigured)
			fJoiningNetwork = false;
		fConfigured = false;
	}

	void OnInterfaceDown()
	{
		// Unlike a lost link, this also ends a join that is in progress.
		// Keep fSequence, so that a late OnAutoJoinNotStarted() of that join
		// does not match the next one.
		fJoiningNetwork = false;
		fConfigured = false;
		fJoinTimeout = kAutoJoinMinTimeout;
		fPreviousJoinTimeout = kAutoJoinMinTimeout;
	}

	int64_t Timeout() const
	{
		return fJoinTimeout;
	}

	int64_t NextRescanDelay(int64_t now, bool linkActive) const
	{
		if (linkActive)
			return -1;

		if (fJoiningNetwork) {
			int64_t elapsed = now > fJoinStarted ? now - fJoinStarted : 0;
			if (elapsed < fJoinTimeout) {
				int64_t remaining = fJoinTimeout - elapsed;
				return remaining > kAutoJoinRescanMinDelay
					? remaining : kAutoJoinRescanMinDelay;
			}
		}

		return kAutoJoinRescanRetryDelay;
	}

private:
	bool		fJoiningNetwork;
	bool		fConfigured;
	int64_t		fJoinStarted;
	int64_t		fJoinTimeout;
	int64_t		fPreviousJoinTimeout;
	uint32_t	fSequence;
};


enum DhcpPolicyState {
	kDhcpStateInit = 0,
	kDhcpStateSelecting,
	kDhcpStateInitReboot,
	kDhcpStateRebooting,
	kDhcpStateRequesting,
	kDhcpStateBound,
	kDhcpStateRenewing,
	kDhcpStateRebinding
};


inline int64_t
dhcp_state_max_time(DhcpPolicyState state, int64_t requestTime,
	int64_t rebindingTime, int64_t leaseTime)
{
	static const int64_t kRebootingWindow = 4000000LL;
	static const int64_t kMaxTimeout = 64000000LL;

	if (state == kDhcpStateRenewing)
		return rebindingTime;
	if (state == kDhcpStateRebinding)
		return leaseTime;
	if (state == kDhcpStateRebooting)
		return requestTime + kRebootingWindow;
	if (state == kDhcpStateSelecting || state == kDhcpStateRequesting)
		return requestTime + kMaxTimeout;
	return -1;
}


/*!	Turns the times a DHCP server sent, in microseconds since the request, into
	the points in time to renew, rebind and give up the lease. A time of 0 means
	that the server didn't send it.
*/
inline void
dhcp_lease_times(int64_t requestTime, int64_t& leaseTime, int64_t& renewalTime,
	int64_t& rebindingTime)
{
	if (leaseTime == 0)
		leaseTime = 60 * 1000000LL;

	// RFC 2131, section 4.4.5: the defaults, also for times out of order
	if (rebindingTime == 0 || rebindingTime > leaseTime)
		rebindingTime = leaseTime * 7 / 8;
	if (renewalTime == 0 || renewalTime > rebindingTime)
		renewalTime = leaseTime / 2 < rebindingTime
			? leaseTime / 2 : rebindingTime;

	leaseTime += requestTime;
	renewalTime += requestTime;
	rebindingTime += requestTime;
}


inline DhcpPolicyState
dhcp_rebooting_timed_out_next_state(DhcpPolicyState state)
{
	// Only a client that is renewing its lease has an address to rebind.
	return state == kDhcpStateRenewing ? kDhcpStateRebinding : kDhcpStateInit;
}


#endif	// AUTOCONFIG_POLICY_H

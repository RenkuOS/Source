/*
 * Copyright 2026, Lionel Touati. All Rights Reserved.
 * SPDX-License-Identifier: MIT
 *
 * Host unit tests for net_server autoconfiguration policy and Wi-Fi auto-join
 * state transitions. Build & run with:
 *   c++ -std=c++98 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -I../../../servers/net AutoconfigPolicyTest.cpp \
 *       -o /tmp/autoconfig_policy_test && /tmp/autoconfig_policy_test
 */

#include <stdio.h>
#include <stdlib.h>

#include "AutoconfigPolicy.h"


static int sFailures = 0;

#define CHECK(cond) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			sFailures++; \
		} \
	} while (0)


static void
test_settings_ipv6_only_keeps_ipv4_autoconfig()
{
	// Reproduces /boot/system/settings/network/interfaces containing only
	// "address inet6" (IPv6 disabled, IPv4 omitted).
	InterfaceAutoconfigInput input;
	input.sawIPv4 = false;
	input.sawIPv6 = true;
	input.explicitAutoIPv4 = false;
	input.explicitAutoIPv6 = false;
	input.isWireless = true;
	input.isEthernetOrWireless = true;
	input.isLoopback = false;
	input.fromSettings = true;

	InterfaceAutoconfigDecision d = resolve_interface_autoconfig(input);
	CHECK(d.autoIPv4 == true);
	CHECK(d.autoIPv6 == false);
	CHECK(d.needsLooper == true);

	// Same with IPv6 auto_config enabled and IPv4 omitted from settings.
	input.explicitAutoIPv6 = true;
	d = resolve_interface_autoconfig(input);
	CHECK(d.autoIPv4 == true);
	CHECK(d.autoIPv6 == true);
	CHECK(d.needsLooper == true);

	// Non-Ethernet/non-wireless interface (e.g. IPv6-only tunnel) must NOT
	// implicitly enable IPv4 DHCP when inet is omitted from settings.
	input.isWireless = false;
	input.isEthernetOrWireless = false;
	d = resolve_interface_autoconfig(input);
	CHECK(d.autoIPv4 == false);
	CHECK(d.autoIPv6 == true);
	CHECK(d.needsLooper == true);
}


static void
test_explicit_disabled_ipv4_is_respected()
{
	// Both families present in settings: IPv4 explicitly disabled, IPv6 auto.
	InterfaceAutoconfigInput input;
	input.sawIPv4 = true;
	input.sawIPv6 = true;
	input.explicitAutoIPv4 = false;
	input.explicitAutoIPv6 = true;
	input.isWireless = true;
	input.isEthernetOrWireless = true;
	input.isLoopback = false;
	input.fromSettings = true;

	InterfaceAutoconfigDecision d = resolve_interface_autoconfig(input);
	CHECK(d.autoIPv4 == false);
	CHECK(d.autoIPv6 == true);
	CHECK(d.needsLooper == true);
}


static void
test_wireless_static_ipv4_disabled_ipv6_still_runs_looper()
{
	// Static IPv4 + disabled IPv6 on Wi-Fi still needs AutoconfigLooper to
	// handle B_NETWORK_WLAN_SCANNED auto-join without running DHCP or SLAAC.
	InterfaceAutoconfigInput input;
	input.sawIPv4 = true;
	input.sawIPv6 = true;
	input.explicitAutoIPv4 = false;
	input.explicitAutoIPv6 = false;
	input.isWireless = true;
	input.isEthernetOrWireless = true;
	input.isLoopback = false;
	input.fromSettings = true;

	InterfaceAutoconfigDecision d = resolve_interface_autoconfig(input);
	CHECK(d.autoIPv4 == false);
	CHECK(d.autoIPv6 == false);
	CHECK(d.needsLooper == true);

	// Wired static IPv4 + disabled IPv6 does not need a looper.
	input.isWireless = false;
	d = resolve_interface_autoconfig(input);
	CHECK(d.autoIPv4 == false);
	CHECK(d.autoIPv6 == false);
	CHECK(d.needsLooper == false);
}


static void
test_direct_ipv6_only_autoconfig_and_loopback()
{
	// Direct "ifconfig <dev> inet6 auto-config" (not from settings) must not
	// silently enable IPv4 DHCP.
	InterfaceAutoconfigInput input;
	input.sawIPv4 = false;
	input.sawIPv6 = true;
	input.explicitAutoIPv4 = false;
	input.explicitAutoIPv6 = true;
	input.isWireless = false;
	input.isEthernetOrWireless = true;
	input.isLoopback = false;
	input.fromSettings = false;

	InterfaceAutoconfigDecision d = resolve_interface_autoconfig(input);
	CHECK(d.autoIPv4 == false);
	CHECK(d.autoIPv6 == true);
	CHECK(d.needsLooper == true);

	// Loopback with 127.0.0.1 + ::1 never auto-configures.
	input.sawIPv4 = true;
	input.sawIPv6 = true;
	input.explicitAutoIPv4 = false;
	input.explicitAutoIPv6 = false;
	input.isEthernetOrWireless = false;
	input.isLoopback = true;
	input.fromSettings = false;

	d = resolve_interface_autoconfig(input);
	CHECK(d.autoIPv4 == false);
	CHECK(d.autoIPv6 == false);
	CHECK(d.needsLooper == false);
}


static void
test_static_ipv4_omitted_ipv6_keeps_ipv6_autoconfig()
{
	// Existing settings files that only specify static IPv4 retain IPv6 SLAAC.
	InterfaceAutoconfigInput input;
	input.sawIPv4 = true;
	input.sawIPv6 = false;
	input.explicitAutoIPv4 = false;
	input.explicitAutoIPv6 = false;
	input.isWireless = false;
	input.isEthernetOrWireless = true;
	input.isLoopback = false;
	input.fromSettings = true;

	InterfaceAutoconfigDecision d = resolve_interface_autoconfig(input);
	CHECK(d.autoIPv4 == false);
	CHECK(d.autoIPv6 == true);
	CHECK(d.needsLooper == true);
}


static void
test_autojoin_not_started_clears_lockout_without_backoff()
{
	const int64_t kSec = 1000000LL;
	AutoJoinState state;
	uint32_t seq1 = 0;
	uint32_t seq2 = 0;

	// First scan at t=7s starts an auto-join check.
	CHECK(state.OnScan(7 * kSec, false, seq1) == true);
	CHECK(seq1 != 0);

	// While in flight, another scan 1s later is suppressed.
	CHECK(state.OnScan(8 * kSec, false, seq2) == false);

	// NetServer reports no saved AP was found (B_ENTRY_NOT_FOUND): lockout clears
	// immediately and timeout does NOT double.
	state.OnAutoJoinNotStarted(seq1);
	CHECK(state.Timeout() == kAutoJoinMinTimeout);

	// Next scan 7s later retries immediately instead of stalling 60s!
	CHECK(state.OnScan(14 * kSec, false, seq2) == true);
	CHECK(seq2 != seq1);
	CHECK(state.Timeout() == kAutoJoinMinTimeout);
}


static void
test_autojoin_real_join_timeout_and_backoff_preserved()
{
	const int64_t kSec = 1000000LL;
	AutoJoinState state;
	uint32_t seq = 0;

	// Real join started (NetServer does NOT send NotStarted).
	CHECK(state.OnScan(10 * kSec, false, seq) == true);
	// Blocked for the full 60s window.
	CHECK(state.OnScan(69 * kSec, false, seq) == false);
	// At 70s (60s elapsed), retries and doubles timeout to 120s.
	CHECK(state.OnScan(70 * kSec, false, seq) == true);
	CHECK(state.Timeout() == 120 * kSec);

	// If that retry had no AP in scan (NotStarted), timeout rolls back to 60s.
	state.OnAutoJoinNotStarted(seq);
	CHECK(state.Timeout() == 60 * kSec);
}


static void
test_autojoin_stale_not_started_ignored_after_user_join_or_link_up()
{
	const int64_t kSec = 1000000LL;
	AutoJoinState state;
	uint32_t seq1 = 0;
	uint32_t seq2 = 0;

	CHECK(state.OnScan(10 * kSec, false, seq1) == true);

	// User manually joins before the stale NotStarted arrives.
	state.OnUserJoining(11 * kSec);
	state.OnAutoJoinNotStarted(seq1);

	// User join lockout (120s) must still be active!
	CHECK(state.OnScan(20 * kSec, false, seq2) == false);

	// Once configured and link drops, auto-join re-enables immediately.
	state.OnLinkUp();
	state.OnInterfaceConfigured();
	CHECK(state.Timeout() == kAutoJoinMinTimeout);
	state.OnLinkDown();
	CHECK(state.OnScan(25 * kSec, false, seq2) == true);

	// If link comes up transiently (e.g. association succeeds) then drops before
	// OnInterfaceConfigured() because WPA handshake fails, OnAutoJoinNotStarted
	// with that attempt's sequence still clears the 60s lockout.
	state.OnLinkUp();
	state.OnLinkDown();
	state.OnAutoJoinNotStarted(seq2);
	CHECK(state.OnScan(26 * kSec, false, seq1) == true);

	// Taking the interface down ends a join, also one of the user, and the
	// next one starts right away when it is up again.
	CHECK(state.OnScan(27 * kSec, false, seq2) == false);
	state.OnInterfaceDown();
	CHECK(state.Timeout() == kAutoJoinMinTimeout);
	CHECK(state.OnScan(28 * kSec, false, seq2) == true);
	CHECK(seq2 != seq1);

	// The late answer to the join from before must not end the new one.
	state.OnAutoJoinNotStarted(seq1);
	CHECK(state.OnScan(29 * kSec, false, seq1) == false);

	state.OnUserJoining(30 * kSec);
	state.OnInterfaceDown();
	CHECK(state.Timeout() == kAutoJoinMinTimeout);
	CHECK(state.OnScan(31 * kSec, false, seq1) == true);
}


static void
test_dhcp_rebooting_timeout_policy()
{
	const int64_t kSec = 1000000LL;
	const int64_t kReqTime = 100 * kSec;

	// REBOOTING gets a 4-second retry window (covers WPA2 PTK install race)
	// instead of expiring immediately on the first 250ms timeout.
	int64_t maxTime = dhcp_state_max_time(kDhcpStateRebooting, kReqTime, 0, 0);
	CHECK(maxTime == kReqTime + 4 * kSec);
	CHECK(dhcp_rebooting_timed_out_next_state(kDhcpStateRebooting)
		== kDhcpStateInit);

	// REBINDING also falls back to INIT; RENEWING escalates to REBINDING.
	CHECK(dhcp_rebooting_timed_out_next_state(kDhcpStateRebinding)
		== kDhcpStateInit);
	CHECK(dhcp_rebooting_timed_out_next_state(kDhcpStateRenewing)
		== kDhcpStateRebinding);

	// SELECTING and REQUESTING have no address yet, so they start over.
	CHECK(dhcp_rebooting_timed_out_next_state(kDhcpStateSelecting)
		== kDhcpStateInit);
	CHECK(dhcp_rebooting_timed_out_next_state(kDhcpStateRequesting)
		== kDhcpStateInit);
}


static void
test_autojoin_rescan_delay_prevents_init_stall()
{
	const int64_t kSec = 1000000LL;
	AutoJoinState state;
	uint32_t seq = 0;

	// While linked, no rescan timer should be armed.
	CHECK(state.NextRescanDelay(10 * kSec, true) == -1);

	// Disconnected and not currently joining: schedule retry rescan.
	CHECK(state.NextRescanDelay(10 * kSec, false)
		== kAutoJoinRescanRetryDelay);

	// Once a join starts at t=10s (60s timeout), rescan waits for the
	// remaining join window so we don't disrupt an in-flight handshake.
	CHECK(state.OnScan(10 * kSec, false, seq) == true);
	CHECK(state.NextRescanDelay(10 * kSec, false) == 60 * kSec);
	CHECK(state.NextRescanDelay(25 * kSec, false) == 45 * kSec);
	// Clock skew (now < fJoinStarted) clamps to fJoinTimeout; tiny remaining
	// windows clamp up to kAutoJoinRescanMinDelay (1s) to avoid tight loops.
	CHECK(state.NextRescanDelay(5 * kSec, false) == 60 * kSec);
	CHECK(state.NextRescanDelay(70 * kSec - 100, false)
		== kAutoJoinRescanMinDelay);

	// Once the join window has elapsed (VAP left stuck in INIT after a
	// failed/deauthed join), NextRescanDelay returns a bounded retry delay
	// (never <= 0) so AutoconfigLooper triggers device.Scan(false).
	CHECK(state.NextRescanDelay(70 * kSec, false)
		== kAutoJoinRescanRetryDelay);
	CHECK(state.NextRescanDelay(100 * kSec, false)
		== kAutoJoinRescanRetryDelay);

	// After a user-initiated join, rescan respects the 120s user lockout.
	state.OnUserJoining(100 * kSec);
	CHECK(state.NextRescanDelay(100 * kSec, false) == 120 * kSec);
	CHECK(state.NextRescanDelay(150 * kSec, false) == 70 * kSec);

	// On link up + configured + later link down, retry rescan arms quickly.
	state.OnLinkUp();
	state.OnInterfaceConfigured();
	CHECK(state.NextRescanDelay(160 * kSec, true) == -1);
	state.OnLinkDown();
	CHECK(state.NextRescanDelay(161 * kSec, false)
		== kAutoJoinRescanRetryDelay);
}


static void
test_dhcp_lease_times()
{
	const int64_t kSec = 1000000LL;

	// Without times from the server: 1/2 and 7/8 of the lease, for every lease
	for (int64_t requested = 20 * kSec; requested < 10000 * kSec;
			requested += 1800 * kSec) {
		int64_t lease = 3600 * kSec;
		int64_t renewal = 0;
		int64_t rebinding = 0;
		dhcp_lease_times(requested, lease, renewal, rebinding);
		CHECK(renewal == requested + 1800 * kSec);
		CHECK(rebinding == requested + 3150 * kSec);
		CHECK(lease == requested + 3600 * kSec);
	}

	// The server's own times
	int64_t lease = 1000 * kSec;
	int64_t renewal = 100 * kSec;
	int64_t rebinding = 200 * kSec;
	dhcp_lease_times(kSec, lease, renewal, rebinding);
	CHECK(renewal == 101 * kSec);
	CHECK(rebinding == 201 * kSec);
	CHECK(lease == 1001 * kSec);

	// Times past the end of the lease
	lease = 100 * kSec;
	renewal = 500 * kSec;
	rebinding = 600 * kSec;
	dhcp_lease_times(0, lease, renewal, rebinding);
	CHECK(renewal == 50 * kSec);
	CHECK(rebinding == 87500000LL);
	CHECK(lease == 100 * kSec);
}


int
main()
{
	test_settings_ipv6_only_keeps_ipv4_autoconfig();
	test_explicit_disabled_ipv4_is_respected();
	test_wireless_static_ipv4_disabled_ipv6_still_runs_looper();
	test_direct_ipv6_only_autoconfig_and_loopback();
	test_static_ipv4_omitted_ipv6_keeps_ipv6_autoconfig();
	test_autojoin_not_started_clears_lockout_without_backoff();
	test_autojoin_real_join_timeout_and_backoff_preserved();
	test_autojoin_stale_not_started_ignored_after_user_join_or_link_up();
	test_dhcp_rebooting_timeout_policy();
	test_autojoin_rescan_delay_prevents_init_stall();
	test_dhcp_lease_times();

	if (sFailures > 0) {
		fprintf(stderr, "AutoconfigPolicyTest: %d failure(s)\n", sFailures);
		return 1;
	}
	printf("AutoconfigPolicyTest: all tests passed\n");
	return 0;
}

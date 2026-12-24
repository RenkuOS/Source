/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Drives a status LED (/dev/misc/status_led, the green LED of the Milk-V
	Mars) by hand, or makes it show what the system does:
		network		a flash whenever packets are sent or received
		cpufreq		blinks faster the higher the CPU frequency, and quickly
					when the CPU is hot enough to be slowed down
*/


#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <sys/sockio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <Drivers.h>
#include <OS.h>


static const char* kLedPath = "/dev/misc/status_led";
static const char* kThermalPath = "/dev/power/jh7110_thermal/0";

static const bigtime_t kNetworkInterval = 50000;
static const bigtime_t kInterfaceRescan = 5000000;
static const bigtime_t kCPUFreqInterval = 500000;

// the blink period at the highest frequency; lower frequencies blink slower
static const int32 kFastestPeriod = 250;
static const int32 kHotPeriod = 60;
// jh7110_cpufreq slows the CPU down from 65 degrees Celsius
static const uint32 kHotTemperature = 650;

// the interface of the thermal drivers (pch_thermal, jh7110_thermal)
enum {
	drvOpGetThermalType = B_DEVICE_OP_CODES_END + 10001,
};

struct thermal_type {
	uint32	critical_temp;	// in 1/10 C
	uint32	current_temp;
	uint32	hot_temp;
};


static int sLed = -1;


static bool
send_command(const char* command)
{
	ssize_t length = strlen(command);
	if (write(sLed, command, length) != length) {
		fprintf(stderr, "statusled: \"%s\": %s\n", command, strerror(errno));
		return false;
	}
	return true;
}


/*!	Adds up the packets of all interfaces but the loopback ones. */
static uint64
count_packets(int socket)
{
	static struct if_nameindex* sInterfaces = NULL;
	static bigtime_t sLastScan = 0;

	if (sInterfaces == NULL || system_time() - sLastScan > kInterfaceRescan) {
		if (sInterfaces != NULL)
			if_freenameindex(sInterfaces);
		sInterfaces = if_nameindex();
		sLastScan = system_time();
	}
	if (sInterfaces == NULL)
		return 0;

	uint64 packets = 0;
	for (struct if_nameindex* interface = sInterfaces;
			interface->if_index != 0; interface++) {
		struct ifreq request;
		memset(&request, 0, sizeof(request));
		strlcpy(request.ifr_name, interface->if_name, IF_NAMESIZE);

		if (ioctl(socket, SIOCGIFFLAGS, &request, sizeof(request)) < 0
			|| (request.ifr_flags & IFF_LOOPBACK) != 0) {
			continue;
		}
		if (ioctl(socket, SIOCGIFSTATS, &request, sizeof(request)) < 0)
			continue;

		packets += request.ifr_stats.receive.packets
			+ request.ifr_stats.send.packets;
	}
	return packets;
}


static int
show_network()
{
	int socket = ::socket(AF_INET, SOCK_DGRAM, 0);
	if (socket < 0) {
		fprintf(stderr, "statusled: no socket: %s\n", strerror(errno));
		return 1;
	}

	if (!send_command("off"))
		return 1;

	uint64 last = count_packets(socket);
	while (true) {
		snooze(kNetworkInterval);
		uint64 packets = count_packets(socket);
		if (packets != last && !send_command("flash"))
			return 1;
		last = packets;
	}
}


static uint32
cpu_megahertz()
{
	cpu_info info;
	if (get_cpu_info(0, 1, &info) != B_OK)
		return 0;
	return info.current_frequency / 1000000;
}


static uint32
highest_megahertz()
{
	uint32 count = 0;
	if (get_cpu_topology_info(NULL, &count) != B_OK || count == 0)
		return 0;

	cpu_topology_node_info* nodes = new cpu_topology_node_info[count];
	uint32 highest = 0;
	if (get_cpu_topology_info(nodes, &count) == B_OK) {
		for (uint32 i = 0; i < count; i++) {
			if (nodes[i].type != B_TOPOLOGY_CORE)
				continue;
			uint32 megahertz = nodes[i].data.core.default_frequency / 1000000;
			if (megahertz > highest)
				highest = megahertz;
		}
	}
	delete[] nodes;
	return highest;
}


/*!	Returns the temperature in tenths of a degree Celsius, or 0. */
static uint32
temperature(int thermal)
{
	thermal_type type;
	if (thermal < 0
		|| ioctl(thermal, drvOpGetThermalType, &type, sizeof(type)) != 0) {
		return 0;
	}
	return type.current_temp;
}


static int
show_cpufreq()
{
	int thermal = open(kThermalPath, O_RDONLY);

	int32 lastPeriod = -1;
	uint32 highest = 0;
	while (true) {
		uint32 megahertz = cpu_megahertz();
		if (megahertz > highest)
			highest = megahertz;
		uint32 fastest = max_c(highest, highest_megahertz());

		int32 period;
		if (temperature(thermal) >= kHotTemperature)
			period = kHotPeriod;
		else if (megahertz == 0 || fastest == 0)
			period = kFastestPeriod;
		else
			period = kFastestPeriod * fastest / megahertz;

		// small changes of the measured frequency do not matter
		if (lastPeriod < 0 || abs(period - lastPeriod) > lastPeriod / 10) {
			char command[32];
			snprintf(command, sizeof(command), "blink %" B_PRId32, period);
			if (!send_command(command))
				return 1;
			lastPeriod = period;
		}

		snooze(kCPUFreqInterval);
	}
}


static void
usage()
{
	fprintf(stderr, "usage: statusled [on | off | flash | blink <ms> | "
		"network | cpufreq]\n"
		"  network   flash on network traffic\n"
		"  cpufreq   blink faster the higher the CPU frequency, quickly when "
		"hot\n"
		"Without arguments the LED state is shown. network and cpufreq run "
		"until\nthey are stopped.\n");
}


int
main(int argc, char** argv)
{
	if (argc > 3 || (argc > 1 && (strcmp(argv[1], "-h") == 0
			|| strcmp(argv[1], "--help") == 0))) {
		usage();
		return argc > 3 ? 1 : 0;
	}

	sLed = open(kLedPath, argc > 1 ? O_RDWR : O_RDONLY);
	if (sLed < 0) {
		fprintf(stderr, "statusled: %s: %s\n", kLedPath, strerror(errno));
		return 1;
	}

	if (argc == 1) {
		char state[64];
		ssize_t length = read(sLed, state, sizeof(state) - 1);
		if (length < 0)
			return 1;
		state[length] = '\0';
		printf("%s", state);
		return 0;
	}

	if (strcmp(argv[1], "network") == 0 && argc == 2)
		return show_network();
	if (strcmp(argv[1], "cpufreq") == 0 && argc == 2)
		return show_cpufreq();

	char command[32];
	if (argc == 3)
		snprintf(command, sizeof(command), "%s %s", argv[1], argv[2]);
	else
		strlcpy(command, argv[1], sizeof(command));
	if (!send_command(command)) {
		usage();
		return 1;
	}
	return 0;
}

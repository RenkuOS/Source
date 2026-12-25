/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright 2026 RenkuOS contributors.
 */

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <NetworkAddress.h>
#include <NetworkInterface.h>
#include <NetworkRoute.h>
#include <NetworkRoster.h>
#include <OS.h>

#include <net/if.h>
#include <sys/socket.h>


static const char* kDefaultInterface = "tun/1";
static const char* kDefaultWireGuardGo = "/bin/wireguard-go";
static const char* kDefaultWg = "/bin/wg";
static const char* kUAPISocketDirectory = "/boot/system/var/run/wireguard";

static volatile sig_atomic_t sTerminate = 0;


static void
handle_termination_signal(int signal)
{
	sTerminate = signal;
}


static void
usage(const char* program)
{
	fprintf(stderr,
		"usage: %s [--interface <tun/N>] [--wireguard-go <path>] "
			"[--wg <path>] <config>\n"
		"\n"
		"Prepares a TUN interface, launches the wireguard-go userspace\n"
		"daemon, applies the WireGuard configuration with wg(8), assigns\n"
		"the [Interface] addresses of a wg-quick style configuration file,\n"
		"forwards termination signals, and removes the interface again if\n"
		"this launcher created it.\n"
		"\n"
		"The interface addresses are configured, and static routes for\n"
		"the peers' AllowedIPs entries are installed through the tunnel\n"
		"interface. DNS settings, policy routing, and full-tunnel\n"
		"redirections (AllowedIPs = 0.0.0.0/0 or ::/0) are outside the\n"
		"scope of this launcher and are skipped with a warning.\n",
		program);
}


static status_t
create_interface(const char* name)
{
	BNetworkInterface interface(name);
	if (interface.Exists())
		return B_FILE_EXISTS;

	return BNetworkRoster::Default().AddInterface(interface);
}


static void
remove_interface(const char* name)
{
	status_t status = BNetworkRoster::Default().RemoveInterface(name);
	if (status != B_OK) {
		fprintf(stderr, "wireguard_client: could not remove %s: %s\n", name,
			strerror(status));
	}
}


static char*
trim(char* text)
{
	while (isspace((unsigned char)*text))
		text++;
	char* end = text + strlen(text);
	while (end > text && isspace((unsigned char)end[-1]))
		*--end = '\0';
	return text;
}


/*!	Parses one CIDR notation (for example "10.0.0.2/24" or "fd00::2/64")
	into an interface address with a network mask, and adds it to the
	interface.
*/
static status_t
add_cidr_address(BNetworkInterface& interface, const char* cidr)
{
	char buffer[128];
	if (strlcpy(buffer, cidr, sizeof(buffer)) >= sizeof(buffer))
		return B_BAD_VALUE;

	BNetworkAddress address;

	char* slash = strchr(buffer, '/');
	unsigned long prefix;
	if (slash == NULL) {
		// a bare address is a host route: /32 or /128 depending on family
		if (address.SetTo(buffer) != B_OK)
			return B_BAD_VALUE;
		prefix = address.Family() == AF_INET6 ? 128 : 32;
	} else {
		*slash++ = '\0';
		char* end = NULL;
		prefix = strtoul(slash, &end, 10);
		if (end == slash || *end != '\0')
			return B_BAD_VALUE;
		if (address.SetTo(buffer) != B_OK)
			return B_BAD_VALUE;
	}

	int family = address.Family();
	unsigned bits;
	switch (family) {
		case AF_INET:
			bits = 32;
			break;
		case AF_INET6:
			bits = 128;
			break;
		default:
			return B_BAD_VALUE;
	}
	if (prefix > bits)
		return B_BAD_VALUE;

	sockaddr_storage maskStorage;
	memset(&maskStorage, 0, sizeof(maskStorage));
	uint8* maskBytes;
	if (family == AF_INET) {
		sockaddr_in& mask = (sockaddr_in&)maskStorage;
		mask.sin_family = AF_INET;
		mask.sin_len = sizeof(sockaddr_in);
		maskBytes = (uint8*)&mask.sin_addr;
	} else {
		sockaddr_in6& mask = (sockaddr_in6&)maskStorage;
		mask.sin6_family = AF_INET6;
		mask.sin6_len = sizeof(sockaddr_in6);
		maskBytes = (uint8*)&mask.sin6_addr;
	}
	for (unsigned index = 0; index < bits / 8; index++) {
		if (prefix >= 8)
			maskBytes[index] = 0xff;
		else if (prefix > 0)
			maskBytes[index] = (uint8)(0xff << (8 - prefix));
		if (prefix >= 8)
			prefix -= 8;
		else
			prefix = 0;
	}

	BNetworkInterfaceAddress interfaceAddress;
	interfaceAddress.SetAddress(address);
	interfaceAddress.SetMask(BNetworkAddress((const sockaddr&)maskStorage));

	status_t status = interface.AddAddress(interfaceAddress);
	if (status != B_OK) {
		fprintf(stderr, "wireguard_client: could not assign %s to %s: %s\n",
			cidr, interface.Name(), strerror(status));
	}
	return status;
}


/*!	Parses one CIDR notation into a destination network address and a
	netmask, for installing routes. Returns B_BAD_VALUE for anything
	that is not a plain IPv4/IPv6 prefix.
*/
static status_t
parse_cidr_route(const char* cidr, BNetworkAddress& network,
	BNetworkAddress& mask, unsigned& prefix, bool& isHost)
{
	char buffer[128];
	if (strlcpy(buffer, cidr, sizeof(buffer)) >= sizeof(buffer))
		return B_BAD_VALUE;

	BNetworkAddress address;
	char* slash = strchr(buffer, '/');
	unsigned long parsed;
	if (slash == NULL) {
		if (address.SetTo(buffer) != B_OK)
			return B_BAD_VALUE;
		parsed = address.Family() == AF_INET6 ? 128 : 32;
	} else {
		*slash++ = '\0';
		char* end = NULL;
		parsed = strtoul(slash, &end, 10);
		if (end == slash || *end != '\0')
			return B_BAD_VALUE;
		if (address.SetTo(buffer) != B_OK)
			return B_BAD_VALUE;
	}

	int family = address.Family();
	unsigned bits;
	switch (family) {
		case AF_INET:
			bits = 32;
			break;
		case AF_INET6:
			bits = 128;
			break;
		default:
			return B_BAD_VALUE;
	}
	if (parsed > bits)
		return B_BAD_VALUE;
	prefix = parsed;
	isHost = prefix == bits;

	if (mask.SetToMask(family, prefix) != B_OK)
		return B_BAD_VALUE;

	// normalize the destination to the network address: masking the
	// address bytes with the just-built netmask
	sockaddr_storage networkStorage;
	memcpy(&networkStorage, &address.SockAddr(), address.Length());
	const uint8* maskBytes;
	uint8* networkBytes;
	if (family == AF_INET) {
		maskBytes = (const uint8*)&((const sockaddr_in&)mask.SockAddr()).sin_addr;
		networkBytes = (uint8*)&((sockaddr_in&)networkStorage).sin_addr;
	} else {
		maskBytes = (const uint8*)&((const sockaddr_in6&)mask.SockAddr()).sin6_addr;
		networkBytes = (uint8*)&((sockaddr_in6&)networkStorage).sin6_addr;
	}
	for (unsigned index = 0; index < bits / 8; index++)
		networkBytes[index] &= maskBytes[index];
	network.SetTo((const sockaddr&)networkStorage);
	return B_OK;
}


/*!	Installs the routes of the [Peer] AllowedIPs entries through the
	tunnel interface, the part of wg-quick behavior a tunnel client is
	expected to provide: without them, traffic to networks behind the
	tunnel is not routed into it at all and bypasses the encryption.
	Default-route entries (prefix 0) are skipped with a warning:
	wg-quick handles them with policy routing exactly because a plain
	default route would loop the endpoint traffic itself, and that
	machinery is outside the scope of this launcher.
*/
static void
configure_peer_routes(BNetworkInterface& interface, const char* path)
{
	FILE* file = fopen(path, "r");
	if (file == NULL)
		return;

	char* line = NULL;
	size_t lineCapacity = 0;
	bool inPeer = false;
	ssize_t lineLength;
	while ((lineLength = getline(&line, &lineCapacity, file)) >= 0) {
		char* content = trim(line);
		if (*content == '\0' || *content == '#' || *content == ';')
			continue;
		if (*content == '[') {
			inPeer = strncasecmp(content, "[peer]", 6) == 0;
			continue;
		}
		if (!inPeer)
			continue;

		char* equals = strchr(content, '=');
		if (equals == NULL)
			continue;
		*equals = '\0';
		if (strcasecmp(trim(content), "allowedips") != 0)
			continue;

		char* value = trim(equals + 1);
		char* comment = strpbrk(value, "#;");
		if (comment != NULL) {
			*comment = '\0';
			value = trim(value);
		}
		char* save = NULL;
		for (char* token = strtok_r(value, ",", &save); token != NULL;
			token = strtok_r(NULL, ",", &save)) {
			const char* entry = trim(token);
			BNetworkAddress network;
			BNetworkAddress mask;
			unsigned prefix;
			bool isHost;
			if (parse_cidr_route(entry, network, mask, prefix, isHost) != B_OK) {
				fprintf(stderr, "wireguard_client: ignoring invalid "
					"AllowedIPs entry \"%s\"\n", entry);
				continue;
			}
			if (prefix == 0) {
				fprintf(stderr, "wireguard_client: not installing %s: "
					"default-route tunnels need policy routing, which is "
					"outside the scope of this launcher\n", entry);
				continue;
			}

			BNetworkRoute route;
			route.SetDestination(network.SockAddr());
			route.SetMask(mask.SockAddr());
			route.SetFlags(RTF_STATIC | (isHost ? RTF_HOST : 0));
			status_t status = interface.AddRoute(route);
			if (status != B_OK) {
				fprintf(stderr, "wireguard_client: could not route %s "
					"through %s: %s\n", entry, interface.Name(),
					strerror(status));
			}
		}
	}

	free(line);
	fclose(file);
}


/*!	Collects the Address entries of the [Interface] section of a wg-quick
	style configuration, and assigns them to the interface. Lines outside
	the [Interface] section, and wg(8) keys it understands itself, are not
	interpreted here.
*/
static status_t
configure_addresses(BNetworkInterface& interface, const char* path)
{
	FILE* file = fopen(path, "r");
	if (file == NULL)
		return errno;

	char* line = NULL;
	size_t lineCapacity = 0;
	bool inInterface = false;
	bool assigned = false;
	status_t result = B_OK;
	ssize_t lineLength;
	while ((lineLength = getline(&line, &lineCapacity, file)) >= 0) {
		char* content = trim(line);
		if (*content == '\0' || *content == '#' || *content == ';')
			continue;
		if (*content == '[') {
			inInterface = strncasecmp(content, "[interface]", 11) == 0;
			continue;
		}
		if (!inInterface)
			continue;

		char* equals = strchr(content, '=');
		if (equals == NULL)
			continue;
		*equals = '\0';
		if (strcasecmp(trim(content), "address") != 0)
			continue;

		char* value = trim(equals + 1);
		// an inline comment ends the value, as in wg-quick
		char* comment = strpbrk(value, "#;");
		if (comment != NULL) {
			*comment = '\0';
			value = trim(value);
		}
		char* save = NULL;
		for (char* token = strtok_r(value, ",", &save); token != NULL;
			token = strtok_r(NULL, ",", &save)) {
			status_t status = add_cidr_address(interface, trim(token));
			if (status == B_OK)
				assigned = true;
			else if (!assigned && result == B_OK)
				result = status;
		}
	}

	free(line);
	fclose(file);
	// an address the kernel refuses (IPv6 on a TUN device, say) must not
	// kill the tunnel when another address was assigned fine
	if (assigned)
		result = B_OK;
	if (!assigned && result == B_OK) {
		fprintf(stderr, "wireguard_client: %s assigns no interface address; "
			"the tunnel has no connected route\n", path);
	}
	return result;
}


/*!	Writes a copy of a wg-quick style configuration with only the
	wg-quick-only interface keys (Address, DNS, MTU, Table, SaveConfig
	and the Pre/Post hooks) filtered out, since wg setconf rejects them.
	Every other key passes through verbatim, so a misspelled key reaches
	wg(8), which reports it, instead of being dropped silently.
	Returns 0 on success and stores the path of the written file, a
	mkstemp()ed 0600 file in /tmp that the caller is expected to remove.
*/
static status_t
write_wg_config(const char* inputPath, char* outputPath, size_t outputSize)
{
	FILE* input = fopen(inputPath, "r");
	if (input == NULL)
		return errno;

	// mkstemp: unpredictable name, mode 0600 — the file carries the
	// private key and must not be world-readable even for its short life
	strlcpy(outputPath, "/tmp/wireguard_client-XXXXXX", outputSize);
	int fd = mkstemp(outputPath);
	if (fd < 0) {
		fclose(input);
		return errno;
	}
	FILE* output = fdopen(fd, "w");
	if (output == NULL) {
		close(fd);
		unlink(outputPath);
		fclose(input);
		return errno;
	}

	// wg-quick-only keys in the interface section that wg(8) does not
	// understand and must be filtered out. Everything else passes through
	// verbatim, so a typo like "AllowedIP" reaches wg, which reports it,
	// instead of being dropped silently.
	static const char* const kWgQuickKeys[] = {
		"address", "dns", "mtu", "table", "saveconfig",
		"preup", "postup", "predown", "postdown"
	};

	char* line = NULL;
	size_t lineCapacity = 0;
	bool inInterface = false;
	bool inPeer = false;
	bool inUnknownSection = false;
	status_t result = B_OK;
	ssize_t lineLength;
	while ((lineLength = getline(&line, &lineCapacity, input)) >= 0) {
		char* content = trim(line);
		if (*content == '\0' || *content == '#' || *content == ';')
			continue;
		if (*content == '[') {
			inInterface = strncasecmp(content, "[interface]", 11) == 0;
			inPeer = strncasecmp(content, "[peer]", 6) == 0;
			inUnknownSection = !inInterface && !inPeer;
			if (inInterface || inPeer) {
				fprintf(output, "%s\n", inInterface ? "[Interface]" : "[Peer]");
			} else {
				// an unknown section header (a misspelled [Peers], a
				// future wg-quick section) passes through verbatim so
				// wg(8) can reject it loudly instead of the section and
				// everything in it vanishing silently
				fprintf(output, "%s\n", content);
			}
			continue;
		}

		if (!inInterface && !inPeer && !inUnknownSection)
			continue;

		char original[1024];
		strlcpy(original, content, sizeof(original));

		char* equals = strchr(content, '=');
		if (equals == NULL) {
			// a line without a key separator is not ours to interpret:
			// pass it through so wg(8) reports it instead of dropping it
			fprintf(output, "%s\n", content);
			continue;
		}
		*equals = '\0';
		const char* key = trim(content);
		bool drop = false;
		if (inInterface) {
			for (size_t i = 0; i < sizeof(kWgQuickKeys) / sizeof(kWgQuickKeys[0]); i++) {
				if (strcasecmp(key, kWgQuickKeys[i]) == 0) {
					drop = true;
					break;
				}
			}
		}
		if (drop)
			continue;
		if (inUnknownSection) {
			fprintf(output, "%s\n", original);
			continue;
		}

		char* value = trim(equals + 1);
		char* comment = strpbrk(value, "#;");
		if (comment != NULL) {
			*comment = '\0';
			value = trim(value);
		}
		fprintf(output, "%s = %s\n", key, value);
	}

	free(line);
	if (ferror(output) != 0)
		result = B_ERROR;
	fclose(output);
	fclose(input);
	if (result != B_OK)
		unlink(outputPath);
	return result;
}


static pid_t
run_wg_setconf(const char* wgPath, const char* logicalName,
	const char* configPath)
{
	pid_t child = fork();
	if (child != 0)
		return child;

	execl(wgPath, "wg", "setconf", logicalName, configPath, (char*)NULL);
	_exit(127);
}


int
main(int argc, char** argv)
{
	const char* interfaceName = kDefaultInterface;
	const char* wireguardGoPath = kDefaultWireGuardGo;
	const char* wgPath = kDefaultWg;
	bool interfaceSpecified = false;

	int index = 1;
	while (index < argc && argv[index][0] == '-') {
		if (strcmp(argv[index], "--interface") == 0) {
			if (++index >= argc) {
				usage(argv[0]);
				return 1;
			}
			interfaceName = argv[index++];
			interfaceSpecified = true;
		} else if (strcmp(argv[index], "--wireguard-go") == 0) {
			if (++index >= argc) {
				usage(argv[0]);
				return 1;
			}
			wireguardGoPath = argv[index++];
		} else if (strcmp(argv[index], "--wg") == 0) {
			if (++index >= argc) {
				usage(argv[0]);
				return 1;
			}
			wgPath = argv[index++];
		} else if (strcmp(argv[index], "--help") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			usage(argv[0]);
			return 1;
		}
	}

	if (argc - index != 1) {
		usage(argv[0]);
		return 1;
	}
	const char* configPath = argv[index];

	if (configPath[0] != '/') {
		fprintf(stderr,
			"wireguard_client: configuration path must be absolute\n");
		return 1;
	}
	if (access(configPath, R_OK) != 0) {
		fprintf(stderr, "wireguard_client: cannot read %s: %s\n", configPath,
			strerror(errno));
		return 1;
	}

	if (access(wireguardGoPath, X_OK) != 0) {
		fprintf(stderr, "wireguard_client: cannot execute %s: %s\n"
			"Install the wireguard_go package to use WireGuard connections.\n",
			wireguardGoPath, strerror(errno));
		return 1;
	}
	if (access(wgPath, X_OK) != 0) {
		fprintf(stderr, "wireguard_client: cannot execute %s: %s\n"
			"Install the wireguard_tools package to use WireGuard "
			"connections.\n", wgPath, strerror(errno));
		return 1;
	}

	// The device number must be shared by the interface, the tunnel device
	// node, and the UAPI socket name. wireguard-go maps "tun/N" to the
	// logical name "tunN"; wg(8) uses the name verbatim for its socket.
	if (strncmp(interfaceName, "tun/", 4) != 0) {
		fprintf(stderr, "wireguard_client: interface must be named tun/N\n");
		return 1;
	}
	const char* number = interfaceName + 4;
	if (*number == '\0' || strspn(number, "0123456789") != strlen(number)) {
		fprintf(stderr, "wireguard_client: interface must be named tun/N\n");
		return 1;
	}

	char logicalName[32];
	char socketPath[128];
	snprintf(logicalName, sizeof(logicalName), "tun%s", number);
	snprintf(socketPath, sizeof(socketPath), "%s/%s.sock", kUAPISocketDirectory,
		logicalName);

	char defaultInterface[32];
	if (!interfaceSpecified) {
		bool found = false;
		for (int candidate = 0; candidate < 64; candidate++) {
			snprintf(defaultInterface, sizeof(defaultInterface), "tun/%d",
				candidate);
			BNetworkInterface interface(defaultInterface);
			if (!interface.Exists()) {
				interfaceName = defaultInterface;
				snprintf(logicalName, sizeof(logicalName), "tun%d", candidate);
				snprintf(socketPath, sizeof(socketPath), "%s/%s.sock",
					kUAPISocketDirectory, logicalName);
				found = true;
				break;
			}
		}
		if (!found) {
			fprintf(stderr,
				"wireguard_client: no free tun interface is available\n");
			return 1;
		}
	} else {
		BNetworkInterface interface(interfaceName);
		if (interface.Exists()) {
			fprintf(stderr, "wireguard_client: %s already exists; choose an "
				"unused interface or remove the stale one\n", interfaceName);
			return 1;
		}
	}

	// only now that every cheap check has passed: the file carries the
	// private key, so it should not exist on the early-exit paths
	char wgConfigPath[128];
	status_t filterStatus = write_wg_config(configPath, wgConfigPath,
		sizeof(wgConfigPath));
	if (filterStatus != B_OK) {
		fprintf(stderr, "wireguard_client: could not prepare the configuration "
			"for wg: %s\n", strerror(filterStatus));
		return 1;
	}

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = handle_termination_signal;
	sigemptyset(&action.sa_mask);
	sigaction(SIGTERM, &action, NULL);
	sigaction(SIGINT, &action, NULL);
	sigaction(SIGHUP, &action, NULL);

	status_t status = create_interface(interfaceName);
	if (status != B_OK) {
		fprintf(stderr, "wireguard_client: could not create %s: %s\n",
			interfaceName, strerror(status));
		unlink(wgConfigPath);
		return 1;
	}

	// A socket left behind by an earlier, no longer running instance must
	// not satisfy the readiness wait below.
	unlink(socketPath);

	pid_t child = fork();
	if (child < 0) {
		fprintf(stderr, "wireguard_client: fork failed: %s\n", strerror(errno));
		remove_interface(interfaceName);
		unlink(wgConfigPath);
		return 1;
	}

	if (child == 0) {
		// the logical name keeps the UAPI socket path free of slashes no
		// matter how the daemon composes it, and maps to the same device
		execl(wireguardGoPath, "wireguard-go", "-f", logicalName,
			(char*)NULL);
		fprintf(stderr, "wireguard_client: could not execute %s: %s\n",
			wireguardGoPath, strerror(errno));
		_exit(127);
	}

	int result = 1;
	bool configured = false;
	bool childReaped = false;
	pid_t wgChild = -1;
	int wgStatus = 0;
	enum { kWaitSocket, kWaitSetconf, kRun, kShutdown } phase = kWaitSocket;
	bigtime_t socketDeadline = system_time() + 5000000;
	bigtime_t setconfDeadline = 0;
	bool terminationForwarded = false;
	bigtime_t terminationDeadline = 0;

	while (phase != kShutdown) {
		int childStatus = 0;
		pid_t reaped = waitpid(child, &childStatus, WNOHANG);
		if (reaped == child) {
			childReaped = true;
			fprintf(stderr, "wireguard_client: wireguard-go exited%s\n",
				configured ? "" : " before the configuration was applied");
			break;
		}

		if (sTerminate != 0 && !terminationForwarded) {
			kill(child, SIGTERM);
			terminationForwarded = true;
			terminationDeadline = system_time() + 5000000;
		} else if (terminationForwarded
			&& system_time() > terminationDeadline) {
			kill(child, SIGKILL);
		}

		switch (phase) {
			case kWaitSocket:
				if (access(socketPath, F_OK) == 0) {
					wgChild = run_wg_setconf(wgPath, logicalName, wgConfigPath);
					if (wgChild < 0) {
						fprintf(stderr, "wireguard_client: fork failed: %s\n",
							strerror(errno));
						kill(child, SIGTERM);
						phase = kShutdown;
					} else {
						phase = kWaitSetconf;
						setconfDeadline = system_time() + 5000000;
					}
				} else if (system_time() > socketDeadline) {
					fprintf(stderr, "wireguard_client: wireguard-go did not "
						"create its control socket\n");
					kill(child, SIGTERM);
					terminationForwarded = true;
					terminationDeadline = system_time() + 5000000;
					// only wait for the daemon to die now; re-entering
					// this branch would keep deferring the escalation
					phase = kRun;
				}
				break;

			case kWaitSetconf:
			{
				if (system_time() > setconfDeadline) {
					fprintf(stderr, "wireguard_client: wg setconf did not "
						"finish in time; killing it\n");
					kill(wgChild, SIGKILL);
					waitpid(wgChild, &wgStatus, 0);
					unlink(wgConfigPath);
					kill(child, SIGTERM);
					terminationForwarded = true;
					terminationDeadline = system_time() + 5000000;
					phase = kRun;
					break;
				}
				pid_t wgReaped = waitpid(wgChild, &wgStatus, WNOHANG);
				if (wgReaped == wgChild) {
					// the configuration carries the private key; it has
					// been consumed and must not linger for the whole
					// session
					unlink(wgConfigPath);
					if (WIFEXITED(wgStatus) && WEXITSTATUS(wgStatus) == 0) {
						BNetworkInterface interface(interfaceName);
						status_t configStatus = configure_addresses(interface,
							configPath);
						if (configStatus == B_OK)
							configure_peer_routes(interface, configPath);
						if (configStatus == B_OK)
							configStatus = interface.SetFlags(
								interface.Flags() | IFF_UP);
						if (configStatus == B_OK) {
							configured = true;
							result = 0;
							phase = kRun;
						} else {
							fprintf(stderr, "wireguard_client: could not "
								"configure %s: %s\n", interfaceName,
								strerror(configStatus));
							kill(child, SIGTERM);
							terminationForwarded = true;
							terminationDeadline = system_time() + 5000000;
						}
					} else {
						fprintf(stderr, "wireguard_client: wg setconf "
							"failed; check the configuration file\n");
						kill(child, SIGTERM);
						terminationForwarded = true;
						terminationDeadline = system_time() + 5000000;
					}
				}
				break;
			}

			case kRun:
				break;

			case kShutdown:
				break;
		}

		snooze(50000);
	}

	// wait for the daemon to exit after termination was requested
	bigtime_t killDeadline = system_time() + 5000000;
	while (!childReaped) {
		int childStatus = 0;
		if (waitpid(child, &childStatus, WNOHANG) == child)
			break;
		if (system_time() > killDeadline) {
			kill(child, SIGKILL);
			while (waitpid(child, &childStatus, 0) < 0 && errno == EINTR)
				;
			break;
		}
		snooze(50000);
	}

	remove_interface(interfaceName);
	unlink(socketPath);
	unlink(wgConfigPath);
	return configured ? result : 1;
}

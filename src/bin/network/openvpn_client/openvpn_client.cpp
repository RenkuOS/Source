/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright 2026 RenkuOS contributors.
 */

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <NetworkInterface.h>
#include <NetworkRoster.h>
#include <OS.h>


static const char* kDefaultInterface = "tun/0";
static const char* kDefaultOpenVPN = "/bin/openvpn";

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
		"usage: %s [--interface <tun/N>] [--openvpn <path>] <config>\n"
		"\n"
		"Prepares a TUN interface, launches the OpenVPN client with the\n"
		"specified configuration file, forwards termination signals, and removes\n"
		"the interface again if this launcher created it.\n", program);
}


static status_t
create_interface(const char* name)
{
	BNetworkInterface interface(name);
	if (interface.Exists())
		return B_FILE_EXISTS;

	return BNetworkRoster::Default().AddInterface(interface);
}


static bool
config_requests_daemon(const char* path)
{
	FILE* file = fopen(path, "r");
	if (file == NULL)
		return false;

	char line[1024];
	bool requestsDaemon = false;
	while (fgets(line, sizeof(line), file) != NULL) {
		char* start = line;
		while (*start == ' ' || *start == '\t')
			start++;
		if (*start == '#' || *start == ';' || *start == '\0'
			|| *start == '\r' || *start == '\n') {
			continue;
		}

		char* end = start;
		while (*end != '\0' && *end != ' ' && *end != '\t'
			&& *end != '\r' && *end != '\n') {
			end++;
		}
		size_t length = end - start;
		if (length == strlen("daemon")
			&& strncmp(start, "daemon", length) == 0) {
			requestsDaemon = true;
			break;
		}
	}

	fclose(file);
	return requestsDaemon;
}


static void
remove_interface(const char* name)
{
	status_t status = BNetworkRoster::Default().RemoveInterface(name);
	if (status != B_OK) {
		fprintf(stderr, "openvpn_client: could not remove %s: %s\n", name,
			strerror(status));
	}
}


int
main(int argc, char** argv)
{
	const char* interfaceName = kDefaultInterface;
	const char* openvpnPath = kDefaultOpenVPN;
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
		} else if (strcmp(argv[index], "--openvpn") == 0) {
			if (++index >= argc) {
				usage(argv[0]);
				return 1;
			}
			openvpnPath = argv[index++];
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
		fprintf(stderr, "openvpn_client: configuration path must be absolute\n");
		return 1;
	}
	if (access(configPath, R_OK) != 0) {
		fprintf(stderr, "openvpn_client: cannot read %s: %s\n", configPath,
			strerror(errno));
		return 1;
	}
	if (access(openvpnPath, X_OK) != 0) {
		fprintf(stderr, "openvpn_client: cannot execute %s: %s\n"
			"Install the openvpn package to use OpenVPN connections.\n",
			openvpnPath, strerror(errno));
		return 1;
	}

	if (config_requests_daemon(configPath)) {
		fprintf(stderr, "openvpn_client: configurations using 'daemon' are not "
			"supported\nremove the option so OpenVPN remains in the foreground "
			"under this launcher\n");
		return 1;
	}

	char defaultInterface[32];
	if (!interfaceSpecified) {
		bool found = false;
		for (int number = 0; number < 64; number++) {
			snprintf(defaultInterface, sizeof(defaultInterface), "tun/%d",
				number);
			BNetworkInterface interface(defaultInterface);
			if (!interface.Exists()) {
				interfaceName = defaultInterface;
				found = true;
				break;
			}
		}
		if (!found) {
			fprintf(stderr, "openvpn_client: no free tun interface is available\n");
			return 1;
		}
	} else {
		BNetworkInterface interface(interfaceName);
		if (interface.Exists()) {
			fprintf(stderr, "openvpn_client: %s already exists; choose an unused "
				"interface or remove the stale one\n", interfaceName);
			return 1;
		}
	}

	char* configDirectory = strdup(configPath);
	if (configDirectory == NULL) {
		fprintf(stderr, "openvpn_client: out of memory\n");
		return 1;
	}

	char* leaf = strrchr(configDirectory, '/');
	if (leaf == NULL) {
		fprintf(stderr, "openvpn_client: invalid configuration path\n");
		free(configDirectory);
		return 1;
	}
	if (leaf == configDirectory)
		leaf[1] = '\0';
	else
		*leaf = '\0';

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = handle_termination_signal;
	sigemptyset(&action.sa_mask);
	sigaction(SIGTERM, &action, NULL);
	sigaction(SIGINT, &action, NULL);
	sigaction(SIGHUP, &action, NULL);

	status_t status = create_interface(interfaceName);
	if (status != B_OK) {
		fprintf(stderr, "openvpn_client: could not create %s: %s\n",
			interfaceName, strerror(status));
		free(configDirectory);
		return 1;
	}

	pid_t child = fork();
	if (child < 0) {
		fprintf(stderr, "openvpn_client: fork failed: %s\n", strerror(errno));
		remove_interface(interfaceName);
		free(configDirectory);
		return 1;
	}

	if (child == 0) {
		execl(openvpnPath, "openvpn", "--cd", configDirectory, "--config",
			configPath, "--dev", interfaceName, (char*)NULL);
		fprintf(stderr, "openvpn_client: could not execute %s: %s\n",
			openvpnPath, strerror(errno));
		_exit(127);
	}

	bool terminationForwarded = false;
	bigtime_t terminationDeadline = 0;
	int childStatus = 0;
	bool childReaped = false;

	while (!childReaped) {
		pid_t result = waitpid(child, &childStatus, WNOHANG);
		if (result == child) {
			childReaped = true;
			break;
		}
		if (result < 0 && errno != EINTR) {
			fprintf(stderr, "openvpn_client: waitpid failed: %s\n",
				strerror(errno));
			kill(child, SIGTERM);
			while (waitpid(child, &childStatus, 0) < 0 && errno == EINTR)
				;
			childReaped = true;
			break;
		}

		if (sTerminate != 0 && !terminationForwarded) {
			// OpenVPN restarts on SIGHUP. Always request a clean shutdown
			// instead, regardless of which termination signal we received.
			kill(child, SIGTERM);
			terminationForwarded = true;
			terminationDeadline = system_time() + 5000000;
		} else if (terminationForwarded
			&& system_time() > terminationDeadline) {
			kill(child, SIGKILL);
		}

		snooze(50000);
	}

	remove_interface(interfaceName);
	free(configDirectory);

	if (!childReaped)
		return 1;
	if (WIFEXITED(childStatus))
		return WEXITSTATUS(childStatus);
	return 1;
}

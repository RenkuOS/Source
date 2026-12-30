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

#include <OS.h>


static const char* kDefaultSwanctl = "/bin/swanctl";
static const char* kDefaultCharon = "/system/lib/ipsec/charon";
static const char* kDefaultPidFile = "/var/run/charon.pid";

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
		"usage: %s [--swanctl <path>] [--charon <path>] [--pidfile <path>]\n"
		"          <config>\n"
		"\n"
		"Starts the strongSwan charon daemon, loads the connections of\n"
		"the given swanctl configuration file with swanctl(8), initiates\n"
		"the first configured connection, and forwards termination\n"
		"signals. On shutdown the connection is terminated and charon is\n"
		"stopped again. Since loading a configuration unloads whatever\n"
		"else a running daemon serves, the launcher refuses to start when\n"
		"a charon daemon is already running.\n"
		"\n"
		"The configuration file must contain exactly one connection in its\n"
		"connections section. Credential files are resolved relative to the\n"
		"configuration file, as with swanctl --file.\n", program);
}


/*!	Extracts the name of the first connection of the connections section
	of a swanctl configuration, and the name of the first child SA in its
	children section. The section syntax is braces based:

		connections {
			rw {
				children {
					net {
						...
					}
				}
			}
		}

	Initiating a CHILD_SA establishes its parent IKE_SA as well, so the
	child name is the preferred target for swanctl --initiate. childName
	is set to an empty string if the connection has no children section
	(childless IKE_SAs can then be initiated by IKE name instead).

	Only whitespace, comments starting with '#', and the simple key/value
	or section tokens of the format are considered.
*/
static int
parse_connection_names(const char* path, char* connectionName,
	size_t connectionSize, char* childName, size_t childSize)
{
	FILE* file = fopen(path, "r");
	if (file == NULL)
		return 0;

	childName[0] = '\0';

	char line[1024];
	bool inConnections = false;
	int depth = 0;
	bool foundConnection = false;
	bool foundChild = false;
	bool inChildren = false;
	int connectionCount = 0;
	while (fgets(line, sizeof(line), file) != NULL) {
		char* comment = strchr(line, '#');
		if (comment != NULL)
			*comment = '\0';

		for (char* cursor = line; *cursor != '\0';) {
			while (isspace((unsigned char)*cursor))
				cursor++;
			if (*cursor == '\0')
				break;

			if (*cursor == '{' || *cursor == '}') {
				if (inConnections) {
					if (*cursor == '{' && depth == 2 && inChildren) {
						// opening the first child section
					} else if (*cursor == '}' && depth == 3) {
						// leaving a child or the children section
						inChildren = false;
					}
					depth += *cursor == '{' ? 1 : -1;
				}
				if (*cursor == '}' && depth <= 0)
					inConnections = false;
				cursor++;
				continue;
			}

			char* token = cursor;
			while (*cursor != '\0' && !isspace((unsigned char)*cursor)
				&& *cursor != '{' && *cursor != '}' && *cursor != '=') {
				cursor++;
			}
			size_t length = cursor - token;
			if (length == 0) {
				// '=' and other delimiters are not tokens themselves
				cursor++;
				continue;
			}

			if (!inConnections) {
				if (length == strlen("connections")
					&& strncmp(token, "connections", length) == 0) {
					inConnections = true;
					depth = 0;
				}
				continue;
			}

			// inside the braces of the connections section, every key
			// is a connection name; only the first is recorded, but all
			// are counted so the caller can refuse multi-connection files
			if (depth == 1) {
				connectionCount++;
				if (!foundConnection && length + 1 <= connectionSize) {
					memcpy(connectionName, token, length);
					connectionName[length] = '\0';
					foundConnection = true;
				}
				continue;
			}

			// inside the connection, a children key starts the section
			// whose first key is the first child SA name
			if (depth == 2 && foundConnection) {
				if (length == strlen("children")
						&& strncmp(token, "children", length) == 0)
					inChildren = true;
				continue;
			}

			if (depth == 3 && inChildren && !foundChild
					&& length + 1 <= childSize) {
				memcpy(childName, token, length);
				childName[length] = '\0';
				foundChild = true;
				inChildren = false;
			}
		}
	}

	fclose(file);
	return connectionCount;
}


static pid_t
read_pid_file(const char* path)
{
	FILE* file = fopen(path, "r");
	if (file == NULL)
		return -1;
	long pid = -1;
	if (fscanf(file, "%ld", &pid) != 1)
		pid = -1;
	fclose(file);
	return (pid_t)pid;
}


static bool
process_alive(pid_t pid)
{
	return pid > 0 && kill(pid, 0) == 0;
}


/*!	Runs one swanctl command synchronously. Returns the exit status of
	the command, or -1 if it could not be executed at all.
*/
static int
run_swanctl(const char* swanctlPath, const char* arguments[])
{
	pid_t child = fork();
	if (child < 0)
		return -1;
	if (child == 0) {
		execv(swanctlPath, (char* const*)arguments);
		_exit(127);
	}

	int status = 0;
	pid_t reaped;
	while ((reaped = waitpid(child, &status, 0)) < 0 && errno == EINTR)
		;
	if (reaped != child || !WIFEXITED(status))
		return -1;
	return WEXITSTATUS(status);
}


int
main(int argc, char** argv)
{
	const char* swanctlPath = kDefaultSwanctl;
	const char* charonPath = kDefaultCharon;
	const char* pidFilePath = kDefaultPidFile;

	int index = 1;
	while (index < argc && argv[index][0] == '-') {
		if (strcmp(argv[index], "--swanctl") == 0) {
			if (++index >= argc) {
				usage(argv[0]);
				return 1;
			}
			swanctlPath = argv[index++];
		} else if (strcmp(argv[index], "--charon") == 0) {
			if (++index >= argc) {
				usage(argv[0]);
				return 1;
			}
			charonPath = argv[index++];
		} else if (strcmp(argv[index], "--pidfile") == 0) {
			if (++index >= argc) {
				usage(argv[0]);
				return 1;
			}
			pidFilePath = argv[index++];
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
		fprintf(stderr, "ipsec_client: configuration path must be absolute\n");
		return 1;
	}
	if (access(configPath, R_OK) != 0) {
		fprintf(stderr, "ipsec_client: cannot read %s: %s\n", configPath,
			strerror(errno));
		return 1;
	}
	if (access(swanctlPath, X_OK) != 0 || access(charonPath, X_OK) != 0) {
		fprintf(stderr, "ipsec_client: strongSwan is not installed\n"
			"Install the strongswan package to use IPsec connections.\n");
		return 1;
	}

	char connectionName[128];
	char childName[128];
	int connectionCount = parse_connection_names(configPath, connectionName,
		sizeof(connectionName), childName, sizeof(childName));
	if (connectionCount == 0) {
		fprintf(stderr, "ipsec_client: %s configures no connection\n"
			"the file must contain exactly one connection in its "
			"connections section\n", configPath);
		return 1;
	}
	if (connectionCount > 1) {
		fprintf(stderr, "ipsec_client: %s configures %d connections\n"
			"exactly one connection per file is supported; split the "
			"file or remove the extra connections sections\n", configPath,
			connectionCount);
		return 1;
	}

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = handle_termination_signal;
	sigemptyset(&action.sa_mask);
	sigaction(SIGTERM, &action, NULL);
	sigaction(SIGINT, &action, NULL);
	sigaction(SIGHUP, &action, NULL);

	// swanctl's configuration load is a synchronisation: any connection
	// or pool of the running daemon that is not in the loaded file is
	// unloaded. Adopting an already running daemon would therefore wipe
	// its other connections the moment this file is loaded, so the only
	// honest way to leave a foreign daemon alone is to refuse to start.
	bool startedCharon = false;
	pid_t charonPid = read_pid_file(pidFilePath);
	pid_t charonChild = -1;
	if (process_alive(charonPid)) {
		fprintf(stderr, "ipsec_client: charon is already running (pid %ld)\n"
			"loading this configuration would unload the connections it\n"
			"already serves; stop it first if it is not needed\n",
			(long)charonPid);
		return 1;
	}
	{
		// charon does not daemonize itself in this build: it stays a
		// direct child of this launcher, supervised with WNOHANG below.
		// The pid file is still written and used as the readiness
		// indication, since the vici socket only accepts connections
		// once the daemon is up.
		charonChild = fork();
		if (charonChild < 0) {
			fprintf(stderr, "ipsec_client: fork failed: %s\n",
				strerror(errno));
			return 1;
		}
		if (charonChild == 0) {
			execl(charonPath, "charon", (char*)NULL);
			fprintf(stderr, "ipsec_client: could not execute %s: %s\n",
				charonPath, strerror(errno));
			_exit(127);
		}

		bigtime_t deadline = system_time() + 5000000;
		while (system_time() < deadline) {
			int childStatus = 0;
			if (waitpid(charonChild, &childStatus, WNOHANG) == charonChild) {
				fprintf(stderr, "ipsec_client: charon exited during "
					"startup\n");
				return 1;
			}
			charonPid = read_pid_file(pidFilePath);
			if (process_alive(charonPid))
				break;
			snooze(100000);
		}
		if (!process_alive(charonPid)) {
			fprintf(stderr, "ipsec_client: charon did not start\n");
			kill(charonChild, SIGKILL);
			while (waitpid(charonChild, NULL, 0) < 0 && errno == EINTR)
				;
			return 1;
		}
		startedCharon = true;
	}

	int result = 1;
	const char* loadArguments[] = {
		"swanctl", "--load-all", "--noprompt", "--file", configPath, NULL
	};
	if (run_swanctl(swanctlPath, loadArguments) != 0) {
		fprintf(stderr, "ipsec_client: loading %s failed; check the "
			"configuration file\n", configPath);
	} else {
		const char* initiateArguments[8];
		int argument = 0;
		initiateArguments[argument++] = "swanctl";
		initiateArguments[argument++] = "--initiate";
		if (childName[0] != '\0') {
			initiateArguments[argument++] = "--child";
			initiateArguments[argument++] = childName;
		}
		initiateArguments[argument++] = "--ike";
		initiateArguments[argument++] = connectionName;
		initiateArguments[argument] = NULL;
		if (run_swanctl(swanctlPath, initiateArguments) != 0) {
			fprintf(stderr, "ipsec_client: initiating connection %s failed\n",
				connectionName);
		} else {
			result = 0;
		}
	}

	if (result != 0) {
		if (startedCharon) {
			kill(charonChild, SIGTERM);
			while (waitpid(charonChild, NULL, 0) < 0 && errno == EINTR)
				;
		}
		return 1;
	}

	// supervise: exit when the daemon dies or termination is requested
	while (sTerminate == 0) {
		if (startedCharon) {
			int childStatus = 0;
			if (waitpid(charonChild, &childStatus, WNOHANG) == charonChild) {
				fprintf(stderr, "ipsec_client: charon exited\n");
				return 1;
			}
		} else if (!process_alive(read_pid_file(pidFilePath))) {
			fprintf(stderr, "ipsec_client: charon exited\n");
			return 1;
		}
		snooze(500000);
	}

	const char* terminateArguments[] = {
		"swanctl", "--terminate", "--ike", connectionName, NULL
	};
	run_swanctl(swanctlPath, terminateArguments);

	if (startedCharon) {
		kill(charonChild, SIGTERM);
		bigtime_t deadline = system_time() + 5000000;
		int childStatus = 0;
		while (waitpid(charonChild, &childStatus, WNOHANG) != charonChild) {
			if (system_time() > deadline) {
				kill(charonChild, SIGKILL);
				while (waitpid(charonChild, &childStatus, 0) < 0
						&& errno == EINTR)
					;
				break;
			}
			snooze(100000);
		}
	}

	return 0;
}

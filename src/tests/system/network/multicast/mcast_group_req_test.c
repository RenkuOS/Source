/*
 * Copyright 2026, RenkuOS. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Regression test for the kernel socket-option length limit: RFC 3678
 * group_req (136 bytes) and group_source_req (264 bytes) both exceed the
 * historical MAX_SOCKET_OPTION_LENGTH of 128 and were rejected with
 * B_BAD_VALUE at the syscall boundary before ever reaching the network
 * stack. See RenkuOS/Source#1129.
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>


static int
try_join(int fd, int option, unsigned ifindex, const char* label)
{
	if (option == MCAST_JOIN_GROUP || option == MCAST_LEAVE_GROUP) {
		struct group_req greq;
		memset(&greq, 0, sizeof(greq));
		greq.gr_interface = ifindex;
		struct sockaddr_in* group = (struct sockaddr_in*)&greq.gr_group;
		group->sin_family = AF_INET;
		group->sin_len = sizeof(struct sockaddr_in);
		inet_pton(AF_INET, "239.255.1.1", &group->sin_addr);

		int rc = setsockopt(fd, IPPROTO_IP, option, &greq, sizeof(greq));
		printf("%s ifindex=%u rc=%d errno=%d\n", label, ifindex, rc, errno);
		return rc;
	}

	struct group_source_req gsreq;
	memset(&gsreq, 0, sizeof(gsreq));
	gsreq.gsr_interface = ifindex;
	struct sockaddr_in* group = (struct sockaddr_in*)&gsreq.gsr_group;
	group->sin_family = AF_INET;
	group->sin_len = sizeof(struct sockaddr_in);
	inet_pton(AF_INET, "239.255.1.1", &group->sin_addr);
	struct sockaddr_in* source = (struct sockaddr_in*)&gsreq.gsr_source;
	source->sin_family = AF_INET;
	source->sin_len = sizeof(struct sockaddr_in);
	inet_pton(AF_INET, "192.0.2.1", &source->sin_addr);

	int rc = setsockopt(fd, IPPROTO_IP, option, &gsreq, sizeof(gsreq));
	printf("%s ifindex=%u rc=%d errno=%d\n", label, ifindex, rc, errno);
	return rc;
}


int
main()
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("socket");
		return 1;
	}

	int failures = 0;

	// Try interface indices 1 through 16: at least one join must succeed
	// on a machine with any multicast-capable interface. The critical
	// regression signal is B_BAD_VALUE/EINVAL for *every* attempt, which
	// means the option never reached the network stack.
	int joined = 0;
	int badValue = 0;
	for (unsigned i = 1; i <= 16; i++) {
		errno = 0;
		int rc = try_join(fd, MCAST_JOIN_GROUP, i, "join-group");
		if (rc == 0) {
			joined++;
			try_join(fd, MCAST_LEAVE_GROUP, i, "leave-group");
		} else if (errno == EINVAL)
			badValue++;
	}
	if (joined == 0) {
		printf("FAIL: no interface accepted MCAST_JOIN_GROUP "
			"(badValue=%d/16)\n", badValue);
		failures++;
	} else
		printf("join-group succeeded on %d interface(s)\n", joined);

	// Same for the larger group_source_req structure.
	int sourceJoined = 0;
	badValue = 0;
	for (unsigned i = 1; i <= 16; i++) {
		errno = 0;
		int rc = try_join(fd, MCAST_JOIN_SOURCE_GROUP, i, "join-source");
		if (rc == 0) {
			sourceJoined++;
			try_join(fd, MCAST_LEAVE_SOURCE_GROUP, i, "leave-source");
		} else if (errno == EINVAL)
			badValue++;
	}
	if (sourceJoined == 0) {
		printf("FAIL: no interface accepted MCAST_JOIN_SOURCE_GROUP "
			"(badValue=%d/16)\n", badValue);
		failures++;
	} else
		printf("join-source succeeded on %d interface(s)\n", sourceJoined);

	if (failures != 0) {
		printf("mcast_group_req_test: FAILED\n");
		return 1;
	}
	printf("mcast_group_req_test: OK\n");
	return 0;
}

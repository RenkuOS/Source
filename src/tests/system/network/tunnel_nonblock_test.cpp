/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	read() of a tunnel without a packet must fail with EAGAIN if O_NONBLOCK is
	set, by open(), fcntl() or ioctl(), and wait for the next packet if not.
	It always waited.

	Creates the interface tun/9 with the address 10.99.9.1, and removes it.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <Drivers.h>
#include <NetworkInterface.h>
#include <NetworkRoster.h>
#include <OS.h>


static const char* kName = "tun/9";
static const char* kDevice = "/dev/tun/9";

static int sFailures;


static void
check(bool ok, const char* what, const char* result)
{
	printf("%s: %s: %s\n", ok ? "ok" : "FAIL", what, result);
	if (!ok)
		sFailures++;
}


static void
alarm_handler(int)
{
}


//! Reads, but gives up after 500 ms: the result is EINTR then.
static ssize_t
read_packet(int fd, void* buffer, size_t size)
{
	struct itimerval timer = {{0, 500000}, {0, 500000}};
	struct itimerval none = {{0, 0}, {0, 0}};
	setitimer(ITIMER_REAL, &timer, NULL);
	ssize_t bytes = read(fd, buffer, size);
	int error = errno;
	setitimer(ITIMER_REAL, &none, NULL);
	errno = error;
	return bytes;
}


static const char*
read_result(int fd)
{
	char buffer[2048];
	ssize_t bytes = read_packet(fd, buffer, sizeof(buffer));
	if (bytes >= 0)
		return "a packet";
	return errno == EINTR ? "blocked" : strerror(errno);
}


//! Removes what the stack itself sent, such as group memberships.
static void
drain(int fd)
{
	usleep(500000);
	while (strcmp(read_result(fd), "a packet") == 0)
		;
}


static void
expect_nonblocking(int fd, const char* what)
{
	const char* result = read_result(fd);
	check(strcmp(result, strerror(EAGAIN)) == 0, what, result);
}


static void
expect_blocking(int fd, const char* what)
{
	const char* result = read_result(fd);
	check(strcmp(result, "blocked") == 0, what, result);
}


//! Sends a datagram to an address behind the tunnel.
static void
send_datagram()
{
	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_port = htons(9999);
	address.sin_addr.s_addr = inet_addr("10.99.9.2");
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (sendto(fd, "tunnel", 6, 0, (struct sockaddr*)&address,
			sizeof(address)) != 6) {
		printf("FAIL: sendto(): %s\n", strerror(errno));
		sFailures++;
	}
	close(fd);
}


static void*
delayed_sender(void*)
{
	usleep(200000);
	send_datagram();
	return NULL;
}


//! The IP packet with the datagram must arrive, not before \a minTime.
static void
expect_datagram(int fd, const char* what, bigtime_t minTime)
{
	char buffer[2048];
	bigtime_t start = system_time();
	ssize_t bytes = read_packet(fd, buffer, sizeof(buffer));
	int error = errno;
	bigtime_t time = system_time() - start;
	char result[128];
	snprintf(result, sizeof(result), "%zd bytes%s%s after %" B_PRIdBIGTIME
		" ms", bytes, bytes < 0 ? ", " : "", bytes < 0 ? strerror(error) : "",
		time / 1000);
	check(bytes == 34 && memcmp(buffer + 28, "tunnel", 6) == 0
		&& time >= minTime, what, result);
}


static void
expect_waiting_for_datagram(int fd, const char* what)
{
	// The signal of the timer is for the reader only
	sigset_t signals;
	sigset_t previous;
	sigemptyset(&signals);
	sigaddset(&signals, SIGALRM);
	pthread_sigmask(SIG_BLOCK, &signals, &previous);
	pthread_t thread;
	pthread_create(&thread, NULL, delayed_sender, NULL);
	pthread_sigmask(SIG_SETMASK, &previous, NULL);

	expect_datagram(fd, what, 150000);
	pthread_join(thread, NULL);
}


static void
run_tests()
{
	int fd = open(kDevice, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		check(false, "open() with O_NONBLOCK", strerror(errno));
		return;
	}
	drain(fd);
	expect_nonblocking(fd, "open() with O_NONBLOCK");
	send_datagram();
	usleep(100000);
	expect_datagram(fd, "non-blocking read() with a packet", 0);
	expect_nonblocking(fd, "the queue is empty again");

	int flags = fcntl(fd, F_GETFL);
	fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
	expect_blocking(fd, "fcntl() without O_NONBLOCK");
	fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	expect_nonblocking(fd, "fcntl() with O_NONBLOCK");
	close(fd);

	fd = open(kDevice, O_RDWR);
	if (fd < 0) {
		check(false, "open() without O_NONBLOCK", strerror(errno));
		return;
	}
	drain(fd);
	expect_blocking(fd, "open() without O_NONBLOCK");
	expect_waiting_for_datagram(fd, "blocking read() waits for a packet");

	int on = 1;
	if (ioctl(fd, FIONBIO, &on, sizeof(on)) != 0)
		check(false, "ioctl(FIONBIO)", strerror(errno));
	expect_nonblocking(fd, "ioctl(FIONBIO) with 1");
	on = 0;
	ioctl(fd, FIONBIO, &on, sizeof(on));
	expect_blocking(fd, "ioctl(FIONBIO) with 0");
	ioctl(fd, B_SET_NONBLOCKING_IO, NULL, 0);
	expect_nonblocking(fd, "ioctl(B_SET_NONBLOCKING_IO)");
	ioctl(fd, B_SET_BLOCKING_IO, NULL, 0);
	expect_waiting_for_datagram(fd, "blocking read() after all of that");
	close(fd);
}


int
main()
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = alarm_handler;
	sigaction(SIGALRM, &action, NULL);

	BNetworkRoster& roster = BNetworkRoster::Default();
	BNetworkInterface interface(kName);
	status_t status = roster.AddInterface(interface);
	if (status != B_OK) {
		printf("cannot create %s: %s\n", kName, strerror(status));
		return 2;
	}
	BNetworkInterfaceAddress address;
	address.SetAddress(BNetworkAddress("10.99.9.1"));
	address.SetMask(BNetworkAddress("255.255.255.0"));
	status = interface.AddAddress(address);
	if (status == B_OK)
		status = interface.SetFlags(interface.Flags() | IFF_UP);
	if (status == B_OK)
		run_tests();
	else
		check(false, "configure the tunnel", strerror(status));

	roster.RemoveInterface(interface);
	if (sFailures == 0)
		printf("tunnel_nonblock_test: all tests passed\n");
	return sFailures == 0 ? 0 : 1;
}

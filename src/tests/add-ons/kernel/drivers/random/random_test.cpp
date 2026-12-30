#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>


static const char* kRandomDevice = "/dev/urandom";


static status_t
busy_thread(void*)
{
	while (true)
		;
	return B_OK;
}


/*!	Reading must not wait for the time slices of other threads. */
static void
test_read_while_busy(int fd)
{
	system_info info;
	get_system_info(&info);
	for (uint32 i = 0; i < 2 * info.cpu_count; i++) {
		resume_thread(spawn_thread(busy_thread, "busy", B_NORMAL_PRIORITY,
			NULL));
	}

	static uint8_t buffer[65536];
	bigtime_t start = system_time();
	ssize_t bytesRead = read(fd, buffer, sizeof(buffer));
	bigtime_t duration = system_time() - start;

	printf("Read %d bytes on busy CPUs in %d ms\n", (int)bytesRead,
		(int)(duration / 1000));
	if (bytesRead != (ssize_t)sizeof(buffer) || duration > 1000000) {
		fprintf(stderr, "Error: Reading failed or took too long\n");
		exit(1);
	}
}


int
main()
{
	int fd = open(kRandomDevice, O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "Error: Failed to open \"%s\": %s", kRandomDevice,
			strerror(errno));
		exit(1);
	}

	uint8_t buffer[16];
	ssize_t bytesRead = read(fd, buffer, sizeof(buffer));
	if (bytesRead < 0) {
		fprintf(stderr, "Error: Failed to read from random device: %s",
			strerror(errno));
		exit(1);
	}

	printf("Read %d bytes from random device: ", (int)bytesRead);
	for (int i = 0; i < bytesRead; i++)
		printf("%02x", buffer[i]);
	printf("\n");

	test_read_while_busy(fd);

	return 0;
}


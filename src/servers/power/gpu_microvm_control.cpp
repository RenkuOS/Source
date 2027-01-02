/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "gpu_microvm_control.h"
#include "sleep_policy.h"

#include <errno.h>
#include <fcntl.h>
#include <image.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <syslog.h>
#include <unistd.h>


static const char* const kGpuMicrovmDir1 = "/var/run";
static const char* const kGpuMicrovmDir2 = "venus";
static const char* const kGpuMicrovmPidName = "gpu_microvm.pid";
static const char* const kGpuMicrovmPowerSockName = "power.sock";
static const char* const kGpuMicrovmPowerSockPath = "/var/run/venus/power.sock";
static const char* const kGpuMicrovmBasename = "gpu_microvm";
static const bigtime_t kGpuMicrovmPauseSettle = 150000;
static const int kGpuMicrovmPowerSockTimeoutSec = 6;


static bool
is_root_owned_safe_dir(int fd)
{
	struct stat st;
	return fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == 0
		&& (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
}


static int
open_safe_venus_dir()
{
	int runFd = open(kGpuMicrovmDir1,
		O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (runFd < 0)
		return -1;
	if (!is_root_owned_safe_dir(runFd)) {
		close(runFd);
		return -1;
	}

	int venusFd = openat(runFd, kGpuMicrovmDir2,
		O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	close(runFd);
	if (venusFd < 0)
		return -1;
	if (!is_root_owned_safe_dir(venusFd)) {
		close(venusFd);
		return -1;
	}
	return venusFd;
}


static bool
is_root_owned_safe_file(const struct stat& st)
{
	return S_ISREG(st.st_mode) && st.st_uid == 0 && st.st_nlink == 1
		&& (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
}


static bool
is_gpu_microvm_image_path(const char* path)
{
	if (path == NULL || path[0] != '/')
		return false;
	const char* slash = strrchr(path, '/');
	if (slash == NULL || strcmp(slash + 1, kGpuMicrovmBasename) != 0)
		return false;
	struct stat st;
	if (lstat(path, &st) != 0)
		return false;
	return S_ISREG(st.st_mode) && st.st_uid == 0
		&& (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
}


static bool
verify_gpu_microvm_team(team_id pid, bigtime_t expectedStartTime,
	bigtime_t* _startTime)
{
	if (pid <= 1)
		return false;
	team_info info;
	if (get_team_info(pid, &info) != B_OK)
		return false;
	if (info.uid != 0 || info.real_uid != 0)
		return false;
	if (expectedStartTime > 0 && info.start_time != expectedStartTime)
		return false;

	int32 cookie = 0;
	image_info imgInfo;
	bool matchedImage = false;
	while (get_next_image_info(pid, &cookie, &imgInfo) == B_OK) {
		if (imgInfo.type == B_APP_IMAGE) {
			matchedImage = is_gpu_microvm_image_path(imgInfo.name);
			break;
		}
	}
	if (!matchedImage)
		return false;

	if (_startTime != NULL)
		*_startTime = info.start_time;
	return true;
}


static bool
read_verified_gpu_microvm_pid(GpuMicrovmHandle* _handle)
{
	if (_handle == NULL)
		return false;

	int venusFd = open_safe_venus_dir();
	if (venusFd < 0)
		return false;

	int pidFd = openat(venusFd, kGpuMicrovmPidName,
		O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	close(venusFd);
	if (pidFd < 0)
		return false;

	struct stat st;
	if (fstat(pidFd, &st) != 0 || !is_root_owned_safe_file(st)
		|| st.st_size <= 0 || st.st_size > 32) {
		close(pidFd);
		return false;
	}

	char buffer[64];
	ssize_t bytesRead = read(pidFd, buffer, sizeof(buffer) - 1);
	close(pidFd);
	if (bytesRead <= 0 || memchr(buffer, '\0', (size_t)bytesRead) != NULL)
		return false;
	buffer[bytesRead] = '\0';

	int32 parsedPid = 0;
	if (!power_parse_pid_buffer(buffer, &parsedPid))
		return false;

	bigtime_t startTime = 0;
	if (!verify_gpu_microvm_team((team_id)parsedPid, 0, &startTime))
		return false;

	_handle->pid = (team_id)parsedPid;
	_handle->start_time = startTime;
	return true;
}


static int
send_signal_retry_eintr(pid_t pid, int sig)
{
	int rc;
	do {
		rc = kill(pid, sig);
	} while (rc != 0 && errno == EINTR);
	return rc;
}


static bool
send_power_socket_command(const char* cmd, char* reply, size_t replySize)
{
	if (cmd == NULL || reply == NULL || replySize < 4)
		return false;

	int venusFd = open_safe_venus_dir();
	if (venusFd < 0)
		return false;

	struct stat st;
	int stRc = fstatat(venusFd, kGpuMicrovmPowerSockName, &st,
		AT_SYMLINK_NOFOLLOW);
	close(venusFd);
	if (stRc != 0 || !S_ISSOCK(st.st_mode) || st.st_uid != 0
		|| (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
		return false;
	}

	int sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (sock < 0)
		return false;

	struct timeval tv;
	tv.tv_sec = kGpuMicrovmPowerSockTimeoutSec;
	tv.tv_usec = 0;
	(void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	if (strlen(kGpuMicrovmPowerSockPath) >= sizeof(addr.sun_path)) {
		close(sock);
		return false;
	}
	strlcpy(addr.sun_path, kGpuMicrovmPowerSockPath, sizeof(addr.sun_path));

	if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
		close(sock);
		return false;
	}

	struct ucred cred;
	socklen_t credLen = sizeof(cred);
	if (getsockopt(sock, SOL_SOCKET, SO_PEERCRED, &cred, &credLen) != 0
		|| credLen < sizeof(cred) || cred.uid != 0) {
		close(sock);
		return false;
	}

	size_t cmdLen = strlen(cmd);
	size_t sent = 0;
	while (sent < cmdLen) {
		ssize_t n = write(sock, cmd + sent, cmdLen - sent);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(sock);
			return false;
		}
		if (n == 0) {
			close(sock);
			return false;
		}
		sent += (size_t)n;
	}

	size_t got = 0;
	while (got + 1 < replySize) {
		ssize_t n = read(sock, reply + got, replySize - 1 - got);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n == 0)
			break;
		got += (size_t)n;
		if (memchr(reply, '\n', got) != NULL)
			break;
	}
	close(sock);
	reply[got] = '\0';
	return got > 0;
}


bool
power_suspend_gpu_microvm_s3(GpuMicrovmHandle* _handle)
{
	if (_handle == NULL)
		return false;
	_handle->pid = -1;
	_handle->start_time = 0;
	_handle->s3_suspended = false;

	GpuMicrovmHandle target;
	if (!read_verified_gpu_microvm_pid(&target))
		return false;

	char reply[64];
	if (!send_power_socket_command("SUSPEND_S3\n", reply, sizeof(reply))) {
		/* Best-effort RESUME in case server completed suspend near timeout. */
		char abortReply[64];
		(void)send_power_socket_command("RESUME\n", abortReply,
			sizeof(abortReply));
		syslog(LOG_INFO, "power_daemon: gpu_microvm power.sock unavailable; "
			"falling back to pause+s2idle\n");
		return false;
	}
	if (strcmp(reply, "OK\n") != 0) {
		size_t rlen = strlen(reply);
		if (rlen > 0 && reply[rlen - 1] == '\n')
			reply[rlen - 1] = '\0';
		syslog(LOG_WARNING, "power_daemon: gpu_microvm SUSPEND_S3 rejected: "
			"%s\n", reply);
		return false;
	}

	*_handle = target;
	_handle->s3_suspended = true;
	syslog(LOG_INFO, "power_daemon: S3-quiesced gpu_microvm "
		"(pid %" B_PRId32 ")\n", target.pid);
	return true;
}


bool
power_pause_gpu_microvm(GpuMicrovmHandle* _handle)
{
	if (_handle == NULL)
		return false;
	_handle->pid = -1;
	_handle->start_time = 0;
	_handle->s3_suspended = false;

	GpuMicrovmHandle target;
	if (!read_verified_gpu_microvm_pid(&target))
		return false;

	if (send_signal_retry_eintr((pid_t)target.pid, SIGUSR1) != 0) {
		syslog(LOG_WARNING, "power_daemon: failed to pause gpu_microvm "
			"(pid %" B_PRId32 "): %s\n", target.pid, strerror(errno));
		return false;
	}

	*_handle = target;
	snooze(kGpuMicrovmPauseSettle);
	syslog(LOG_INFO, "power_daemon: paused gpu_microvm (pid %" B_PRId32 ")\n",
		target.pid);
	return true;
}


void
power_resume_gpu_microvm(const GpuMicrovmHandle* handle)
{
	if (handle == NULL
		|| !verify_gpu_microvm_team(handle->pid, handle->start_time, NULL)) {
		return;
	}

	if (handle->s3_suspended) {
		char reply[64];
		if (send_power_socket_command("RESUME\n", reply, sizeof(reply))
			&& strcmp(reply, "OK\n") == 0) {
			syslog(LOG_INFO, "power_daemon: S3-resumed gpu_microvm "
				"(pid %" B_PRId32 ")\n", handle->pid);
			return;
		}
		syslog(LOG_WARNING, "power_daemon: gpu_microvm RESUME via power.sock "
			"failed; falling back to SIGUSR2\n");
	}

	if (send_signal_retry_eintr((pid_t)handle->pid, SIGUSR2) != 0) {
		syslog(LOG_WARNING, "power_daemon: failed to resume gpu_microvm "
			"(pid %" B_PRId32 "): %s\n", handle->pid, strerror(errno));
		return;
	}

	syslog(LOG_INFO, "power_daemon: resumed gpu_microvm (pid %" B_PRId32 ")\n",
		handle->pid);
}

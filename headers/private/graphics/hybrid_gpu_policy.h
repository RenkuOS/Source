/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Hybrid Multi-GPU (PRIME Offload) & Battery-Aware dGPU Power Policy helpers
 * shared across display hosts, hybrid GPU tools, and Deskbar PowerStatus.
 */
#ifndef _RENKU_HYBRID_GPU_POLICY_H_
#define _RENKU_HYBRID_GPU_POLICY_H_

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __HAIKU__
#include <OS.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define HYBRID_GPU_CONF_DIR		"/boot/system/settings/gpu"
#define HYBRID_GPU_CONF_PATH		"/boot/system/settings/gpu/dgpu.conf"
#define HYBRID_GPU_STATE_PATH		"/var/run/gpu/dgpu"
#define HYBRID_GPU_ACPI_AC_DIR		"/dev/power/acpi_ac"
#define HYBRID_GPU_ACPI_AC_PATH		"/dev/power/acpi_ac/0"
#define HYBRID_GPU_CONF_MAX_BYTES	16384

enum hybrid_gpu_policy {
	HYBRID_GPU_POLICY_AUTO		= 0,	/* AC only (default) */
	HYBRID_GPU_POLICY_ALWAYS_ON	= 1,	/* Always activate dGPU */
	HYBRID_GPU_POLICY_IGPU_ONLY	= 2,	/* Keep dGPU suspended (D3cold) */
};

enum hybrid_gpu_policy_action {
	HYBRID_GPU_POLICY_ACTION_QUERY	= 0,
	HYBRID_GPU_POLICY_ACTION_SET	= 1,
};

/* Return negative errno without -INT32_MIN UB on Haiku (negative errnos). */
static inline int
hybrid_gpu_policy_errno_neg(int err)
{
	if (err == 0)
		return (EIO < 0) ? EIO : -EIO;
	return (err < 0) ? err : -err;
}

static inline const char *
hybrid_gpu_policy_strerror(int err)
{
	if (err == 0)
		return strerror(0);
	if (EINVAL < 0)
		return strerror(err < 0 ? err : -err);
	if (err > 0)
		return strerror(err);
	return strerror(err == INT_MIN ? ENOMEM : -err);
}

static inline int64_t
hybrid_gpu_policy_current_boot_time_sec(void)
{
#ifdef __HAIKU__
	system_info info;
	if (get_system_info(&info) == B_OK && info.boot_time > 0)
		return (int64_t)(info.boot_time / 1000000LL);
	return 0;
#else
	struct timespec mono;
	time_t now;
	if (clock_gettime(CLOCK_MONOTONIC, &mono) == 0) {
		now = time(NULL);
		if (now != (time_t)-1)
			return (int64_t)now - (int64_t)mono.tv_sec;
	}
	return 0;
#endif
}

static inline bool
hybrid_gpu_policy_valid(uint32_t policy)
{
	return policy <= HYBRID_GPU_POLICY_IGPU_ONLY;
}

static inline const char *
hybrid_gpu_policy_name(enum hybrid_gpu_policy policy)
{
	switch (policy) {
		case HYBRID_GPU_POLICY_ALWAYS_ON:	return "on";
		case HYBRID_GPU_POLICY_IGPU_ONLY:	return "off";
		case HYBRID_GPU_POLICY_AUTO:
		default:				return "auto";
	}
}

static inline bool
hybrid_gpu_policy_parse(const char *str, enum hybrid_gpu_policy *out)
{
	if (str == NULL || out == NULL)
		return false;
	if (strcmp(str, "auto") == 0 || strcmp(str, "ac") == 0
		|| strcmp(str, "ac_only") == 0) {
		*out = HYBRID_GPU_POLICY_AUTO;
		return true;
	}
	if (strcmp(str, "on") == 0 || strcmp(str, "always") == 0
		|| strcmp(str, "always_on") == 0 || strcmp(str, "dgpu") == 0) {
		*out = HYBRID_GPU_POLICY_ALWAYS_ON;
		return true;
	}
	if (strcmp(str, "off") == 0 || strcmp(str, "igpu") == 0
		|| strcmp(str, "igpu_only") == 0) {
		*out = HYBRID_GPU_POLICY_IGPU_ONLY;
		return true;
	}
	return false;
}

static inline bool
hybrid_gpu_should_enable(enum hybrid_gpu_policy policy, bool on_ac,
	bool has_dgpu)
{
	if (!has_dgpu)
		return false;
	switch (policy) {
		case HYBRID_GPU_POLICY_ALWAYS_ON:	return true;
		case HYBRID_GPU_POLICY_IGPU_ONLY:	return false;
		case HYBRID_GPU_POLICY_AUTO:
		default:				return on_ac;
	}
}

static inline void
hybrid_gpu_parse_policy_line(char *line, enum hybrid_gpu_policy *result)
{
	size_t len = strlen(line);
	while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'
		|| line[len - 1] == ' ' || line[len - 1] == '\t')) {
		line[--len] = '\0';
	}
	if (strncmp(line, "MODE=", 5) == 0) {
		enum hybrid_gpu_policy parsed;
		if (hybrid_gpu_policy_parse(line + 5, &parsed))
			*result = parsed;
	}
}

/* Read persisted dGPU policy (symlink-safe, line-streaming, bounded). */
static inline enum hybrid_gpu_policy
hybrid_gpu_read_policy_file(const char *path)
{
	int fd;
	struct stat st;
	FILE *fp;
	enum hybrid_gpu_policy result;
	char line[512];

	if (path == NULL || path[0] == '\0')
		path = HYBRID_GPU_CONF_PATH;
	fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return HYBRID_GPU_POLICY_AUTO;

	result = HYBRID_GPU_POLICY_AUTO;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0
		|| st.st_size > HYBRID_GPU_CONF_MAX_BYTES
		|| (st.st_uid != 0 && st.st_uid != geteuid())) {
		close(fd);
		return HYBRID_GPU_POLICY_AUTO;
	}

	fp = fdopen(fd, "r");
	if (fp == NULL) {
		close(fd);
		return HYBRID_GPU_POLICY_AUTO;
	}
	while (fgets(line, sizeof(line), fp) != NULL) {
		size_t len = strlen(line);
		if ((len == 0 || line[len - 1] != '\n') && !feof(fp)) {
			int ch;
			while ((ch = fgetc(fp)) != '\n' && ch != EOF)
				;
		}
		hybrid_gpu_parse_policy_line(line, &result);
	}
	fclose(fp);
	return result;
}

static inline int
hybrid_gpu_policy_write_all(int fd, const char *buf, size_t len)
{
	size_t off = 0;
	while (off < len) {
		ssize_t wn;
		errno = 0;
		wn = write(fd, buf + off, len - off);
		if (wn < 0) {
			if (errno == EINTR)
				continue;
			return hybrid_gpu_policy_errno_neg(errno);
		}
		if (wn == 0)
			return hybrid_gpu_policy_errno_neg(EIO);
		off += (size_t)wn;
	}
	return 0;
}

static inline void
hybrid_gpu_policy_sanitize_str(const char *src, char *dst, size_t cap)
{
	size_t i;
	if (dst == NULL || cap == 0)
		return;
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	for (i = 0; i + 1 < cap && src[i] != '\0'; i++) {
		unsigned char c = (unsigned char)src[i];
		dst[i] = (c >= 0x20U && c < 0x7fU) ? (char)c : ' ';
	}
	dst[i] = '\0';
}

static inline int
hybrid_gpu_policy_mkdir_p(const char *dir, mode_t mode)
{
	char tmp[512];
	size_t len = strlen(dir);
	size_t i;

	if (len == 0 || len >= sizeof(tmp))
		return hybrid_gpu_policy_errno_neg(ENAMETOOLONG);
	memcpy(tmp, dir, len + 1);
	for (i = 1; i <= len; i++) {
		if (tmp[i] == '/' || tmp[i] == '\0') {
			char saved = tmp[i];
			tmp[i] = '\0';
			if (mkdir(tmp, mode) != 0 && errno != EEXIST)
				return hybrid_gpu_policy_errno_neg(errno);
			tmp[i] = saved;
		}
	}
	return 0;
}

static inline int
hybrid_gpu_policy_open_parent_dir(const char *path, const char **out_base,
	bool create)
{
	const char *slash = strrchr(path, '/');
	char dir[512];
	const char *dir_path;
	int dirfd;
	struct stat dst;

	if (slash == NULL) {
		dir_path = ".";
		*out_base = path;
	} else {
		size_t dlen = (size_t)(slash - path);
		if (dlen == 0) {
			dir_path = "/";
		} else {
			if (dlen >= sizeof(dir))
				return hybrid_gpu_policy_errno_neg(ENAMETOOLONG);
			memcpy(dir, path, dlen);
			dir[dlen] = '\0';
			if (create) {
				int merr = hybrid_gpu_policy_mkdir_p(dir, 0755);
				if (merr != 0)
					return merr;
			}
			dir_path = dir;
		}
		*out_base = slash + 1;
	}

	if ((*out_base)[0] == '\0' || strcmp(*out_base, ".") == 0
		|| strcmp(*out_base, "..") == 0) {
		return hybrid_gpu_policy_errno_neg(EINVAL);
	}
	dirfd = open(dir_path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (dirfd < 0)
		return hybrid_gpu_policy_errno_neg(errno);
	if (fstat(dirfd, &dst) != 0 || !S_ISDIR(dst.st_mode)
		|| (dst.st_uid != 0 && dst.st_uid != geteuid())) {
		close(dirfd);
		return hybrid_gpu_policy_errno_neg(EACCES);
	}
	return dirfd;
}

static inline int
hybrid_gpu_policy_atomic_write_file(const char *path, const char *content,
	size_t len)
{
	const char *base = NULL;
	int dirfd = hybrid_gpu_policy_open_parent_dir(path, &base, true);
	char tmpname[256];
	int fd = -1;
	unsigned int attempt;
	int werr;

	if (dirfd < 0)
		return dirfd;
	for (attempt = 0; attempt < 64; attempt++) {
		int tlen = snprintf(tmpname, sizeof(tmpname), ".%s.tmp.%lu.%u",
			base, (unsigned long)getpid(), attempt);
		if (tlen <= 0 || (size_t)tlen >= sizeof(tmpname)) {
			close(dirfd);
			return hybrid_gpu_policy_errno_neg(ENAMETOOLONG);
		}
		fd = openat(dirfd, tmpname,
			O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
		if (fd >= 0)
			break;
		if (errno != EEXIST) {
			int oerr = hybrid_gpu_policy_errno_neg(errno);
			close(dirfd);
			return oerr;
		}
	}
	if (fd < 0) {
		close(dirfd);
		return hybrid_gpu_policy_errno_neg(EEXIST);
	}

	werr = hybrid_gpu_policy_write_all(fd, content, len);
	if (close(fd) != 0 && werr == 0)
		werr = hybrid_gpu_policy_errno_neg(errno);
	if (werr == 0 && renameat(dirfd, tmpname, dirfd, base) != 0)
		werr = hybrid_gpu_policy_errno_neg(errno);
	if (werr != 0)
		(void)unlinkat(dirfd, tmpname, 0);
	close(dirfd);
	return werr;
}

static inline int
hybrid_gpu_write_policy_file(const char *path, enum hybrid_gpu_policy policy)
{
	char content[128];
	int clen;

	if (!hybrid_gpu_policy_valid((uint32_t)policy))
		return hybrid_gpu_policy_errno_neg(EINVAL);
	if (path == NULL || path[0] == '\0')
		path = HYBRID_GPU_CONF_PATH;
	clen = snprintf(content, sizeof(content),
		"# RenkuOS hybrid dGPU policy (auto|on|off)\n"
		"MODE=%s\n", hybrid_gpu_policy_name(policy));
	if (clen <= 0 || (size_t)clen >= sizeof(content))
		return hybrid_gpu_policy_errno_neg(EINVAL);
	return hybrid_gpu_policy_atomic_write_file(path, content, (size_t)clen);
}

/* Returns true if AC is online or device is absent (ENOENT); false on error. */
static inline bool
hybrid_gpu_query_ac_online_at(const char *dev_path)
{
	int fd;
	uint8_t status;
	ssize_t n;

	if (dev_path == NULL || dev_path[0] == '\0')
		dev_path = HYBRID_GPU_ACPI_AC_PATH;
	fd = open(dev_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return errno == ENOENT;
	status = 0;
	do {
		n = read(fd, &status, sizeof(status));
	} while (n < 0 && errno == EINTR);
	close(fd);
	return n == (ssize_t)sizeof(status) && status != 0;
}

static inline bool
hybrid_gpu_query_ac_online_in(const char *dir_path)
{
	DIR *dir;
	struct dirent *ent;
	int adapter_count = 0;
	bool any_online = false;

	if (dir_path == NULL || dir_path[0] == '\0')
		dir_path = HYBRID_GPU_ACPI_AC_DIR;
	dir = opendir(dir_path);
	if (dir == NULL)
		return errno == ENOENT;
	while ((ent = readdir(dir)) != NULL) {
		char entry_path[512];
		int plen;
		if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
			continue;
		plen = snprintf(entry_path, sizeof(entry_path), "%s/%s", dir_path,
			ent->d_name);
		if (plen <= 0 || (size_t)plen >= sizeof(entry_path))
			continue;
		adapter_count++;
		if (hybrid_gpu_query_ac_online_at(entry_path))
			any_online = true;
	}
	closedir(dir);
	return adapter_count == 0 || any_online;
}

static inline bool
hybrid_gpu_query_ac_online(void)
{
	return hybrid_gpu_query_ac_online_in(HYBRID_GPU_ACPI_AC_DIR);
}

/*
 * Publish or remove dGPU state. Intended for a long-running display host
 * daemon: on Haiku it stamps writer PID + monotonic team_info.start_time so
 * Time --update / set_real_time_clock_usecs() cannot hide the menu while
 * the daemon is alive (periodic heartbeats also re-stamp BOOT_TIME); a
 * short-lived tool's PID exits and falls back to BOOT_TIME.
 */
static inline int
hybrid_gpu_write_state_file(const char *path, bool has_dgpu, bool dgpu_active,
	const char *igpu_name, const char *dgpu_name)
{
	char safe_igpu[64];
	char safe_dgpu[64];
	char content[352];
	int64_t boot_sec;
	int clen;
#ifdef __HAIKU__
	team_info tinfo;
	int64_t start_us = 0;
	if (get_team_info(B_CURRENT_TEAM, &tinfo) == B_OK && tinfo.start_time > 0)
		start_us = (int64_t)tinfo.start_time;
#endif

	if (path == NULL || path[0] == '\0')
		path = HYBRID_GPU_STATE_PATH;
	if (!has_dgpu) {
		const char *base = NULL;
		int dirfd = hybrid_gpu_policy_open_parent_dir(path, &base, false);
		struct stat st;
		int uerr = 0;
		if (dirfd < 0)
			return (dirfd == hybrid_gpu_policy_errno_neg(ENOENT)) ? 0 : dirfd;
		if (fstatat(dirfd, base, &st, AT_SYMLINK_NOFOLLOW) == 0) {
			if (S_ISREG(st.st_mode)
				&& (st.st_uid == 0 || st.st_uid == geteuid())) {
				if (unlinkat(dirfd, base, 0) != 0 && errno != ENOENT)
					uerr = hybrid_gpu_policy_errno_neg(errno);
			}
		} else if (errno != ENOENT) {
			uerr = hybrid_gpu_policy_errno_neg(errno);
		}
		close(dirfd);
		return uerr;
	}

	hybrid_gpu_policy_sanitize_str(igpu_name, safe_igpu, sizeof(safe_igpu));
	hybrid_gpu_policy_sanitize_str(dgpu_name, safe_dgpu, sizeof(safe_dgpu));
	boot_sec = hybrid_gpu_policy_current_boot_time_sec();
#ifdef __HAIKU__
	clen = snprintf(content, sizeof(content),
		"HAS_DGPU=1\nACTIVE=%u\nBOOT_TIME=%lld\nPID=%ld\nSTART_TIME=%lld\n"
		"IGPU=%s\nDGPU=%s\n",
		dgpu_active ? 1U : 0U, (long long)boot_sec, (long)getpid(),
		(long long)start_us, safe_igpu, safe_dgpu);
#else
	clen = snprintf(content, sizeof(content),
		"HAS_DGPU=1\nACTIVE=%u\nBOOT_TIME=%lld\nIGPU=%s\nDGPU=%s\n",
		dgpu_active ? 1U : 0U, (long long)boot_sec, safe_igpu, safe_dgpu);
#endif
	if (clen <= 0 || (size_t)clen >= sizeof(content))
		return hybrid_gpu_policy_errno_neg(EINVAL);
	return hybrid_gpu_policy_atomic_write_file(path, content, (size_t)clen);
}

static inline bool
hybrid_gpu_is_present_at(const char *path)
{
	int fd;
	struct stat st;
	char buf[512];
	ssize_t n = -1;
	bool has_dgpu = false;
	bool has_boot_time = false;
	int64_t file_boot_sec = 0;
	int64_t file_pid = 0;
	int64_t file_start_us = 0;
	int64_t cur_boot_sec;
	char *cursor;

	if (path == NULL || path[0] == '\0')
		path = HYBRID_GPU_STATE_PATH;
	fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return false;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)
		&& (st.st_uid == 0 || st.st_uid == geteuid())
		&& st.st_size > 0 && st.st_size < (off_t)sizeof(buf)) {
		n = read(fd, buf, sizeof(buf) - 1);
	}
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = '\0';

	cursor = buf;
	while (*cursor != '\0') {
		char *line = cursor;
		char *nl = strchr(cursor, '\n');
		if (nl != NULL) {
			*nl = '\0';
			cursor = nl + 1;
		} else {
			cursor += strlen(cursor);
		}
		if (strcmp(line, "HAS_DGPU=1") == 0) {
			has_dgpu = true;
		} else if (strncmp(line, "BOOT_TIME=", 10) == 0) {
			char *endp = NULL;
			long long parsed = strtoll(line + 10, &endp, 10);
			if (endp != line + 10 && *endp == '\0' && parsed >= 0) {
				file_boot_sec = (int64_t)parsed;
				has_boot_time = true;
			}
		} else if (strncmp(line, "PID=", 4) == 0) {
			char *endp = NULL;
			long long parsed = strtoll(line + 4, &endp, 10);
			if (endp != line + 4 && *endp == '\0' && parsed > 0)
				file_pid = (int64_t)parsed;
		} else if (strncmp(line, "START_TIME=", 11) == 0) {
			char *endp = NULL;
			long long parsed = strtoll(line + 11, &endp, 10);
			if (endp != line + 11 && *endp == '\0' && parsed > 0)
				file_start_us = (int64_t)parsed;
		}
	}
	if (!has_dgpu)
		return false;
	(void)file_pid;
	(void)file_start_us;
#ifdef __HAIKU__
	if (file_pid > 0 && file_start_us > 0) {
		team_info tinfo;
		if (get_team_info((team_id)file_pid, &tinfo) == B_OK
			&& (int64_t)tinfo.start_time == file_start_us) {
			return true;
		}
	}
#endif
	cur_boot_sec = hybrid_gpu_policy_current_boot_time_sec();
	if (cur_boot_sec > 0) {
		int64_t diff;
		if (!has_boot_time || file_boot_sec <= 0)
			return false;
		diff = cur_boot_sec - file_boot_sec;
		if (diff < -5 || diff > 5)
			return false;
	}
	return true;
}

static inline bool
hybrid_gpu_is_present(void)
{
	return hybrid_gpu_is_present_at(HYBRID_GPU_STATE_PATH);
}

#ifdef __cplusplus
}
#endif

#endif /* _RENKU_HYBRID_GPU_POLICY_H_ */

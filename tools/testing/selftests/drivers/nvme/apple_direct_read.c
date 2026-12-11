// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "../../kselftest.h"

#define PAGE_BYTES	16384
#define FIRST_SEG_BYTES	96
#define READ_ROUNDS	128

static bool on_apple_nvme(dev_t dev)
{
	char path[PATH_MAX];
	char *device, *driver, *parent;
	bool found = false;

	snprintf(path, sizeof(path), "/sys/dev/block/%u:%u",
		 major(dev), minor(dev));
	device = realpath(path, NULL);
	if (!device)
		return false;

	/* Walk from the filesystem's block device to its platform controller. */
	while ((parent = strrchr(device, '/')) && parent != device) {
		int len = snprintf(path, sizeof(path), "%s/driver", device);

		if (len < 0 || len >= (int)sizeof(path))
			break;
		driver = realpath(path, NULL);
		if (driver) {
			found = !strcmp(driver, "/sys/bus/platform/drivers/nvme-apple");
			free(driver);
			if (found)
				break;
		}
		*parent = '\0';
	}
	free(device);
	return found;
}

static uint8_t *map_read_buffer(void)
{
	int fd = memfd_create("apple-nvme-read-buffer", MFD_CLOEXEC);
	uint8_t *buffer;

	if (fd < 0 || ftruncate(fd, PAGE_BYTES) < 0)
		ksft_exit_fail_perror("create read buffer backing");

	buffer = mmap(NULL, 2 * PAGE_BYTES, PROT_NONE,
		      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (buffer == MAP_FAILED)
		ksft_exit_fail_perror("reserve read buffer range");

	/* Map the same page twice so the two physical spans cannot merge. */
	for (size_t offset = 0; offset < 2 * PAGE_BYTES; offset += PAGE_BYTES) {
		if (mmap(buffer + offset, PAGE_BYTES, PROT_READ | PROT_WRITE,
			 MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED)
			ksft_exit_fail_perror("map read buffer page");
	}
	close(fd);
	return buffer;
}

static void write_pattern(int fd, const uint8_t *data)
{
	size_t written = 0;

	while (written < PAGE_BYTES) {
		ssize_t ret = write(fd, data + written, PAGE_BYTES - written);

		if (ret < 0 && errno == EINTR)
			continue;
		if (ret < 0)
			ksft_exit_fail_perror("write temporary file");
		if (!ret)
			ksft_exit_fail_msg("write stopped at byte %zu\n", written);
		written += ret;
	}
	if (fsync(fd) < 0)
		ksft_exit_fail_perror("fsync temporary file");
}

static bool read_matches(int fd, uint8_t *buffer, size_t offset, const uint8_t *expected)
{
	for (unsigned int round = 1; round <= READ_ROUNDS; round++) {
		ssize_t ret;

		memset(buffer + offset, 0, PAGE_BYTES);
		do {
			ret = pread(fd, buffer + offset, PAGE_BYTES, 0);
		} while (ret < 0 && errno == EINTR);

		if (ret < 0) {
			ksft_print_msg("round %u offset %zu: pread errno=%d\n",
				       round, offset, errno);
			return false;
		}
		if (ret != PAGE_BYTES) {
			ksft_print_msg("round %u offset %zu: short read of %zd bytes\n",
				       round, offset, ret);
			return false;
		}
		for (size_t i = 0; i < PAGE_BYTES; i++) {
			if (buffer[offset + i] != expected[i]) {
				ksft_print_msg("round %u offset %zu: mismatch at byte %zu\n",
					       round, offset, i);
				return false;
			}
		}
	}
	return true;
}

int main(int argc, char **argv)
{
	const char *directory = argc == 2 ? argv[1] : "/var/tmp";
	const size_t cross_page_offset = PAGE_BYTES - FIRST_SEG_BYTES;
	uint8_t expected[PAGE_BYTES];
	struct statx align = { 0 };
	char fd_path[64], *path;
	uint8_t *buffer;
	int file, direct;
	struct stat st;

	ksft_print_header();
	if (argc > 2)
		ksft_exit_fail_msg("Usage: %s [DIRECTORY]\n", argv[0]);
	if (sysconf(_SC_PAGESIZE) != PAGE_BYTES)
		ksft_exit_skip("requires 16 KiB system pages\n");
	if (stat(directory, &st) < 0 || !on_apple_nvme(st.st_dev))
		ksft_exit_skip("%s is not directly on an Apple NVMe device\n", directory);

	if (asprintf(&path, "%s/apple-nvme-direct-read.XXXXXX", directory) < 0)
		ksft_exit_fail_perror("build temporary file path");
	file = mkostemp(path, O_CLOEXEC);
	if (file < 0)
		ksft_exit_fail_perror("create temporary file");
	if (unlink(path) < 0)
		ksft_exit_fail_perror("unlink temporary file");
	free(path);

	if (statx(file, "", AT_EMPTY_PATH, STATX_DIOALIGN, &align) < 0)
		ksft_exit_fail_perror("statx STATX_DIOALIGN");
	if (!(align.stx_mask & STATX_DIOALIGN) || !align.stx_dio_mem_align ||
	    !align.stx_dio_offset_align || PAGE_BYTES % align.stx_dio_mem_align ||
	    cross_page_offset % align.stx_dio_mem_align ||
	    PAGE_BYTES % align.stx_dio_offset_align)
		ksft_exit_skip("filesystem direct I/O alignment excludes the 96-byte split\n");

	for (size_t i = 0; i < sizeof(expected); i++)
		expected[i] = i % 251 + 1;
	write_pattern(file, expected);
	snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", file);
	direct = open(fd_path, O_RDONLY | O_DIRECT | O_CLOEXEC);
	if (direct < 0)
		ksft_exit_fail_perror("open O_DIRECT");
	close(file);

	buffer = map_read_buffer();
	ksft_set_plan(2);
	ksft_test_result(read_matches(direct, buffer, 0, expected),
			 "page-aligned direct reads\n");
	ksft_test_result(read_matches(direct, buffer, cross_page_offset, expected),
			 "direct reads crossing a page boundary after 96 bytes\n");
	munmap(buffer, 2 * PAGE_BYTES);
	close(direct);
	ksft_finished();
}

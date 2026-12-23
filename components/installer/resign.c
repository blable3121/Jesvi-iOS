/*
 * A decrypted application has the signature it had when it was encrypted, whose hashes are those of the encrypted pages.
 * The kernel then finds page after page that is not what was signed, and calls the whole process invalid at the first of
 * them (cs_invalid_page()): nobody is told its entitlements any more, so that it has no keychain and no containers of its
 * groups. The hashes of the pages (all of a code directory's others stay right) are therefore made anew when it is
 * installed, in the place they have: nothing moves, and the kernel goes on checking every page.
 *
 * Apple's own signature (CMS) of the directory is broken by that, as it was by the decrypting; no one here asks for it.
 */
#include "resign.h"

#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <CommonCrypto/CommonDigest.h>

#define FAT                     0xcafebabeu
#define MACHO_64                0xfeedfacfu
#define CODE_SIGNATURE          0x1du           /* LC_CODE_SIGNATURE */
#define SUPERBLOB               0xfade0cc0u
#define DIRECTORY               0xfade0c02u
#define DIRECTORY_SIZE          44u             /* the oldest one's */
#define VERSION_LIMIT_64        0x20300u

static uint32_t
be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

/* The hash of kind KIND (a code directory's hashType); how long it is, 0: a kind this does not know. */
static size_t
hash(uint8_t kind, const uint8_t *data, size_t size, uint8_t out[CC_SHA384_DIGEST_LENGTH])
{
	switch (kind) {
	case 1:
		CC_SHA1(data, (CC_LONG)size, out);
		return CC_SHA1_DIGEST_LENGTH;
	case 2:
		CC_SHA256(data, (CC_LONG)size, out);
		return CC_SHA256_DIGEST_LENGTH;
	case 3:                                         /* (SHA-256, cut) */
		CC_SHA256(data, (CC_LONG)size, out);
		return 20;
	case 4:
		CC_SHA384(data, (CC_LONG)size, out);
		return CC_SHA384_DIGEST_LENGTH;
	default:
		return 0;
	}
}

/* The code directory of LENGTH bytes at CD, of the program of SIZE bytes at D, which begins at FROM in the file FD. */
static long
resign_directory(int fd, off_t from, const uint8_t *d, size_t size, const uint8_t *cd, uint32_t length)
{
	uint8_t one[CC_SHA384_DIGEST_LENGTH], *hashes;
	uint32_t at, count, width;
	uint64_t limit, page;
	long wrong = 0;

	if (length < DIRECTORY_SIZE) {
		return 0;
	}
	at = be32(cd + 16);
	count = be32(cd + 28);
	limit = be32(cd + 32);
	width = cd[36];
	if (be32(cd + 8) >= VERSION_LIMIT_64 && length >= 64 && limit == 0) {
		limit = (uint64_t)be32(cd + 56) << 32 | be32(cd + 60);
	}
	if (count == 0 || width == 0 || width != hash(cd[37], cd, 0, one) || at > length || (uint64_t)count * width > length - at || limit > size ||
	    cd[39] > 24) {
		return 0;
	}
	page = cd[39] == 0 ? limit : 1ull << cd[39];    /* (0: all of it is one page) */
	if (page == 0 || (limit + page - 1) / page != count) {
		return 0;
	}
	hashes = malloc((size_t)count * width);
	if (hashes == NULL) {
		return -1;
	}
	memcpy(hashes, cd + at, (size_t)count * width);
	for (uint32_t i = 0; i < count; i++) {
		const uint64_t begin = i * page;

		(void)hash(cd[37], d + begin, (size_t)(limit - begin < page ? limit - begin : page), one);
		if (memcmp(hashes + (size_t)i * width, one, width) != 0) {
			memcpy(hashes + (size_t)i * width, one, width);
			wrong++;
		}
	}
	if (wrong != 0) {
		const off_t place = from + (off_t)(cd - d) + at;
		size_t done = 0, all = (size_t)count * width;

		while (done < all) {
			const ssize_t n = pwrite(fd, hashes + done, all - done, place + (off_t)done);

			if (n <= 0) {
				wrong = -1;
				break;
			}
			done += (size_t)n;
		}
	}
	free(hashes);
	return wrong;
}

/* The 64-bit program of SIZE bytes at D, FROM in the file FD: all of its code directories (one per kind of hash) */
static long
resign_program(int fd, off_t from, const uint8_t *d, size_t size)
{
	const uint8_t *s = NULL;
	uint32_t length = 0, count;
	size_t at = 32;
	long all = 0;

	if (size < 32 || le32(d) != MACHO_64) {
		return 0;
	}
	for (uint32_t i = 0; i < le32(d + 16) && at + 16 <= size; i++) {
		const uint32_t bytes = le32(d + at + 4);

		if (bytes < 8 || bytes > size - at) {
			return 0;
		}
		if (le32(d + at) == CODE_SIGNATURE) {
			const uint32_t offset = le32(d + at + 8);

			length = le32(d + at + 12);
			if (offset >= size || length > size - offset || length < 12) {
				return 0;
			}
			s = d + offset;
			break;
		}
		at += bytes;
	}
	if (s == NULL || be32(s) != SUPERBLOB) {
		return 0;
	}
	length = be32(s + 4) < length ? be32(s + 4) : length;
	count = be32(s + 8);
	for (uint32_t i = 0; i < count && i < 64 && 12 + 8 * (i + 1) <= length; i++) {
		const uint32_t blob = be32(s + 12 + 8 * i + 4);

		if (blob <= length && length - blob >= 8 && be32(s + blob) == DIRECTORY) {
			const uint32_t bytes = be32(s + blob + 4);
			const long n = resign_directory(fd, from, d, size, s + blob, bytes < length - blob ? bytes : length - blob);

			if (n < 0) {
				return -1;
			}
			all += n;
		}
	}
	return all;
}

static int
open_to_write(const char *path)
{
	struct stat st;
	int fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);

	if (fd < 0 && errno == EACCES && lstat(path, &st) == 0 && S_ISREG(st.st_mode) && chmod(path, (st.st_mode & 07777) | S_IWUSR) == 0) {
		fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	}
	return fd;
}

/* (looked at before it is opened for writing: most of an application's files are pictures) */
static bool
looks_like_a_program(const char *path)
{
	uint8_t head[4] = { 0 };
	const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	const bool read_it = fd >= 0 && read(fd, head, sizeof(head)) == sizeof(head);

	if (fd >= 0) {
		close(fd);
	}
	return read_it && (le32(head) == MACHO_64 || be32(head) == FAT);
}

long
resign_file(const char *path)
{
	struct stat st;
	uint8_t *d;
	size_t size;
	long all = 0;
	int fd, why;

	if (!looks_like_a_program(path)) {
		return 0;
	}
	fd = open_to_write(path);
	if (fd < 0) {
		return -1;
	}
	if (fstat(fd, &st) != 0 || (d = mmap(NULL, size = (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0)) == MAP_FAILED) {
		why = errno;
		close(fd);
		errno = why;
		return -1;
	}
	if (size >= 8 && be32(d) == FAT) {
		const uint32_t slices = be32(d + 4);

		for (uint32_t i = 0; i < slices && i < 16 && 8 + 20 * (size_t)(i + 1) <= size && all >= 0; i++) {
			const uint32_t offset = be32(d + 8 + 20 * i + 8), bytes = be32(d + 8 + 20 * i + 12);

			if (offset < size && bytes <= size - offset) {
				const long n = resign_program(fd, (off_t)offset, d + offset, bytes);

				all = n < 0 ? -1 : all + n;
			}
		}
	} else {
		all = resign_program(fd, 0, d, size);
	}
	why = errno;
	munmap(d, size);
	if (close(fd) != 0 && all > 0) {
		return -1;
	}
	errno = why;
	return all;
}

long
resign_tree(const char *path)
{
	char *const paths[] = { (char *)(uintptr_t)path, NULL };
	FTS *tree = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
	FTSENT *e;
	long all = 0;
	int why = 0;

	if (tree == NULL) {
		return -1;
	}
	while ((e = fts_read(tree)) != NULL) {
		if (e->fts_info == FTS_F) {
			const long n = resign_file(e->fts_path);

			if (n < 0) {
				why = errno != 0 ? errno : EIO;
			} else {
				all += n;
			}
		}
	}
	fts_close(tree);
	errno = why;
	return why != 0 ? -1 : all;
}

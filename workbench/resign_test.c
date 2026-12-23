/*
 * components/installer/resign.c, the file itself, on the host: programs made here whose pages are not what their signatures
 * say. "resign_test FILE...": those files are signed anew, and what was wrong is said (a real application's, by hand).
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t CC_LONG;
#define CC_SHA1_DIGEST_LENGTH   20
#define CC_SHA256_DIGEST_LENGTH 32
#define CC_SHA384_DIGEST_LENGTH 48

static uint32_t rol(uint32_t v, int n) { return v << n | v >> (32 - n); }

/* FIPS 180-4's padding: BLOCK for each 64 bytes of DATA and what comes after it */
static void
blocks(const uint8_t *data, size_t size, void (*block)(uint32_t *h, const uint8_t *p), uint32_t *h, int words, uint8_t *out)
{
	uint8_t last[128] = { 0 };
	const size_t rest = size % 64, tail = rest < 56 ? 64 : 128;

	for (size_t i = 0; i + 64 <= size; i += 64) {
		block(h, data + i);
	}
	if (rest != 0) {
		memcpy(last, data + size - rest, rest);
	}
	last[rest] = 0x80;
	for (int i = 0; i < 8; i++) {
		last[tail - 1 - i] = (uint8_t)((uint64_t)size * 8 >> (8 * i));
	}
	for (size_t i = 0; i < tail; i += 64) {
		block(h, last + i);
	}
	for (int i = 0; i < words * 4; i++) {
		out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
	}
}

static uint32_t word(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static void
sha1_block(uint32_t *h, const uint8_t *p)
{
	uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];

	for (int i = 0; i < 80; i++) {
		w[i] = i < 16 ? word(p + 4 * i) : rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
	}
	for (int i = 0; i < 80; i++) {
		const uint32_t f = i < 20 ? ((b & c) | (~b & d)) + 0x5a827999u : i < 40 ? (b ^ c ^ d) + 0x6ed9eba1u :
		    i < 60 ? ((b & c) | (b & d) | (c & d)) + 0x8f1bbcdcu : (b ^ c ^ d) + 0xca62c1d6u;
		const uint32_t t = rol(a, 5) + f + e + w[i];

		e = d; d = c; c = rol(b, 30); b = a; a = t;
	}
	h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

/* the first 32 bits of the cube roots of the first 64 primes, made here with whole numbers */
static uint32_t
sha256_constant(int n)
{
	static uint32_t k[64];

	if (k[0] == 0) {
		int found = 0;

		for (uint32_t p = 2; found < 64; p++) {
			uint32_t q = 2;
			unsigned __int128 low = 0, high = (unsigned __int128)8 << 32;

			while (q * q <= p && p % q != 0) {
				q++;
			}
			if (q * q <= p) {
				continue;
			}
			while (high - low > 1) {                /* the largest r with r^3 <= p << 96 */
				const unsigned __int128 r = (low + high) / 2;

				if (r * r * r <= (unsigned __int128)p << 96) {
					low = r;
				} else {
					high = r;
				}
			}
			k[found++] = (uint32_t)low;
		}
	}
	return k[n];
}

static uint32_t ror(uint32_t v, int n) { return v >> n | v << (32 - n); }

static void
sha256_block(uint32_t *h, const uint8_t *p)
{
	uint32_t w[64], s[8];

	memcpy(s, h, sizeof(s));
	for (int i = 0; i < 64; i++) {
		w[i] = i < 16 ? word(p + 4 * i) : w[i - 16] + w[i - 7] + (ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ w[i - 15] >> 3) +
		    (ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ w[i - 2] >> 10);
	}
	for (int i = 0; i < 64; i++) {
		const uint32_t t = s[7] + (ror(s[4], 6) ^ ror(s[4], 11) ^ ror(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + sha256_constant(i) + w[i];
		const uint32_t u = (ror(s[0], 2) ^ ror(s[0], 13) ^ ror(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));

		memmove(s + 1, s, 7 * sizeof(*s));
		s[4] += t;
		s[0] = t + u;
	}
	for (int i = 0; i < 8; i++) {
		h[i] += s[i];
	}
}

static void
CC_SHA1(const void *data, CC_LONG size, uint8_t *out)
{
	uint32_t h[5] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0 };

	blocks(data, size, sha1_block, h, 5, out);
}

static void
CC_SHA256(const void *data, CC_LONG size, uint8_t *out)
{
	uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };

	blocks(data, size, sha256_block, h, 8, out);
}

static void
CC_SHA384(const void *data, CC_LONG size, uint8_t *out)         /* (not that hash: something of its length) */
{
	CC_SHA256(data, size, out);
	memcpy(out + 32, out, 16);
}

#include "../components/installer/resign.c"

#define CHECK(x) do { if (!(x)) { printf("%s:%d: %s\n", __FILE__, __LINE__, #x); failed = 1; } } while (0)
static int failed;

static void put_be(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void put_le(uint8_t *p, uint32_t v) { p[3] = (uint8_t)(v >> 24); p[2] = (uint8_t)(v >> 16); p[1] = (uint8_t)(v >> 8); p[0] = (uint8_t)v; }

enum { CODE = 5 * 4096 + 100, ALL = CODE + 28 + 3 * 1200 };

/* A program of CODE bytes and its signature: directories with hashes of the kinds 1, 2 and 4, right if FIT; how many pages it has */
static int
program(uint8_t *d, int shift, bool fit)
{
	static const uint8_t kinds[3] = { 1, 2, 4 }, widths[3] = { 20, 32, 48 };
	const uint32_t page = 1u << shift, count = (CODE + page - 1) / page;
	uint8_t *s = d + CODE;

	memset(d, 0, ALL);
	for (int i = 64; i < CODE; i++) {
		d[i] = (uint8_t)(i * 7 + i / 4096);
	}
	put_le(d, MACHO_64);
	put_le(d + 16, 2);
	put_le(d + 32, 0x1b);
	put_le(d + 36, 24);
	put_le(d + 56, CODE_SIGNATURE);
	put_le(d + 60, 16);
	put_le(d + 64, CODE);
	put_le(d + 68, ALL - CODE);
	put_be(s, SUPERBLOB);
	put_be(s + 4, ALL - CODE);
	put_be(s + 8, 2 + 1);
	for (int k = 0; k < 3; k++) {
		uint8_t *cd = s + 36 + k * 1190;

		put_be(s + 12 + 8 * k, k == 0 ? 0 : 0x1000 + (uint32_t)k - 1);
		put_be(s + 12 + 8 * k + 4, (uint32_t)(cd - s));
		put_be(cd, DIRECTORY);
		put_be(cd + 4, 1180);
		put_be(cd + 8, 0x20500);
		put_be(cd + 16, 200);
		put_be(cd + 28, count);
		put_be(cd + 32, CODE);
		cd[36] = widths[k];
		cd[37] = kinds[k];
		cd[39] = (uint8_t)shift;
		for (uint32_t i = 0; i < count && fit; i++) {
			uint8_t h[48];

			(void)hash(kinds[k], d + i * page, i + 1 == count ? CODE - i * page : page, h);
			memcpy(cd + 200 + i * widths[k], h, widths[k]);
		}
	}
	return (int)count;
}

static void
save(const char *path, const uint8_t *d, size_t size, mode_t mode)
{
	const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

	CHECK(fd >= 0 && write(fd, d, size) == (ssize_t)size);
	CHECK(fchmod(fd, mode) == 0);
	close(fd);
}

static bool
same(const char *path, const uint8_t *d, size_t size)
{
	uint8_t *got = malloc(size + 1);
	const int fd = open(path, O_RDONLY);
	const bool is = read(fd, got, size + 1) == (ssize_t)size && memcmp(got, d, size) == 0;

	close(fd);
	free(got);
	return is;
}

int
main(int argc, char **argv)
{
	static uint8_t right[ALL], changed[ALL], fat[8192 + 2 * 32768];
	char dir[] = "/tmp/resign.XXXXXX", path[100], in[120];
	uint8_t h[48];

	CC_SHA1("abc", 3, h);
	CHECK(word(h) == 0xa9993e36 && word(h + 16) == 0x9cd0d89d);
	CC_SHA256("abc", 3, h);
	CHECK(word(h) == 0xba7816bf && word(h + 28) == 0xf20015ad);
	for (int i = 1; i < argc; i++) {
		const long n = resign_file(argv[i]);

		printf("%s: %ld%s%s\n", argv[i], n, n < 0 ? " " : "", n < 0 ? strerror(errno) : "");
	}
	CHECK(mkdtemp(dir) != NULL);
	snprintf(path, sizeof(path), "%s/program", dir);

	/* pages that are not what was signed, with pages of 4 and 16 KiB: only their hashes change */
	for (int shift = 12; shift <= 14; shift += 2) {
		const int count = program(right, shift, true);

		save(path, right, ALL, 0755);
		CHECK(resign_file(path) == 0 && same(path, right, ALL));
		memcpy(changed, right, ALL);
		for (int k = 0; k < 3; k++) {                   /* (as signed when page 1 on were other bytes) */
			static const uint8_t widths[3] = { 20, 32, 48 };

			memset(changed + CODE + 36 + k * 1190 + 200 + widths[k], 0xee, (size_t)(count - 1) * widths[k]);
		}
		save(path, changed, ALL, 0755);
		CHECK(resign_file(path) == 3 * (count - 1) && same(path, right, ALL));
		CHECK(resign_file(path) == 0);
	}
	/* one that may not be written, and one in a file with two programs */
	(void)program(right, 12, true);
	save(path, changed, ALL, 0555);
	(void)program(changed, 12, false);
	save(path, changed, ALL, 0555);
	CHECK(resign_file(path) == 18 && same(path, right, ALL));
	put_be(fat, FAT);
	put_be(fat + 4, 2);
	for (int i = 0; i < 2; i++) {
		put_be(fat + 8 + 20 * i + 8, 8192 + 32768 * (uint32_t)i);
		put_be(fat + 8 + 20 * i + 12, ALL);
		memcpy(fat + 8192 + 32768 * i, i == 0 ? right : changed, ALL);
	}
	save(path, fat, sizeof(fat), 0644);
	CHECK(resign_file(path) == 18);
	memcpy(fat + 8192 + 32768, right, ALL);
	CHECK(same(path, fat, sizeof(fat)));

	/* a whole application: what is no program stays as it is, a link is not followed */
	save(path, changed, ALL, 0644);
	snprintf(in, sizeof(in), "%s/Frameworks", dir);
	CHECK(mkdir(in, 0755) == 0);
	snprintf(in, sizeof(in), "%s/Frameworks/x.dylib", dir);
	save(in, changed, ALL, 0644);
	snprintf(in, sizeof(in), "%s/link", dir);
	CHECK(symlink("/etc/passwd", in) == 0);
	snprintf(in, sizeof(in), "%s/empty", dir);
	save(in, changed, 0, 0644);
	snprintf(in, sizeof(in), "%s/text", dir);
	save(in, (const uint8_t *)"hello", 5, 0444);
	CHECK(resign_tree(dir) == 36);
	CHECK(resign_tree(dir) == 0);
	CHECK(same(in, (const uint8_t *)"hello", 5));
	CHECK(resign_file("/nowhere/at/all") == 0);

	/* broken ones: cut anywhere, and numbers that are not so */
	for (size_t cut = 4; cut < ALL; cut += 97) {
		save(path, changed, cut, 0644);
		(void)resign_file(path);
	}
	srand(1);
	for (int i = 0; i < 4000; i++) {
		static uint8_t broken[ALL];

		memcpy(broken, changed, ALL);
		for (int k = 0; k < 3; k++) {
			const int at = rand() % 3 == 0 ? rand() % 80 : CODE + rand() % 120 + 1190 * (rand() % 3);

			broken[at] = (uint8_t)rand();
		}
		save(path, broken, ALL, 0644);
		(void)resign_file(path);
	}
	snprintf(in, sizeof(in), "rm -r %s", dir);
	CHECK(system(in) == 0);
	printf("resign_test: %s\n", failed ? "FAILED" : "ok");
	return failed;
}

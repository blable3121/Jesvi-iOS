/*
 * A computer's files on their way into the phone: the loader's receiver (arch/arm64/boot/src/drop.c) and /dev/hakios-drop
 * (drivers/board/drop_box.c), compiled as they are and joined by the page they share. What a program reads is what the
 * computer sent, piece by piece; nothing is received that has no place, and a loader's or a kernel's numbers gone wrong
 * reach no memory but the box.
 *
 *   drop_box_test SCENARIO
 */
#include <pthread.h>
#include <unistd.h>

#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- the page, and the kernel's side of it (loader_return.c's functions, on the loader's struct) ---- */

struct kernel_live {
	uint64_t magic5, magic6;
	uint64_t drop, drop_size, drop_full;
	char drop_words[168];
};
#define KERNEL_LIVE_MAGIC5      5
#define KERNEL_LIVE_MAGIC6      6
static struct kernel_live live = { .magic5 = 5, .magic6 = 6 };
static const struct kernel_live *running_live = &live;

uint64_t kvtophys(vm_offset_t va) { return va; }

#pragma GCC diagnostic ignored "-Wunused-function"
#define KERNEL 1
#include "board/drop_box.c"

_Static_assert(sizeof(live.drop_words) == DROP_WORDS + 1, "the words are as long on both sides");

void
loader_drop_open(uint64_t phys, uint64_t size)
{
	live.drop_full = 0;
	live.drop_size = size;
	__atomic_store_n(&live.drop, phys, __ATOMIC_SEQ_CST);
}
uint64_t loader_drop_full(void) { return __atomic_load_n(&live.drop_full, __ATOMIC_ACQUIRE); }
void loader_drop_taken(void) { __atomic_store_n(&live.drop_full, 0, __ATOMIC_RELEASE); }
void loader_drop_say(const char *words) { snprintf(live.drop_words, sizeof(live.drop_words), "%s", words); }

/* ---- what the loader has around drop.c ---- */

#define USB_CHUNK               (1024 * 1024)
#define READ_SYSREG(r)          0
static uint8_t usb_rx_buf[USB_CHUNK];
static uint64_t host_last_cmd;
static char reply[128];                         /* the last answer: OKAY or FAIL and its text */
static uint64_t data_asked;                     /* "DATA": so much may come */
static const uint8_t *host;                     /* what the computer sends, and how much before the cable is pulled */
static uint64_t host_left;
static void (*while_sending)(void);

static void fb_reply(const char *how, const char *text) { snprintf(reply, sizeof(reply), "%s%s", how, text); }
static void fb_reply_data(uint64_t n) { data_asked = n; }
static int64_t
usb_rx(void *to, uint64_t want)
{
	const uint64_t n = MIN(MIN(want, host_left), 100000);   /* (a cable gives less than was asked) */

	if (while_sending != NULL) {
		while_sending();
	}
	memcpy(to, host, n);
	host += n;
	host_left -= n;
	return n == 0 ? -1 : (int64_t)n;
}
static int
number_given(const char **text, unsigned base, uint64_t *value)
{
	char *end;

	*value = strtoull(*text, &end, (int)base);
	if (end == *text) {
		return 0;
	}
	*text = end;
	return 1;
}
static void
format_into(char *text, uint32_t size, const char *format, uint64_t a, uint64_t b)
{
	CHECK(strcmp(format, "%x %x") == 0, "%s", format);
	snprintf(text, size, "%llx %llx", (unsigned long long)a, (unsigned long long)b);
}
#include "src/drop.c"

static const char *
send_piece(const void *piece, uint64_t length)
{
	char size[20];

	snprintf(size, sizeof(size), "%08llx", (unsigned long long)length);
	host = piece;
	host_left = length;
	data_asked = 0;
	drop_receive(size);
	return reply;
}

/* ---- the scenarios ---- */

#define NODE    "hakios-drop"
#define FILE_BYTES      (11u * 1024 * 1024 + 12345)
static uint8_t *file, *there;
static uint64_t arrived;

static void *
program(void *unused __unused)
{
	while (arrived < FILE_BYTES) {
		size_t done = 0;

		CHECK(fake_dev_pread(NODE, there + arrived, MIN(FILE_BYTES - arrived, 3000001), 0, &done) == 0, "a read fails");
		arrived += done;
	}
	return NULL;
}

/* A file of several pieces, read in bites of another size while it comes. */
static void
a_file(void)
{
	pthread_t reader;
	uint64_t sent = 0, refused = 0;
	char told[96], many[300] = { 0 };

	hakios_drop_init();
	drop_told(told, sizeof(told));
	CHECK(strcmp(told, "0 0") == 0, "with nobody there: %s", told);
	CHECK(strncmp(send_piece("x", 1), "FAILa kernel", 12) == 0 && data_asked == 0, "with nobody there: %s", reply);
	CHECK(fake_dev_open(NODE, 0) == 0, "open");
	CHECK(fake_dev_open(NODE, 0) == EBUSY, "a second one");
	drop_told(told, sizeof(told));
	CHECK(strcmp(told, "400000 0") == 0, "%s", told);
	drop_words(told, 0);
	CHECK(strcmp(told, "ready") == 0, "%s", told);
	file = malloc(FILE_BYTES);
	there = calloc(1, FILE_BYTES);
	for (uint32_t i = 0; i < FILE_BYTES; i++) {
		file[i] = (uint8_t)(i * 2654435761u >> 13);
	}
	pthread_create(&reader, NULL, program, NULL);
	while (sent < FILE_BYTES) {
		const uint64_t n = MIN(FILE_BYTES - sent, live.drop_size);

		if (strcmp(send_piece(file + sent, n), "OKAY") == 0) {
			sent += n;
		} else {
			CHECK(strcmp(reply, "FAILfull") == 0 && data_asked == 0, "%s", reply);
			refused++;
			usleep(100);
		}
	}
	pthread_join(reader, NULL);
	CHECK(memcmp(file, there, FILE_BYTES) == 0, "what came is not what was sent");
	CHECK(refused != 0, "no piece had to wait");
	CHECK(fake_dev_write(NODE, "installing 45 %\nmore", 20) == 0, "write");
	drop_words(told, 0);
	CHECK(strcmp(told, "installing 45 %") == 0, "%s", told);
	drop_words(told, 1);
	CHECK(told[0] == 0, "%s", told);
	for (unsigned i = 0; i < sizeof(many) - 1; i++) {
		many[i] = (char)('a' + i % 26);
	}
	CHECK(fake_dev_write(NODE, many, sizeof(many) - 1) == 0, "write");
	for (unsigned i = 0; i < 3; i++) {
		const size_t n = i < 2 ? 56 : 167 - 112;

		drop_words(told, i);
		CHECK(strlen(told) == n && strncmp(told, many + 56 * i, n) == 0, "part %u: %s", i, told);
	}
	CHECK(fake_dev_close(NODE) == 0, "close");
	CHECK(strncmp(send_piece("x", 1), "FAILa kernel", 12) == 0, "closed: %s", reply);
}

static void close_it(void) { (void)fake_dev_close(NODE); while_sending = NULL; }

/* The cable pulled in the middle, sizes that have no place, numbers of the page that cannot be true. */
static void
wrong(void)
{
	static uint8_t piece[5 << 20];
	uint8_t back[64];
	size_t done = 0;

	hakios_drop_init();
	CHECK(fake_dev_open(NODE, 0) == 0, "open");
	host = piece;
	host_left = 200000;
	drop_receive("00100000");
	CHECK(strcmp(reply, "FAILshort download") == 0 && live.drop_full == 0, "%s, %llu", reply, (unsigned long long)live.drop_full);
	CHECK(strcmp(send_piece(piece, live.drop_size + 1), "FAILbad size") == 0 && data_asked == 0, "%s", reply);
	for (unsigned i = 0; i < 4; i++) {
		static const char *const texts[] = { "", "0", "12x", "ffffffffffffffff" };

		data_asked = 0;
		drop_receive(texts[i]);
		CHECK(strcmp(reply, "FAILbad size") == 0 && data_asked == 0, "\"%s\": %s", texts[i], reply);
	}
	while_sending = close_it;
	CHECK(strcmp(send_piece(piece, 300000), "FAILclosed") == 0 && live.drop_full == 0, "closed meanwhile: %s", reply);
	CHECK(fake_dev_open(NODE, 0) == 0, "open again");
	live.drop_full = ~0ull;         /* (a loader gone wrong) */
	for (uint64_t all = 0; live.drop_full != 0; all += done) {
		CHECK(fake_dev_pread(NODE, piece, 1 << 20, 0, &done) == 0 && all <= live.drop_size, "read past the box");
	}
	live.drop_size = 32ull << 20;   /* (a kernel gone wrong) */
	CHECK(strncmp(send_piece(piece, 1), "FAILa kernel", 12) == 0, "a box that large: %s", reply);
	live.drop_size = 4 << 20;
	live.drop += 8;
	CHECK(strncmp(send_piece(piece, 1), "FAILa kernel", 12) == 0, "a box there: %s", reply);
	live.drop -= 8;
	live.magic6 = 0;                /* (a kernel from before this) */
	CHECK(strncmp(send_piece(piece, 1), "FAILa kernel", 12) == 0, "no such page: %s", reply);
	live.magic6 = 6;
	memset(live.drop_words, 'w', sizeof(live.drop_words));  /* (words without an end) */
	for (unsigned i = 0; i < 3; i++) {
		char told[DROP_WORDS_AT_ONCE + 1];

		drop_words(told, i);
		CHECK(strlen(told) == (i < 2 ? 56 : 55), "%zu", strlen(told));
	}
	CHECK(fake_dev_pread(NODE, back, sizeof(back), 0, &done) == 0 && done == 0, "%zu bytes with none there", done);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = { { "a_file", a_file }, { "wrong", wrong } };

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
		}
	}
	return failures != 0;
}

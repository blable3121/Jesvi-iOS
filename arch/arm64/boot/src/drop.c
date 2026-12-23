/* Part of the loader (included by loader.c, not compiled alone): files for the system that runs, from a computer. */
/*
 * While a kernel runs, "download:" goes into the box a program in it has open (/dev/hakios-drop, drivers/board/drop_box.c):
 * one piece, no larger than the box, and only when the last one has been read; until then the answer is DROP_FULL, and the
 * computer asks again.
 *
 *   getvar drop           SIZE FULL, in hex: the box's (0: no program has it open), and the bytes in it
 *   getvar words0         ... words1, words2: what the program says, in parts
 */
#define DROP_BOX_MOST   (16ull << 20)
#define DROP_FULL       "full"
#define DROP_WORDS_AT_ONCE      56

/* The page's fields if there is a box whose numbers can be true; else NULL. */
static volatile struct kernel_live *
drop_box(void)
{
	volatile struct kernel_live *live = (volatile struct kernel_live *)(uintptr_t)running_live;

	if (live == NULL || live->magic5 != KERNEL_LIVE_MAGIC5 || live->magic6 != KERNEL_LIVE_MAGIC6) {
		return NULL;
	}
	return live->drop != 0 && (live->drop & 0xfff) == 0 && live->drop_size != 0 && live->drop_size <= DROP_BOX_MOST ? live : NULL;
}

/* "getvar drop" into TEXT. */
static void
drop_told(char *text, uint32_t size)
{
	volatile struct kernel_live *live = drop_box();

	format_into(text, size, "%x %x", live != NULL ? live->drop_size : 0, live != NULL ? live->drop_full : 0);
}

/* "getvar wordsN" into TEXT: the words, DROP_WORDS_AT_ONCE at a time (an answer is that short). */
static void
drop_words(char text[DROP_WORDS_AT_ONCE + 1], uint32_t part)
{
	volatile struct kernel_live *live = drop_box();
	uint32_t n = 0;

	for (uint32_t i = 0; live != NULL && i < sizeof(live->drop_words) - 1 && n < DROP_WORDS_AT_ONCE; i++) {
		const char c = live->drop_words[i];

		if (c < ' ' || c > '~') {
			break;
		}
		if (i >= part * DROP_WORDS_AT_ONCE) {
			text[n++] = c;
		}
	}
	text[n] = 0;
}

/* "download:SIZE": why not, or NULL and *TOTAL bytes may come. */
static const char *
drop_refused(const char *size_text, uint64_t *total)
{
	volatile struct kernel_live *live = drop_box();

	if (live == NULL) {
		return "a kernel is running (oem stop ends it)";
	}
	if (!number_given(&size_text, 16, total) || *size_text != 0 || *total == 0 || *total > live->drop_size) {
		return "bad size";
	}
	return live->drop_full != 0 ? DROP_FULL : NULL;
}

static void
drop_receive(const char *size_text)
{
	volatile struct kernel_live *live = drop_box();
	uint64_t total = 0, got = 0;
	const char *why = drop_refused(size_text, &total);
	uint8_t *to;

	if (why != NULL) {
		fb_reply("FAIL", why);
		return;
	}
	to = (uint8_t *)(uintptr_t)live->drop;
	fb_reply_data(total);
	while (got < total) {
		const uint64_t want = total - got > USB_CHUNK ? USB_CHUNK : total - got;
		const int64_t r = usb_rx(usb_rx_buf, want);

		if (r <= 0 || (uint64_t)r > want) {
			break;
		}
		memcpy(to + got, usb_rx_buf, (size_t)r);
		got += (uint64_t)r;
		host_last_cmd = READ_SYSREG(CNTVCT_EL0);
	}
	/* (closed meanwhile: nobody reads it, and the next one to open it begins with an empty box) */
	if (got != total || drop_box() != live || live->drop != (uint64_t)(uintptr_t)to) {
		fb_reply("FAIL", got != total ? "short download" : "closed");
		return;
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	live->drop_full = total;
	fb_reply("OKAY", "");
}

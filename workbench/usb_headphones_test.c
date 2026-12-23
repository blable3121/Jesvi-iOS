/*
 * Headphones in the USB port (drivers/board/usb_headphones.c, xhci.c, usb_audio.c), run as they are against a model of the
 * controller -- its registers, the rings it is given, the events it says things with -- with a pair of headphones on it:
 * what they say of themselves is read, they are set up, and Darwin's samples come out of them, all and in order. And the
 * port is the loader's again afterwards, whatever went wrong.
 *
 *   usb_headphones_test SCENARIO
 */
#include <stdarg.h>
#include <unistd.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/usb_audio.c"
#include "board/xhci.c"
#undef CLASS_AUDIO
#include "board/usb_headphones.c"

extern char log_text[];
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- descriptors ------------------------------------------------------------------------------------------- */

/* a small adapter of the class 1.0 at full speed: 16 and 24 bits, a microphone, buttons */
static const uint8_t adapter[] = {
	9, 2, 0, 0, 4, 1, 0, 0xa0, 50,
	9, 4, 0, 0, 0, 1, 1, 0, 0,                                      /* audio control */
	10, 0x24, 1, 0x00, 0x01, 71, 0, 2, 1, 2,
	12, 0x24, 2, 1, 0x01, 0x01, 0, 2, 3, 0, 0, 0,                   /* 1: from USB */
	10, 0x24, 6, 9, 1, 1, 0x01, 0x02, 0x02, 0,                      /* 9: a mute for all, a volume left and right */
	9, 0x24, 3, 3, 0x02, 0x03, 0, 9, 0,                             /* 3: headphones */
	12, 0x24, 2, 4, 0x01, 0x02, 0, 1, 0, 0, 0, 0,                   /* 4: a microphone */
	9, 0x24, 6, 10, 4, 1, 0x03, 0, 0,
	9, 0x24, 3, 7, 0x01, 0x01, 0, 10, 0,                            /* 7: to USB */
	9, 4, 1, 0, 0, 1, 2, 0, 0,
	9, 4, 1, 1, 1, 1, 2, 0, 0,                                      /* 16 bits, 44100 and 48000 */
	7, 0x24, 1, 1, 1, 0x01, 0x00,
	14, 0x24, 2, 1, 2, 2, 16, 2, 0x44, 0xac, 0, 0x80, 0xbb, 0,
	9, 5, 0x03, 0x09, 200, 0, 1, 0, 0,
	7, 0x25, 1, 0x01, 1, 1, 0,
	9, 4, 1, 2, 1, 1, 2, 0, 0,                                      /* 24 bits, 48000 and 96000 */
	7, 0x24, 1, 1, 1, 0x01, 0x00,
	14, 0x24, 2, 1, 2, 3, 24, 2, 0x80, 0xbb, 0, 0x00, 0x77, 1,
	9, 5, 0x03, 0x09, 0x46, 0x02, 1, 0, 0,
	7, 0x25, 1, 0x01, 1, 1, 0,
	9, 4, 2, 0, 0, 1, 2, 0, 0,
	9, 4, 2, 1, 1, 1, 2, 0, 0,                                      /* the microphone's way */
	7, 0x24, 1, 7, 1, 0x01, 0x00,
	11, 0x24, 2, 1, 1, 2, 16, 1, 0x80, 0xbb, 0,
	9, 5, 0x82, 0x05, 100, 0, 1, 0, 0,
	7, 0x25, 1, 0x01, 0, 0, 0,
	9, 4, 3, 0, 1, 3, 0, 0, 0,                                      /* buttons */
	9, 0x21, 0x11, 0x01, 0, 1, 0x22, 40, 0,
	7, 5, 0x81, 3, 4, 0, 10,
};

/* one of the class 2.0 at high speed, with a clock of its own that it tells about */
static const uint8_t converter[] = {
	9, 2, 0, 0, 2, 1, 0, 0x80, 50,
	8, 11, 0, 2, 1, 0, 0x20, 0,
	9, 4, 0, 0, 0, 1, 1, 0x20, 0,
	9, 0x24, 1, 0x00, 0x02, 1, 64, 0, 0,
	8, 0x24, 0x0a, 41, 3, 7, 0, 0,                                  /* 41: the clock */
	8, 0x24, 0x0b, 40, 1, 41, 3, 0,                                 /* 40: a choice of one */
	17, 0x24, 2, 2, 0x01, 0x01, 0, 40, 2, 3, 0, 0, 0, 0, 0, 0, 0,
	18, 0x24, 6, 10, 2, 0x0f, 0, 0, 0, 0x0c, 0, 0, 0, 0x0c, 0, 0, 0, 0,
	12, 0x24, 3, 20, 0x02, 0x03, 0, 10, 40, 0, 0, 0,
	9, 4, 1, 0, 0, 1, 2, 0x20, 0,
	9, 4, 1, 1, 2, 1, 2, 0x20, 0,
	16, 0x24, 1, 2, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0,
	6, 0x24, 2, 1, 4, 32,
	7, 5, 0x05, 0x05, 0x00, 0x02, 1,
	8, 0x25, 1, 0, 0, 0, 0, 0,
	7, 5, 0x85, 0x11, 4, 0, 4,
};

/*
 * An adapter of the class 3.0 at full speed, as it describes itself (3654:5678, one configuration only): 24 bits or 16, no
 * room in a packet for more than 48 frames, a mixer that puts the microphone into the ears, two power domains
 */
static const uint8_t newer[] = {
	9, 2, 0xd4, 1, 4, 1, 0, 0x80, 0x19,
	8, 0x0b, 0, 3, 1, 1, 0x30, 0,
	9, 4, 0, 0, 0, 1, 1, 0x30, 0,
	0x0a, 0x24, 1, 4, 0xcb, 0, 1, 0, 0, 0,
	0x14, 0x24, 2, 1, 1, 1, 0, 9, 0, 0, 0, 0, 0x20, 0, 0, 0, 0, 0, 0, 0,
	0x13, 0x24, 7, 2, 8, 3, 0, 0, 0, 0x0c, 0, 0, 0, 0x0c, 0, 0, 0, 0, 0,
	0x13, 0x24, 3, 3, 2, 4, 4, 2, 9, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	0x14, 0x24, 2, 4, 2, 4, 3, 0x0a, 0, 0, 0, 0, 0x10, 0, 0, 0, 0, 0, 0, 0,
	0x0f, 0x24, 7, 5, 4, 3, 0, 0, 0, 0x0c, 0, 0, 0, 0, 0,
	0x13, 0x24, 3, 6, 1, 1, 0, 5, 0x0a, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	0x0f, 0x24, 7, 7, 4, 3, 0, 0, 0, 0x0c, 0, 0, 0, 0, 0,
	0x10, 0x24, 5, 8, 2, 1, 7, 0x20, 0, 0, 0, 0, 0, 0, 0, 0,
	0x0c, 0x24, 0x0b, 9, 3, 7, 0, 0, 0, 0, 0, 0,
	0x0c, 0x24, 0x0b, 0x0a, 3, 7, 0, 0, 0, 0, 0, 0,
	0x0d, 0x24, 0x10, 0x28, 0x58, 2, 0x70, 0x17, 2, 1, 3, 0, 0,
	0x0d, 0x24, 0x10, 0x29, 0x58, 2, 0x70, 0x17, 2, 4, 6, 0, 0,
	9, 4, 1, 0, 0, 1, 2, 0x30, 4,
	9, 4, 1, 1, 1, 1, 2, 0x30, 4,
	0x17, 0x24, 1, 1, 5, 0, 0, 0, 0x20, 0, 1, 0, 0, 0, 0, 0, 0, 0, 3, 0x18, 0, 0, 0,
	7, 5, 3, 0x0d, 0x20, 1, 1,
	0x0a, 0x25, 1, 0, 0, 0, 0, 1, 0x64, 0,
	9, 4, 1, 2, 1, 1, 2, 0x30, 4,
	0x17, 0x24, 1, 1, 5, 0, 0, 0, 0x20, 0, 1, 0, 0, 0, 0, 0, 0, 0, 2, 0x10, 0, 0, 0,
	7, 5, 3, 0x0d, 0xc0, 0, 1,
	0x0a, 0x25, 1, 0, 0, 0, 0, 1, 0x64, 0,
	9, 4, 2, 0, 0, 1, 2, 0x30, 5,
	9, 4, 2, 1, 1, 1, 2, 0x30, 5,
	0x17, 0x24, 1, 6, 5, 0, 0, 0, 0x10, 0, 1, 0, 0, 0, 0, 0, 0, 0, 2, 0x10, 0, 0, 0,
	7, 5, 0x83, 0x0d, 0x60, 0, 1,
	0x0a, 0x25, 1, 0, 0, 0, 0, 1, 0x64, 0,
	9, 4, 2, 2, 1, 1, 2, 0x30, 5,
	0x17, 0x24, 1, 6, 5, 0, 0, 0, 0x10, 0, 1, 0, 0, 0, 0, 0, 0, 0, 3, 0x18, 0, 0, 0,
	7, 5, 0x83, 0x0d, 0x90, 0, 1,
	0x0a, 0x25, 1, 0, 0, 0, 0, 1, 0x64, 0,
	9, 4, 3, 0, 1, 3, 0, 0, 0,
	9, 0x21, 1, 2, 0, 1, 0x22, 0x41, 0,
	7, 5, 0x82, 3, 8, 0, 1,
};

static uint8_t configuration[512];
static uint32_t configuration_length;

static void
headphones_are(const uint8_t *d, uint32_t length)
{
	memcpy(configuration, d, length);
	configuration[2] = (uint8_t)length;
	configuration[3] = (uint8_t)(length >> 8);
	configuration_length = length;
}

/* ---- the kernel's and the phone's part ---------------------------------------------------------------------- */

#define BASE            0x10e00000ul
#define OP              (BASE + 0x20)
#define RT              (BASE + 0x1000)
#define DB              (BASE + 0x2000)
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size __unused, unsigned int f __unused) { return phys; }
uint64_t kvtophys(vm_offset_t va) { return va; }
void FlushPoC_DcacheRegion(vm_offset_t va __unused, size_t length __unused) { }
static struct hakios_board phone = { .soc = "exynos990" };
const struct hakios_board *hakios_board(void) { return &phone; }

static bool loader_keeps, lent, powered, turned, plugged, high;
static unsigned borrowed, ends;
static int in_port = HAKIOS_PORT_EMPTY;
static hakios_audio_sink_t sink;

bool
loader_usb_borrow(bool want)
{
	lent = want && !loader_keeps;
	borrowed += lent;
	return lent || !want;
}
int hakios_max77705_port(void) { return in_port; }
bool
hakios_max77705_power(bool on)
{
	CHECK(!on || lent, "5 V while the port is the loader's");
	powered = on;
	return true;
}
bool hakios_max77705_lines(void) { return true; }
static unsigned looks;
bool hakios_max77705_look(void) { looks++; return true; }
void hakios_max77705_say(void) { }
void hakios_max77705_left(void) { }
vm_offset_t
hakios_dwc3_host(void)
{
	CHECK(lent, "the controller touched while it is the loader's");
	turned = true;
	return BASE;
}
void hakios_dwc3_host_end(void) { turned = false; ends++; }
void hakios_audio_set_headphones(hakios_audio_sink_t s) { __atomic_store_n(&sink, s, __ATOMIC_SEQ_CST); }
static uint32_t volume_below;
bool
hakios_audio_volume(uint32_t *below, bool *muted, uint32_t *generation)
{
	*below = volume_below;
	*muted = false;
	*generation = 1;
	return true;
}

/* ---- the controller ----------------------------------------------------------------------------------------- */

static uint32_t cmd, sts = STS_HALTED, portsc[2];
static uint64_t crcr, dcbaap, erstba, erdp;
static uint32_t event_put, event_is;            /* where its next event goes, and the cycle it has */
static uint64_t command_from;
static uint32_t command_is;
static struct { uint64_t from; uint32_t is; bool on, bad; unsigned kind, packet, interval; } ep[32];
static bool addressed, hang;
static uint64_t began;                          /* when the first packet of sound was asked for */
static uint64_t turns;                          /* packets' turns that have passed */

static void
event(uint64_t what, uint32_t status, uint32_t kind)
{
	const uint64_t at = *(uint64_t *)erstba + 16 * event_put;
	uint32_t *e = (uint32_t *)at;

	CHECK(*(uint32_t *)(erstba + 8) == 256, "the event ring's size");
	e[0] = (uint32_t)what;
	e[1] = (uint32_t)(what >> 32);
	e[2] = status;
	__sync_synchronize();
	e[3] = kind | event_is;
	if (++event_put == 256) {
		event_put = 0;
		event_is ^= 1;
	}
}

/* The TRB at *FROM if it is the controller's (a link followed); NULL: there is none. */
static uint32_t *
trb(uint64_t *from, uint32_t *is)
{
	for (;;) {
		uint32_t *t = (uint32_t *)*from;

		if ((t[3] & 1) != *is) {
			return NULL;
		}
		if (TRB_KIND(t[3]) != LINK) {
			*from += 16;
			return t;
		}
		CHECK(t[3] & TRB_TOGGLE, "a link that does not turn");
		*from = (uint64_t)t[1] << 32 | t[0];
		*is ^= 1;
	}
}

static uint32_t *
context(uint64_t from, unsigned n)
{
	return (uint32_t *)(from + 64 * n);
}

static void
endpoint_from(uint64_t inputs, unsigned dci)
{
	const uint32_t *c = context(inputs, dci + 1);

	ep[dci].on = true;
	ep[dci].bad = false;
	ep[dci].interval = c[0] >> 16 & 0xff;
	ep[dci].kind = c[1] >> 3 & 7;
	ep[dci].packet = c[1] >> 16;
	ep[dci].from = ((uint64_t)c[3] << 32 | c[2]) & ~15ull;
	ep[dci].is = c[2] & 1;
	memcpy(context(((uint64_t *)dcbaap)[1], dci), c, 64);
}

static void
commands_done(void)
{
	uint32_t *t;

	while ((t = trb(&command_from, &command_is)) != NULL) {
		const uint64_t what = (uint64_t)t[1] << 32 | t[0];
		uint32_t code = SUCCESS;

		switch (TRB_KIND(t[3])) {
		case ENABLE_SLOT:
			break;
		case ADDRESS_DEVICE:
			CHECK(context(what, 0)[1] == 3, "what counts: %x", context(what, 0)[1]);
			CHECK(context(what, 1)[0] == ((high ? 3u : 1u) << 20 | 1u << 27) && context(what, 1)[1] == 1u << 16, "the device: %x %x",
			    context(what, 1)[0], context(what, 1)[1]);
			endpoint_from(what, 1);
			CHECK(ep[1].kind == 4 && ep[1].packet == 64, "endpoint 0: %u %u", ep[1].kind, ep[1].packet);
			addressed = true;
			break;
		case EVALUATE:
			ep[1].packet = context(what, 2)[1] >> 16;
			break;
		case CONFIGURE:
			for (unsigned dci = 2; dci < 32; dci++) {
				if (context(what, 0)[1] >> dci & 1) {
					endpoint_from(what, dci);
					CHECK(context(what, 1)[0] >> 27 >= dci, "the last of them: %u", context(what, 1)[0] >> 27);
				}
			}
			break;
		case RESET_ENDPOINT:
			ep[t[3] >> 16 & 31].bad = false;
			break;
		case SET_DEQUEUE:
			ep[t[3] >> 16 & 31].from = what & ~15ull;
			ep[t[3] >> 16 & 31].is = what & 1;
			break;
		default:
			CHECK(false, "command %u", TRB_KIND(t[3]));
			code = 5;
		}
		event((uint64_t)(uintptr_t)t, code << 24, TRB(COMMAND_EVENT) | 1u << 24);
	}
}

/* ---- the headphones ------------------------------------------------------------------------------------------ */

static char asked[4096];                        /* what was asked of them, but for descriptors */
static bool stubborn;                           /* they refuse what is not in the standard */
static uint32_t clock_is = 44100;
static bool clock_fixed;
static uint8_t cluster_channels = 2;
static uint8_t endpoint0 = 64;

/* A request answered: the bytes, or -1: refused. */
static int
answer(const uint8_t *s, uint8_t *data)
{
	const unsigned value = s[2] | s[3] << 8, index = s[4] | s[5] << 8, length = s[6] | s[7] << 8;
	const uint8_t device[18] = { 18, 1, 0, 2, 0, 0, 0, endpoint0, 0x34, 0x12, 0x78, 0x56, 0, 1, 0, 0, 0, 1 };
	const bool v3 = configuration_length == sizeof(newer), v2 = configuration_length == sizeof(converter) || v3;

	if (s[0] == 0x80 && s[1] == 6) {
		const uint8_t *d = value >> 8 == 1 ? device : configuration;
		const uint32_t there = value >> 8 == 1 ? 18 : configuration_length;

		if (value >> 8 > 2 || (value & 0xff) != 0) {
			return -1;
		}
		memcpy(data, d, MIN(there, length));
		return (int)MIN(there, length);
	}
	snprintf(asked + strlen(asked), sizeof(asked) - strlen(asked), "%02x.%02x %04x %04x %u", s[0], s[1], value, index, length);
	for (unsigned i = 0; !(s[0] & 0x80) && i < length; i++) {
		snprintf(asked + strlen(asked), sizeof(asked) - strlen(asked), "%c%02x", i == 0 ? ':' : ' ', data[i]);
	}
	strcat(asked, "\n");
	if (stubborn && (s[0] & 0x60)) {
		return -1;
	}
	if (s[0] == 0xa1 && !v2 && s[1] == 0x83 && value >> 8 == 2) {
		data[0] = 0x00;
		data[1] = 0x06;                 /* 6 dB over full */
		return 2;
	}
	if (s[0] == 0xa1 && v2 && s[1] == 2 && value >> 8 == 2) {
		static const uint8_t ranges[8] = { 1, 0, 0x00, 0x81, 0x80, 0xff, 0x80, 0x00 };  /* -127 to -0.5 dB */

		memcpy(data, ranges, 8);
		return 8;
	}
	if (v3 && s[0] == 0xa1 && s[1] == 6 && value == 0x20 && index == 0 && cluster_channels != 0) {
		const uint8_t cluster[7] = { 23, 0, 0x25, 1, 0x20, 0, cluster_channels };

		memcpy(data, cluster, MIN(7, length));
		return (int)MIN(7, length);
	}
	if (v2 && value == 0x0100 && index == (v3 ? 0x0900 : 0x2900)) {
		if (s[0] == 0x21 && !clock_fixed) {
			clock_is = data[0] | data[1] << 8 | (uint32_t)data[2] << 16;
		} else if (s[0] == 0xa1) {
			memcpy(data, &clock_is, 4);
			return 4;
		} else if (clock_fixed) {
			return -1;
		}
	}
	return s[0] & 0x80 ? -1 : (int)length;
}

static void
control_done(void)
{
	uint32_t *t;
	uint8_t data[4096];
	int moved = 0;

	while (!ep[1].bad && (t = trb(&ep[1].from, &ep[1].is)) != NULL) {
		static uint8_t setup[8];
		const uint64_t what = (uint64_t)t[1] << 32 | t[0];
		const unsigned length = t[2] & 0x1ffff;

		switch (TRB_KIND(t[3])) {
		case SETUP:
			memcpy(setup, t, 8);
			CHECK((t[3] & TRB_INLINE) && t[2] == 8, "a request: %x %x", t[2], t[3]);
			CHECK((t[3] >> 16 & 3) == ((setup[6] | setup[7]) == 0 ? 0u : setup[0] & 0x80 ? 3u : 2u), "which way: %x", t[3]);
			if ((setup[6] | setup[7]) == 0) {
				moved = answer(setup, data);
			}
			break;
		case DATA:
			CHECK(length == (unsigned)(setup[6] | setup[7] << 8), "%u bytes for a request of %u", length, setup[6] | setup[7] << 8);
			CHECK(!(t[3] & TRB_IN) == !(setup[0] & 0x80), "the data's way");
			if (setup[0] & 0x80) {
				moved = answer(setup, data);
				if (moved > 0) {
					memcpy((void *)what, data, (size_t)moved);
				}
			} else {
				memcpy(data, (void *)what, length);
				moved = answer(setup, data);
			}
			if (moved >= 0) {
				event((uint64_t)(uintptr_t)t, (moved < (int)length ? SHORT_PACKET : SUCCESS) << 24 | (length - (unsigned)moved),
				    TRB(TRANSFER_EVENT) | 1u << 24 | 1u << 16);
			}
			break;
		case STATUS:
			CHECK(!(t[3] & TRB_IN) == ((setup[0] & 0x80) && (setup[6] | setup[7]) != 0), "the answer's way");
			if (moved >= 0) {
				event((uint64_t)(uintptr_t)t, SUCCESS << 24, TRB(TRANSFER_EVENT) | 1u << 24 | 1u << 16);
			}
			break;
		default:
			CHECK(false, "a TRB of kind %u on endpoint 0", TRB_KIND(t[3]));
		}
		if (moved < 0) {
			event((uint64_t)(uintptr_t)t, (uint32_t)STALLED << 24, TRB(TRANSFER_EVENT) | 1u << 24 | 1u << 16);
			ep[1].bad = true;
		}
	}
}

static int32_t heard[2 * 48000 * 4];
static uint32_t heard_count, packets, least = ~0u, most, ran_out;
static uint32_t device_rate = 48u << 16;        /* what it says of its speed */

static void
sound_goes(void)
{
	const unsigned dci = high ? 10 : 6, each = high ? 8 : 6, bytes = each / 2;
	uint64_t ns;
	uint64_t due;

	if (!ep[dci].on || began == 0 || !(cmd & CMD_RUN)) {
		return;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
	due = ns / (high ? 125000 : 1000000);
	for (; turns < due; turns++) {
		uint32_t *t = trb(&ep[dci].from, &ep[dci].is);
		const uint8_t *from;
		unsigned length;

		if (t == NULL) {
			ran_out++;
			began = 0;      /* (until the bell rings again) */
			event(0, (uint32_t)RING_UNDERRUN << 24, TRB(TRANSFER_EVENT) | 1u << 24 | dci << 16);
			return;
		}
		from = (const uint8_t *)((uint64_t)t[1] << 32 | t[0]);
		length = t[2] & 0x1ffff;
		CHECK(TRB_KIND(t[3]) == ISOCH && (t[3] & TRB_SOON), "a packet of sound: %x", t[3]);
		CHECK(length % each == 0 && length <= ep[dci].packet, "%u bytes", length);
		packets++;
		least = MIN(least, length / each);
		most = MAX(most, length / each);
		for (unsigned i = 0; i < length / bytes && heard_count < sizeof(heard) / sizeof(heard[0]); i++) {
			uint32_t v = 0;

			for (unsigned b = 0; b < bytes; b++) {
				v |= (uint32_t)from[bytes * i + b] << (8 * (4 - bytes + b));
			}
			heard[heard_count++] = (int32_t)v;
		}
		if (t[3] & TRB_EVENT) {
			event((uint64_t)(uintptr_t)t, SUCCESS << 24, TRB(TRANSFER_EVENT) | 1u << 24 | dci << 16);
		}
		if (high && turns % 8 == 0 && ep[11].on) {      /* every ms its word on how fast */
			uint32_t *b = trb(&ep[11].from, &ep[11].is);
			const uint32_t said = device_rate / 8;

			CHECK(b != NULL && (b[2] & 0x1ffff) == 4, "nowhere to say how fast");
			if (b != NULL) {
				memcpy((void *)((uint64_t)b[1] << 32 | b[0]), &said, 4);
				event((uint64_t)(uintptr_t)b, SUCCESS << 24, TRB(TRANSFER_EVENT) | 1u << 24 | 11u << 16);
			}
		}
	}
}

/* ---- the registers ------------------------------------------------------------------------------------------- */

uint32_t
hakios_test_rd(vm_offset_t a)
{
	CHECK(turned, "a register read while the port is not turned: %lx", (unsigned long)a);
	switch (a) {
	case BASE:
		return 0x01100020;
	case BASE + HCSPARAMS1:
		return 2u << 24 | 1u << 8 | 64;
	case BASE + HCSPARAMS2:
		return 3u << 27;
	case BASE + HCCPARAMS1:
		return HCC_BIG_CONTEXTS | 1;
	case BASE + RTSOFF:
		return 0x1000;
	case BASE + DBOFF:
		return 0x2000;
	case OP + USBCMD:
		return cmd;
	case OP + USBSTS:
		return sts;
	case OP + PAGESIZE:
		return 1;
	case OP + PORTSC(1):
		sound_goes();
		return (portsc[0] & ~(PORT_CONNECTED | (plugged && powered ? 0 : PORT_ENABLED))) | (plugged && powered ? PORT_CONNECTED : 0);
	case OP + PORTSC(2):
		return portsc[1];
	}
	CHECK(false, "register %lx read", (unsigned long)(a - BASE));
	return 0;
}

static void
half(uint64_t *v, vm_offset_t a, uint32_t value)
{
	*v = a & 4 ? (*v & 0xffffffffu) | (uint64_t)value << 32 : (*v & ~0xffffffffull) | value;
}

void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	CHECK(turned, "a register written while the port is not turned: %lx", (unsigned long)a);
	if (a == OP + USBCMD) {
		if (v & CMD_RESET) {
			sts = STS_HALTED;
			event_put = 0;
			event_is = 1;
			memset(ep, 0, sizeof(ep));
			addressed = false;
			began = turns = 0;
			v = 0;
		}
		cmd = v;
		sts = v & CMD_RUN ? 0 : STS_HALTED;
	} else if (a == OP + PORTSC(1) || a == OP + PORTSC(2)) {
		uint32_t *p = &portsc[a == OP + PORTSC(2)];

		*p &= ~(v & PORT_CHANGES);
		*p = (*p & ~PORT_POWER) | (v & PORT_POWER);
		if (v & PORT_RESET) {
			CHECK(plugged && powered, "a reset of nothing");
			*p = PORT_POWER | PORT_ENABLED | PORT_RESET_DONE | (high ? 3u : 1u) << 10;
		}
	} else if (a == OP + CRCR || a == OP + CRCR + 4) {
		half(&crcr, a, v);
		command_from = crcr & ~63ull;
		command_is = crcr & 1;
	} else if (a == OP + DCBAAP || a == OP + DCBAAP + 4) {
		half(&dcbaap, a, v);
	} else if (a == RT + ERSTBA || a == RT + ERSTBA + 4) {
		half(&erstba, a, v);
		CHECK((a & 4) || erstba == shared_physical + M_EVENT_TABLE, "its lower half last: the controller reads the table then");
	} else if (a == RT + ERDP || a == RT + ERDP + 4) {
		half(&erdp, a, v);
	} else if (a == DB) {
		CHECK(((uint64_t *)dcbaap)[0] != 0 && ((uint64_t *)((uint64_t *)dcbaap)[0])[2] != 0, "its own pages");
		commands_done();
	} else if (a == DB + 4 && v == 1) {
		if (!hang) {
			control_done();
		}
	} else if (a == DB + 4) {
		CHECK(ep[v & 31].on, "a bell for endpoint %u", v);
		if ((v & 1) == 0 && began == 0) {
			began = mach_absolute_time();
			turns = 0;
		}
	} else {
		CHECK(a == OP + CONFIG || a == RT + IMOD || a == RT + IMAN || a == RT + ERSTSZ, "register %lx written", (unsigned long)(a - BASE));
	}
}

/* ---- scenarios ------------------------------------------------------------------------------------------------ */

static pthread_t phone_thread;
static void *runs(void *a) { headphones_thread(a, 0); return NULL; }

static bool
wait_for(bool (*yes)(void), unsigned ms)
{
	for (unsigned i = 0; i < ms && !yes(); i++) {
		usleep(1000);
	}
	return yes();
}
static bool playing(void) { return __atomic_load_n(&sink, __ATOMIC_SEQ_CST) != NULL; }
static bool looked_for(void) { return __atomic_load_n(&looks, __ATOMIC_SEQ_CST) == 1; }
static bool given_back(void) { return !__atomic_load_n(&lent, __ATOMIC_SEQ_CST) && borrowed != 0 && !turned; }

static void
begin(void)
{
	vm_offset_t memory = 0;

	CHECK(kmem_alloc_contig(kernel_map, &memory, XHCI_MEMORY, PAGE_MASK, 0, 0, KMA_ZERO, 0) == KERN_SUCCESS, "memory");
	shared = (volatile uint8_t *)memory;
	shared_physical = memory;
	pthread_create(&phone_thread, NULL, runs, NULL);
}

static void
finish(void)
{
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	pthread_join(phone_thread, NULL);
	CHECK(!lent && !powered && !turned && !playing(), "all given back: %d %d %d", lent, powered, turned);
}

/* a sample that says which frame it is */
static int16_t numbered(uint32_t frame) { return (int16_t)(1000 + frame % 20000); }

static void
write_sound(uint32_t *at, uint32_t frames)
{
	int16_t piece[2 * 512];

	while (frames != 0) {
		const uint32_t n = MIN(frames, 512);

		for (uint32_t i = 0; i < n; i++) {
			piece[2 * i] = numbered(*at + i);
			piece[2 * i + 1] = (int16_t)-numbered(*at + i);
		}
		CHECK(sink(piece, n) == n, "not all taken");
		*at += n;
		frames -= n;
	}
}

/* What was heard is what was written, in its order, from the first sample on: how many frames, and how many were left out or repeated. */
static uint32_t
compare(uint32_t below, uint32_t *uneven_ones)
{
	const uint32_t full = usb_audio_gain(below);
	uint32_t i = 0, expected = 0, frames = 0;

	*uneven_ones = 0;
	while (i < heard_count && heard[i] == 0) {
		i += 2;
	}
	for (; i < heard_count; i += 2) {
		uint32_t frame;

		if (heard[i] == 0 && heard[i + 1] == 0) {
			continue;
		}
		frame = (uint32_t)((((int64_t)heard[i] + full / 2) / full) - 1000);
		if (frame != expected % 20000) {
			(*uneven_ones)++;
			fprintf(stderr, "(at %u: %d %d is %u, not %u)\n", i / 2, heard[i], heard[i + 1], frame, expected % 20000);
			expected = frame;
		}
		if (*uneven_ones < 5) {
			CHECK(llabs((long long)heard[i] + heard[i + 1]) <= 256, "left and right: %d %d", heard[i], heard[i + 1]);
		}
		expected++;
		frames++;
	}
	return frames;
}

static void
played(bool fast, const uint8_t *d, uint32_t length, const char *requests)
{
	uint32_t at = 0, odd, frames;

	high = fast;
	headphones_are(d, length);
	begin();
	usleep(20000);
	CHECK(borrowed == 0, "the port taken with nothing in it");
	CHECK(wait_for(looked_for, 8000), "the chip is not asked to look for them");
	plugged = true;
	in_port = HAKIOS_PORT_DEVICE;
	CHECK(wait_for(playing, 20000), "they do not play: %s", log_text);
	if (!playing()) {
		finish();
		return;
	}
	CHECK(strcmp(asked, requests) == 0, "asked of them:\n%s", asked);
	most_below = 0;
	usleep(600000);                         /* (the volume has come up; nothing but silence has gone out) */
	CHECK(heard_count > 0 && heard[heard_count - 1] == 0, "silence first: %u", heard_count);
	for (unsigned i = 0; i < 100; i++) {
		write_sound(&at, 480);
		usleep(9900);
	}
	usleep(200000);
	frames = compare(0, &odd);
	CHECK(frames == at && odd <= 1, "%u frames of %u heard, %u jumps", frames, at, odd);
	CHECK(least >= (fast ? 5u : 47u) && most <= (fast ? 7u : 49u), "%u to %u frames in a packet", least, most);
	in_port = HAKIOS_PORT_EMPTY;
	plugged = false;
	CHECK(wait_for(given_back, 3000), "the port is not given back");
	in_port = HAKIOS_PORT_COMPUTER;
	usleep(50000);
	CHECK(borrowed == 1, "taken again: %u", borrowed);
	finish();
}

static void
full_speed(void)
{
	played(false, adapter, sizeof(adapter),
	    "00.09 0001 0000 0\n01.0b 0002 0001 0\n22.01 0100 0003 3:80 bb 00\n"
	    "21.01 0100 0900 1:00\na1.83 0201 0900 2\n21.01 0201 0900 2:00 00\na1.83 0202 0900 2\n21.01 0202 0900 2:00 00\n" + 0);
}

static void
high_speed_too(void)
{
	device_rate = (48u << 16) + 20;         /* (a little fast: 6 frames in a second) */
	played(true, converter, sizeof(converter),
	    "00.09 0001 0000 0\n21.01 0100 2900 4:80 bb 00 00\na1.01 0100 2900 4\n01.0b 0001 0001 0\n"
	    "21.01 0100 0a00 1:00\na1.02 0200 0a00 8\n21.01 0200 0a00 2:80 ff\na1.02 0201 0a00 8\n21.01 0201 0a00 2:80 ff\n"
	    "a1.02 0202 0a00 8\n21.01 0202 0a00 2:80 ff\n" + 0);
}

static void
class_3(void)
{
	played(false, newer, sizeof(newer),
	    "00.09 0001 0000 0\n21.01 0200 2800 1:00\na1.06 0020 0000 7\n21.01 0100 0900 4:80 bb 00 00\na1.01 0100 0900 4\n01.0b 0001 0001 0\n"
	    "21.01 0100 0200 1:00\na1.02 0201 0200 8\n21.01 0201 0200 2:80 ff\na1.02 0202 0200 8\n21.01 0202 0200 2:80 ff\n" + 0);
	CHECK(most == 48, "%u frames in a packet with room for 48", most);
}

/* They refuse all but the standard's requests: they play all the same, as they come. */
static void
refusals(void)
{
	stubborn = true;
	endpoint0 = 8;
	headphones_are(adapter, sizeof(adapter));
	begin();
	plugged = true;
	in_port = HAKIOS_PORT_DEVICE;
	CHECK(wait_for(playing, 20000), "they do not play: %s", log_text);
	CHECK(ep[1].packet == 8, "endpoint 0's size: %u", ep[1].packet);
	finish();
}

static void
not_ours(void)
{
	/* a disk: nothing in it takes sound; the port goes back at once and is not taken again until it was out */
	static const uint8_t disk[] = { 9, 2, 32, 0, 1, 1, 0, 0x80, 50, 9, 4, 0, 0, 2, 8, 6, 0x50, 0, 7, 5, 0x81, 2, 0, 2, 0, 7, 5, 2, 2, 0, 2, 0 };

	headphones_are(disk, sizeof(disk));
	begin();
	plugged = true;
	in_port = HAKIOS_PORT_DEVICE;
	CHECK(wait_for(given_back, 20000), "the port is not given back");
	usleep(100000);
	CHECK(borrowed == 1 && !playing(), "taken %u times", borrowed);
	/* a clock that does not go to 48000: not played, tried again */
	in_port = HAKIOS_PORT_EMPTY;
	usleep(1200000);
	clock_fixed = high = true;
	headphones_are(converter, sizeof(converter));
	in_port = HAKIOS_PORT_DEVICE;
	usleep(5000000);
	CHECK(!playing() && borrowed == 1 + TRIES && !lent, "a clock of its own: taken %u times", borrowed);
	finish();
	/* a loader from before this: nothing is touched */
	leaving = false;
	loader_keeps = true;
	ends = 0;
	in_port = HAKIOS_PORT_DEVICE;
	begin();
	usleep(7000000);
	CHECK(ends == 0 && !turned, "touched");
	finish();
}

/* The descriptors alone: which way is chosen, and what a device that lies does. */
static void
descriptors(void)
{
	struct usb_audio a;

	headphones_are(adapter, sizeof(adapter));
	CHECK(usb_audio_find(configuration, configuration_length, false, &a), "none");
	CHECK(a.version == 1 && a.interface == 1 && a.alternate == 2 && a.bytes == 3 && a.bits == 24 && a.channels == 2 && a.endpoint == 3 &&
	    a.packet == 0x246 && a.asks_rate && a.unit == 9 && a.mutes == 1 && a.volumes == 6 && a.feedback == 0 && a.control == 0,
	    "%u: %u.%u %u bytes %u bits, endpoint %02x, unit %u %x %x", a.version, a.interface, a.alternate, a.bytes, a.bits, a.endpoint, a.unit,
	    a.mutes, a.volumes);
	for (uint32_t n = 0; n < configuration_length; n++) {           /* cut anywhere */
		uint8_t *cut = malloc(n + 1);

		memcpy(cut, configuration, n);
		(void)usb_audio_find(cut, n, false, &a);
		free(cut);
	}
	for (unsigned i = 0; i < 200000; i++) {                         /* and with bytes that are anything */
		uint8_t *wrong = malloc(configuration_length);

		memcpy(wrong, configuration, configuration_length);
		for (unsigned k = 0; k < 1 + i % 5; k++) {
			wrong[9 + (unsigned)rand() % (configuration_length - 9)] = (uint8_t)rand();
		}
		if (usb_audio_find(wrong, configuration_length, i & 1, &a)) {
			CHECK(a.bytes >= 2 && a.bytes <= 4 && a.channels >= 1 && a.channels <= 2 && a.bits >= 16 && a.bits <= 8 * a.bytes, "%u %u",
			    a.bytes, a.channels);
		}
		free(wrong);
	}
	headphones_are(converter, sizeof(converter));
	CHECK(usb_audio_find(configuration, configuration_length, true, &a), "none");
	CHECK(a.version == 2 && a.clock == 41 && a.feedback == 0x85 && a.feedback_interval == 4 && a.endpoint == 5 && a.bytes == 4 && a.bits == 32 &&
	    a.unit == 10 && a.mutes == 1 && a.volumes == 7, "%u: clock %u feedback %02x unit %u %x %x", a.version, a.clock, a.feedback, a.unit,
	    a.mutes, a.volumes);
}

/* The adapter of the class 3.0: its descriptors, cut and spoilt too. */
static void
descriptors_3(void)
{
	struct usb_audio a;

	headphones_are(newer, sizeof(newer));
	CHECK(usb_audio_find(configuration, configuration_length, false, &a), "none");
	CHECK(a.version == 3 && a.configuration == 1 && a.interface == 1 && a.alternate == 1 && a.bytes == 3 && a.bits == 24 && a.channels == 2 &&
	    a.endpoint == 3 && a.packet == 288 && a.clock == 9 && a.unit == 2 && a.mutes == 1 && a.volumes == 6 && a.feedback == 0 &&
	    a.control == 0 && a.cluster == 0x20 && a.power == 0x28,
	    "%u: %u.%u %u bytes %u bits %u channels, endpoint %02x of %u, clock %u, unit %u %x %x, cluster %x, power %x", a.version, a.interface,
	    a.alternate, a.bytes, a.bits, a.channels, a.endpoint, a.packet, a.clock, a.unit, a.mutes, a.volumes, a.cluster, a.power);
	for (uint32_t n = 0; n < configuration_length; n++) {
		uint8_t *cut = malloc(n + 1);

		memcpy(cut, configuration, n);
		(void)usb_audio_find(cut, n, false, &a);
		free(cut);
	}
	for (unsigned i = 0; i < 200000; i++) {
		uint8_t *wrong = malloc(configuration_length);

		memcpy(wrong, configuration, configuration_length);
		for (unsigned k = 0; k < 1 + i % 5; k++) {
			wrong[9 + (unsigned)rand() % (configuration_length - 9)] = (uint8_t)rand();
		}
		if (usb_audio_find(wrong, configuration_length, i & 1, &a)) {
			CHECK(a.bytes >= 2 && a.bytes <= 4 && a.channels >= 1 && a.channels <= 2 && a.bits >= 16 && a.bits <= 8 * a.bytes, "%u %u",
			    a.bytes, a.channels);
		}
		free(wrong);
	}
}

static void
samples(void)
{
	struct usb_audio a = { .channels = 2, .bytes = 3, .bits = 24 };
	const int16_t in[4] = { 0x1234, -2, -32768, 32767 };
	uint8_t out[32];

	CHECK(usb_audio_pack(&a, out, in, 2, 65536) == 12 && memcmp(out, "\x00\x34\x12\x00\xfe\xff\x00\x00\x80\x00\xff\x7f", 12) == 0, "24 bits");
	a.bytes = 2, a.bits = 16;
	CHECK(usb_audio_pack(&a, out, in, 2, 32768) == 8 && memcmp(out, "\x1a\x09\xff\xff\x00\xc0\xff\x3f", 8) == 0, "16 bits, half as loud: %02x %02x", out[0], out[1]);
	a.channels = 1, a.bytes = 4, a.bits = 24;
	CHECK(usb_audio_pack(&a, out, in, 1, 65536) == 4 && memcmp(out, "\x00\x00\x19\x09", 4) == 0, "one channel: %02x %02x", out[2], out[3]);
	CHECK(usb_audio_gain(0) == 65536, "0 dB: %u", usb_audio_gain(0));
	CHECK(abs((int)usb_audio_gain(48) - 32846) < 20, "-6 dB: %u", usb_audio_gain(48));
	CHECK(abs((int)usb_audio_gain(160) - 6554) < 5, "-20 dB: %u", usb_audio_gain(160));
	CHECK(abs((int)usb_audio_gain(163) - 6277) < 5, "-20.375 dB: %u", usb_audio_gain(163));
	CHECK(usb_audio_gain(960) == 0, "-120 dB: %u", usb_audio_gain(960));
	CHECK(usb_audio_feedback((const uint8_t *)"\x00\x00\x0c", 3, false) == 48u << 16, "10.14");
	CHECK(usb_audio_feedback((const uint8_t *)"\x00\x00\x06\x00", 4, true) == 48u << 16, "16.16");
	CHECK(usb_audio_feedback((const uint8_t *)"\x00\x00\x30\x00", 4, false) == 48u << 16, "16.16 a millisecond");
	CHECK(usb_audio_feedback((const uint8_t *)"\x00\x00\x00\x00", 4, true) == 0 && usb_audio_feedback((const uint8_t *)"\xff\xff\xff\xff", 4, true) == 0, "nonsense");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "descriptors", descriptors }, { "samples", samples }, { "full_speed", full_speed }, { "high_speed", high_speed_too },
		{ "refusals", refusals }, { "not_ours", not_ours }, { "descriptors_3", descriptors_3 }, { "class_3", class_3 },
	};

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

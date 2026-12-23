/*
 * A pair of USB headphones as its descriptors describe it, and samples in its form (usb_audio.h). From the USB Audio
 * Device Class documents, 1.0, 2.0 and 3.0. (Headphones that say 3.0 should have a configuration of one of the other two as
 * well, and first. Not all do: some show the one or the other by how they are asked.)
 */
#include <string.h>

#include "usb_audio.h"

#define D_INTERFACE             4
#define D_ENDPOINT              5
#define D_CLASS_INTERFACE       0x24
#define D_CLASS_ENDPOINT        0x25

#define CLASS_AUDIO             1
#define SUBCLASS_CONTROL        1
#define SUBCLASS_STREAMING      2

/* of an audio control interface */
#define C_HEADER                1
#define C_INPUT                 2
#define C_OUTPUT                3
#define C_MIXER                 4
#define C_SELECTOR              5
#define C_FEATURE               6
#define C_CLOCK_SOURCE          0x0a            /* 2.0 */
#define C_CLOCK_SELECTOR        0x0b
#define C_CLOCK_MULTIPLIER      0x0c
/* 3.0 counts them its own way: from the mixer to the feature unit, and from the clock source on, one more; and it has */
#define C3_MIXER                5
#define C3_FEATURE              7
#define C3_CLOCK_SOURCE         0x0b
#define C3_CLOCK_MULTIPLIER     0x0d
#define C3_POWER                0x10            /* which of its parts sleep together */

#define PROTOCOL_3              0x30

/* of a streaming interface */
#define S_GENERAL               1
#define S_FORMAT                2

#define MIN_OF(a, b)            ((a) < (b) ? (a) : (b))
#define CHANNELS_LOOKED_AT      3               /* all, left, right */

struct unit {
	uint8_t kind, from;             /* its descriptor's subtype; the unit its sound (or clock) comes from */
	uint8_t clock;                  /* 2.0, a terminal's */
	uint8_t mutes, volumes;
};

struct reading {
	struct unit units[256];
	uint8_t power[256];             /* 3.0: the power domain a terminal is in */
	uint8_t version, control, protocol;
};

static uint32_t
number(const uint8_t *p, unsigned bytes)
{
	uint32_t v = 0;

	for (unsigned i = 0; i < bytes; i++) {
		v |= (uint32_t)p[i] << (8 * i);
	}
	return v;
}

/* The descriptor at AT, whole within LENGTH; NULL at the end or at one that says it is longer than what is left. */
static const uint8_t *
descriptor(const uint8_t *all, uint32_t length, uint32_t at)
{
	return at + 2 <= length && all[at] >= 2 && at + all[at] <= length ? all + at : NULL;
}

static void
control_descriptor(struct reading *r, const uint8_t *d)
{
	const unsigned size = d[0];
	uint8_t kind = d[2];
	struct unit *u;

	if (size < 5) {
		return;
	}
	if (kind == C_HEADER) {
		r->version = r->protocol == PROTOCOL_3 ? 3 : d[4] >= 2 ? 2 : 1;
		return;
	}
	if (r->version == 3) {
		if (kind == C3_POWER) {
			for (unsigned i = 0; size >= 9 && i < d[8] && 9 + i < size; i++) {
				r->power[d[9 + i]] = d[3];
			}
			return;
		}
		kind = (kind >= C3_MIXER && kind <= C3_FEATURE) || (kind >= C3_CLOCK_SOURCE && kind <= C3_CLOCK_MULTIPLIER) ? kind - 1 :
		    kind == C_INPUT || kind == C_OUTPUT ? kind : 0;
	}
	u = &r->units[d[3]];
	memset(u, 0, sizeof(*u));
	switch (kind) {
	case C_INPUT:
		u->clock = r->version >= 2 && size >= 8 ? d[7] : 0;
		break;
	case C_OUTPUT:
		u->from = size >= 8 ? d[7] : 0;
		u->clock = r->version >= 2 && size >= 9 ? d[8] : 0;
		break;
	case C_FEATURE:
		u->from = d[4];
		for (unsigned c = 0; c < CHANNELS_LOOKED_AT; c++) {
			if (r->version >= 2) {
				/* two bits a control: 3 it can be set, 1 it can only be read */
				const uint32_t can = 5 + 4 * c + 4 <= size - 1 ? number(d + 5 + 4 * c, 4) : 0;

				u->mutes |= (uint8_t)(((can & 3) == 3) << c);
				u->volumes |= (uint8_t)(((can >> 2 & 3) == 3) << c);
			} else if (size > 6 && d[5] != 0 && 6 + d[5] * (c + 1) <= size - 1u) {
				const uint8_t can = d[6 + d[5] * c];

				u->mutes |= (uint8_t)((can & 1) << c);
				u->volumes |= (uint8_t)((can >> 1 & 1) << c);
			}
		}
		break;
	case C_MIXER:
	case C_SELECTOR:
	case C_CLOCK_SELECTOR:
		u->from = size >= 6 && d[4] != 0 ? d[5] : 0;            /* (the first of them) */
		break;
	case C_CLOCK_MULTIPLIER:
		u->from = d[4];
		break;
	default:
		break;                  /* (a clock source; or a unit that nothing here looks behind) */
	}
	u->kind = kind;
}

/* What describes one setting of a streaming interface, as far as it has been read. */
struct setting {
	bool streaming, general, format, plays;
	uint8_t interface, alternate, terminal;
	bool pcm, rate;
	struct usb_audio as;
};

/* How good a setting is: more is better, 0 is of no use. */
static unsigned
worth(const struct setting *s, bool high_speed)
{
	const uint32_t eighths = usb_audio_eighths(&s->as, s->as.interval, high_speed);
	/* the frames of one packet. (Many have no room for one more: those play as fast as they are given.) */
	const uint32_t frames = USB_AUDIO_RATE / 1000 * eighths / 8;

	if (!s->general || !s->format || !s->plays || !s->pcm || !s->rate || s->as.channels == 0 || s->as.channels > 2 ||
	    s->as.bytes < 2 || s->as.bytes > 4 || s->as.bits < 16 || s->as.bits > 8 * s->as.bytes || eighths > 8 * 4 ||
	    MIN_OF(s->as.packet, USB_AUDIO_PACKET_MOST) < frames * s->as.channels * s->as.bytes) {
		return 0;
	}
	return (s->as.channels == 2 ? 100 : 0) + (s->as.bits >= 24 ? 20 : 10) - s->as.bytes;
}

static void
streaming_descriptor(struct setting *s, uint8_t version, const uint8_t *d)
{
	const unsigned size = d[0];

	if (d[2] == S_GENERAL && version == 1 && size >= 7) {
		s->general = true;
		s->terminal = d[3];
		s->pcm = number(d + 5, 2) == 1;
	} else if (d[2] == S_GENERAL && version == 2 && size >= 11) {
		s->general = true;
		s->terminal = d[3];
		s->pcm = d[5] == 1 && (d[6] & 1);
		s->as.channels = d[10];
		s->rate = true;         /* (its clock is asked for it) */
	} else if (d[2] == S_GENERAL && version == 3 && size >= 20) {
		s->general = s->format = true;  /* (one descriptor for both) */
		s->terminal = d[3];
		s->as.cluster = (uint16_t)number(d + 8, 2);
		s->pcm = d[10] & 1;
		s->as.bytes = d[18];
		s->as.bits = d[19];
		s->rate = true;
	} else if (d[2] == S_FORMAT && d[3] == 1 && version == 1 && size >= 8) {
		s->format = true;
		s->as.channels = d[4];
		s->as.bytes = d[5];
		s->as.bits = d[6];
		if (d[7] == 0) {
			s->rate = size >= 14 && number(d + 8, 3) <= USB_AUDIO_RATE && number(d + 11, 3) >= USB_AUDIO_RATE;
		}
		for (unsigned i = 0; i < d[7] && 8 + 3 * i + 3 <= size; i++) {
			s->rate |= number(d + 8 + 3 * i, 3) == USB_AUDIO_RATE;
		}
	} else if (d[2] == S_FORMAT && size >= 6 && d[3] == 1 && version == 2) {
		s->format = true;
		s->as.bytes = d[4];
		s->as.bits = d[5];
	}
}

static void
endpoint_descriptor(struct setting *s, const uint8_t *d)
{
	const uint8_t kind = d[3] & 3, use = d[3] >> 4 & 3;

	if (d[0] < 7 || kind != 1) {
		return;
	}
	if (!(d[2] & 0x80) && use != 1) {
		s->plays = true;
		s->as.endpoint = d[2];
		s->as.packet = number(d + 4, 2) & 0x7ff;   /* (one transaction: this much is enough for any headphones) */
		s->as.interval = d[6];
	} else if ((d[2] & 0x80) && s->plays && (use == 1 || d[0] >= 9)) {
		/* the headphones' own word on how fast they play: marked so, or (1.0) beside the one for the samples */
		s->as.feedback = d[2];
		s->as.feedback_interval = d[6];
		s->as.feedback_packet = (uint8_t)(number(d + 4, 2) & 0x7ff);
	}
}

/* The unit with the volume between the terminal the samples come in at and the ears, and the clock of that terminal. */
static void
behind(const struct reading *r, uint8_t terminal, struct usb_audio *as)
{
	uint8_t clock = r->units[terminal].clock;

	for (unsigned hops = 0; hops < 8 && clock != 0 && r->units[clock].kind != C_CLOCK_SOURCE; hops++) {
		clock = r->units[clock].from;
	}
	as->clock = clock;
	for (unsigned id = 1; id < 256; id++) {
		const struct unit *u = &r->units[id];
		uint8_t from = u->from;

		if (u->kind != C_FEATURE || (u->volumes | u->mutes) == 0) {
			continue;
		}
		for (unsigned hops = 0; hops < 16 && from != terminal && from != 0; hops++) {
			from = r->units[from].from;
		}
		if (from == terminal) {
			as->unit = (uint8_t)id;
			as->mutes = u->mutes;
			as->volumes = u->volumes;
			return;
		}
	}
}

static void
consider(const struct reading *r, struct setting *s, bool high_speed, unsigned *best, struct usb_audio *found)
{
	unsigned value;

	if (s->streaming && r->version == 3 && s->as.bytes != 0) {
		/* how many channels a "cluster" has is asked of the headphones later: as many as a packet has room for, till then */
		const uint32_t one = USB_AUDIO_RATE / 1000 * usb_audio_eighths(&s->as, s->as.interval, high_speed) / 8 * s->as.bytes;

		s->as.channels = one != 0 ? (uint8_t)MIN_OF(s->as.packet / one, 2) : 0;
	}
	value = s->streaming ? worth(s, high_speed) : 0;
	if (value > *best) {
		*best = value;
		*found = s->as;
		found->version = r->version;
		found->control = r->control;
		found->interface = s->interface;
		found->alternate = s->alternate;
		found->power = r->power[s->terminal];
		behind(r, s->terminal, found);
	}
}

bool
usb_audio_find(const uint8_t *all, uint32_t length, bool high_speed, struct usb_audio *found)
{
	static struct reading r;                /* (one pair of headphones is read at a time) */
	struct setting s;
	const uint8_t *d;
	unsigned best = 0;
	bool control = false;

	memset(&r, 0, sizeof(r));
	memset(&s, 0, sizeof(s));
	memset(found, 0, sizeof(*found));
	if (length < 9 || all[0] < 9) {
		return false;
	}
	for (uint32_t at = 0; (d = descriptor(all, length, at)) != NULL; at += d[0]) {
		if (d[1] == D_INTERFACE && d[0] >= 9) {
			consider(&r, &s, high_speed, &best, found);
			memset(&s, 0, sizeof(s));
			control = d[5] == CLASS_AUDIO && d[6] == SUBCLASS_CONTROL && r.version == 0;
			s.streaming = d[5] == CLASS_AUDIO && d[6] == SUBCLASS_STREAMING && r.version != 0;
			s.interface = d[2];
			s.alternate = d[3];
			r.control = control ? d[2] : r.control;
			r.protocol = control ? d[7] : r.protocol;
		} else if (d[1] == D_CLASS_INTERFACE && d[0] >= 4 && control) {
			control_descriptor(&r, d);
		} else if (d[1] == D_CLASS_INTERFACE && d[0] >= 4 && s.streaming) {
			streaming_descriptor(&s, r.version, d);
		} else if (d[1] == D_ENDPOINT && s.streaming) {
			endpoint_descriptor(&s, d);
		} else if (d[1] == D_CLASS_ENDPOINT && d[0] >= 4 && s.streaming && d[2] == S_GENERAL && r.version == 1) {
			s.as.asks_rate |= d[3] & 1;
		}
	}
	consider(&r, &s, high_speed, &best, found);
	found->configuration = all[5];
	return best != 0;
}

uint32_t
usb_audio_eighths(const struct usb_audio *audio, uint8_t interval, bool high_speed)
{
	const unsigned n = interval == 0 ? 0 : interval > 16 ? 15 : interval - 1u;

	(void)audio;
	return (high_speed ? 1u : 8u) << n;
}

uint32_t
usb_audio_pack(const struct usb_audio *audio, uint8_t *out, const int16_t *frames, uint32_t count, uint32_t gain)
{
	const unsigned skip = 4u - audio->bytes;
	const uint32_t counts = audio->bits >= 32 ? 0xffffffffu : ~(0xffffffffu >> audio->bits);
	uint8_t *at = out;

	for (uint32_t i = 0; i < count; i++) {
		const int32_t two[2] = { frames[2 * i], frames[2 * i + 1] };

		for (unsigned c = 0; c < audio->channels; c++) {
			const int64_t sample = (int64_t)(audio->channels == 1 ? (two[0] + two[1]) / 2 : two[c]) * gain;
			const uint32_t v = (uint32_t)(int32_t)(sample > INT32_MAX ? INT32_MAX : sample) & counts;

			for (unsigned b = skip; b < 4; b++) {
				*at++ = (uint8_t)(v >> (8 * b));
			}
		}
	}
	return (uint32_t)(at - out);
}

uint32_t
usb_audio_gain(uint32_t below)
{
	/* 2^32 times 10^(-1/160), 10^(-8/160), 10^(-160/160): an eighth of a dB, 1 dB, 20 dB */
	static const struct { uint32_t step, times; } parts[] = { { 160, 429496730u }, { 8, 3827893632u }, { 1, 4233604096u } };
	uint64_t gain = 1ull << 32;

	for (unsigned i = 0; i < 3; i++) {
		for (; below >= parts[i].step && gain != 0; below -= parts[i].step) {
			gain = (gain >> 8) * (parts[i].times >> 8) >> 16;
		}
	}
	return (uint32_t)((gain + (1u << 15)) >> 16);
}

uint32_t
usb_audio_feedback(const uint8_t *said, uint32_t length, bool high_speed)
{
	uint32_t v, ways[2];

	if (length < 3) {
		return 0;
	}
	v = number(said, length < 4 ? 3 : 4);
	ways[high_speed] = v << 2;              /* 10.14 a millisecond */
	ways[!high_speed] = v < 1u << 28 ? v * 8 : 0;   /* 16.16 an eighth of one */
	for (unsigned i = 0; i < 2; i++) {
		if (ways[i] > (48u - 3) << 16 && ways[i] < (48u + 3) << 16) {
			return ways[i];
		}
	}
	/* (16.16 a millisecond is what some at full speed say) */
	return v > (48u - 3) << 16 && v < (48u + 3) << 16 ? v : 0;
}

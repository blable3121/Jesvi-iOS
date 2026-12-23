/*
 * What a pair of USB headphones says of itself, and the samples in the form it wants them (usb_audio.c): USB's Audio
 * Device Class 1.0, 2.0 and 3.0. Nothing here touches a controller.
 */
#ifndef _HAKIOS_USB_AUDIO_H_
#define _HAKIOS_USB_AUDIO_H_

#include <stdbool.h>
#include <stdint.h>

#define USB_AUDIO_RATE          48000u
#define USB_AUDIO_PACKET_MOST   512u            /* bytes in one packet: a way that needs more is not taken */

/* the way sound gets into the headphones */
struct usb_audio {
	uint8_t version;                /* of the class: 1, 2 or 3 */
	uint8_t configuration;          /* the number to choose it by */
	uint8_t control;                /* the interface its controls are asked through */
	uint8_t interface, alternate;   /* the one the samples go to, and its setting for them */
	uint8_t endpoint, interval;     /* its address; bInterval */
	uint16_t packet;                /* bytes in one, at the most */
	uint8_t channels, bytes, bits;  /* 1 or 2; of a sample: 2 to 4, and how many of its bits count */
	bool asks_rate;                 /* 1.0: the endpoint is told the rate */
	uint8_t clock;                  /* 2.0 and 3.0: the clock that is told the rate */
	uint16_t cluster;               /* 3.0: what CHANNELS is to be asked by; until then it is a guess from the packet's size */
	uint8_t power;                  /* 3.0: the part of it that has to be awake; 0: all of it always is */
	uint8_t feedback, feedback_interval, feedback_packet;   /* the endpoint that says how fast it plays; 0: none */
	uint8_t unit;                   /* the unit with the volume; 0: none */
	uint8_t mutes, volumes;         /* its channels with either: bit 0 all of them, 1 the left one, 2 the right one */
};

/*
 * The best way for 48000 frames of two channels a second in a configuration's descriptors, at high speed or full speed.
 * False: there is none. What a device says is not believed: a length past the end ends the reading.
 */
bool usb_audio_find(const uint8_t *configuration, uint32_t length, bool high_speed, struct usb_audio *found);

/* How many frames of 1/8 ms the endpoint's packets are apart. */
uint32_t usb_audio_eighths(const struct usb_audio *audio, uint8_t interval, bool high_speed);

/* 16-bit frames of two channels, GAIN of 65536 parts loud, as the headphones want them. Returns the bytes. */
uint32_t usb_audio_pack(const struct usb_audio *audio, uint8_t *out, const int16_t *frames, uint32_t count, uint32_t gain);

/* The gain of BELOW eighths of a dB under full: 65536 for 0. */
uint32_t usb_audio_gain(uint32_t below);

/*
 * What a feedback endpoint said (LENGTH bytes) as frames in a millisecond, 16 bits of them after the point; 0 if it is
 * not near 48. 10.14 a frame at full speed, 16.16 a microframe at high speed: some say it the other way.
 */
uint32_t usb_audio_feedback(const uint8_t *said, uint32_t length, bool high_speed);

#endif /* _HAKIOS_USB_AUDIO_H_ */

/*
 * What is asked of a Broadcom Wi-Fi chip that does the 802.11 work itself (board/bcm4375.c has the chip and carries the
 * requests): its radio's rules, scanning, joining a network, and the station boundary (sys/board/sta.h) Darwin's Wi-Fi
 * side is on the other side of. The requests' and events' numbers and layouts are brcmfmac's (Linux; fwil_types.h, fweh.h,
 * cfg80211.c), adapted under the licence quoted in board/bcm4375.c.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/board/net.h>
#include <sys/board/sta.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "bcm4375.h"
#include "kernel.h"
#include "log.h"
#include "time.h"

/* what the firmware tells of */
#define EVENT_SET_SSID          0
#define EVENT_AUTH              3
#define EVENT_DEAUTH            5
#define EVENT_DEAUTH_IND        6
#define EVENT_ASSOC             7
#define EVENT_DISASSOC          11
#define EVENT_DISASSOC_IND      12
#define EVENT_LINK              16
#define EVENT_ROAM              19
#define EVENT_PSK_SUP           46
#define EVENT_ESCAN_RESULT      69
#define EVENT_MOST              192
#define STATUS_SUCCESS          0
#define STATUS_PARTIAL          8

#define HEARD_MOST              128

struct escan {
	uint32_t version;
	uint16_t action, number;
	uint32_t name_length;
	uint8_t name[32], bssid[6];
	int8_t kind;
	uint8_t passive;
	int32_t probes, active_ms, passive_ms, home_ms;
	uint32_t channels;                      /* how many, and in the upper half how many names */
	uint16_t channel[64];
};

static LCK_GRP_DECLARE(sta_group, "hakios_bcm_sta");
static LCK_MTX_DECLARE(heard_lock, &sta_group);
static struct hakios_sta_bss *heard;
static unsigned heard_count;
static volatile int scan_over;                  /* 0 under way, 1 done, -1 given up */
static uint16_t scan_number;
static uint8_t own_address[6];

static uint16_t
le16(const uint8_t *b)
{
	return (uint16_t)(b[0] | b[1] << 8);
}

static uint32_t
le32(const uint8_t *b)
{
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static uint16_t
channel_frequency(unsigned channel, bool five)
{
	return (uint16_t)(five ? 5000 + 5 * channel : channel == 14 ? 2484 : 2407 + 5 * channel);
}

/* ---- the radio's rules ---- */

/* The file of what the radio may do in which country, in pieces. */
static int
rules_load(void)
{
	uint64_t length, done = 0;
	const uint8_t *data = hakios_wifi_file("bcmdhd_clm.blob", &length);
	static struct { uint16_t flags, kind; uint32_t length, sum; uint8_t data[1400]; } piece;
	uint32_t status = 0;
	int error = 0;

	if (data == NULL) {
		hakios_say("bcm_sta: no fw/bcmdhd_clm.blob in the small image: the radio stays off\n");
		return ENOENT;
	}
	while (done < length && error == 0) {
		uint32_t now = (uint32_t)(length - done < sizeof(piece.data) ? length - done : sizeof(piece.data));

		piece.flags = (uint16_t)(1u << 12 | (done == 0 ? 2 : 0) | (done + now == length ? 4 : 0));
		piece.kind = 2;
		piece.length = now;
		piece.sum = 0;
		memcpy(piece.data, data + done, now);
		error = bcm4375_set("clmload", &piece, 12 + ((now + 7) & ~7u));
		done += now;
	}
	(void)bcm4375_get("clmload_status", &status, sizeof(status));
	hakios_say("bcm_sta: the radio's rules: %llu bytes, %s (%u)\n", length, error == 0 && status == 0 ? "taken" : "REFUSED", status);
	return error;
}

static void
say_text(const char *name)
{
	static char text[1024];

	bzero(text, sizeof(text));
	if (bcm4375_get(name, text, sizeof(text)) != 0) {
		hakios_say("bcm_sta: %s: refused (%d)\n", name, bcm4375_refusal());
		return;
	}
	text[sizeof(text) - 1] = 0;
	for (size_t i = 0; text[i] != 0; i += 240) {
		hakios_say("bcm_sta: %s: %.240s\n", name, text + i);
		if (strlen(text + i) <= 240) {
			break;
		}
	}
}

static void
say_number(const char *name)
{
	uint32_t value = 0;

	if (bcm4375_get(name, &value, sizeof(value)) == 0) {
		hakios_say("bcm_sta: %s = %#x\n", name, value);
	} else {
		hakios_say("bcm_sta: %s: refused (%d)\n", name, bcm4375_refusal());
	}
}

/* ---- scanning ---- */

/* One access point out of the firmware's list (its "bss info", version 109). */
static void
bss_keep(const uint8_t *b, size_t length)
{
	struct hakios_sta_bss *bss = NULL;
	uint32_t whole = length < 128 ? 0 : le32(b + 4), at, elements;
	int16_t rssi;

	if (length < 128 || whole > length || whole < 128 || b[18] > 32) {
		return;
	}
	at = le16(b + 116);
	elements = le32(b + 120);
	if (at > whole || elements > whole - at) {
		elements = 0;
	}
	rssi = (int16_t)le16(b + 78);
	lck_mtx_lock(&heard_lock);
	for (unsigned i = 0; i < heard_count; i++) {
		if (memcmp(heard[i].bssid, b + 8, 6) == 0) {
			bss = &heard[i];
			break;
		}
	}
	if (bss == NULL && heard_count < HEARD_MOST) {
		bss = &heard[heard_count++];
		bzero(bss, sizeof(*bss));
		bss->rssi = -128;
	}
	if (bss != NULL && (rssi > bss->rssi || bss->ssid_length == 0)) {
		uint16_t spec = le16(b + 72);
		bool five = (spec & 0xc000) == 0xc000;

		memcpy(bss->bssid, b + 8, 6);
		bss->ssid_length = b[18];
		memcpy(bss->ssid, b + 19, 32);
		bss->beacon_interval = le16(b + 14);
		bss->capability = le16(b + 16);
		bss->rssi = rssi;
		bss->frequency = channel_frequency(b[88] != 0 ? b[88] : spec & 0xff, five);
		bss->elements_length = (uint16_t)(elements < sizeof(bss->elements) ? elements : sizeof(bss->elements));
		memcpy(bss->elements, b + at, bss->elements_length);
	}
	lck_mtx_unlock(&heard_lock);
}

static void
scan_result(const struct bcm_event *event)
{
	const uint8_t *b = event->data;

	if (event->status != STATUS_PARTIAL) {
		scan_over = event->status == STATUS_SUCCESS ? 1 : -1;
		thread_wakeup((event_t)&scan_over);
		return;
	}
	if (event->length >= 12 && le16(b + 8) == scan_number) {
		size_t at = 12;

		for (unsigned i = 0; i < le16(b + 10) && at + 8 <= event->length; i++) {
			bss_keep(b + at, event->length - at);
			at += le32(b + at + 4);
		}
	}
}

static int
sta_scan(const struct hakios_sta_scan *what)
{
	static struct escan scan;
	unsigned count = 0;
	int error;

	bzero(&scan, sizeof(scan));
	scan.version = 1;
	scan.action = 1;
	scan.number = ++scan_number;
	memset(scan.bssid, 0xff, 6);
	scan.kind = 2;
	scan.passive = what->passive;
	scan.name_length = what->ssid_length;
	memcpy(scan.name, what->ssid, what->ssid_length);
	scan.probes = scan.home_ms = -1;
	scan.active_ms = scan.passive_ms = what->dwell_ms != 0 ? what->dwell_ms : -1;
	for (; count < what->frequency_count && count < 64; count++) {
		unsigned f = what->frequencies[count];

		scan.channel[count] = (uint16_t)(f >= 5000 ? 0xd000 | (f - 5000) / 5 : 0x1000 | (f == 2484 ? 14 : (f - 2407) / 5));
	}
	scan.channels = count;
	lck_mtx_lock(&heard_lock);
	heard_count = 0;
	lck_mtx_unlock(&heard_lock);
	scan_over = 0;
	error = bcm4375_set("escan", &scan, offsetof(struct escan, channel) + (count != 0 ? count : 1) * 2);
	for (unsigned waited = 0; error == 0 && scan_over == 0 && waited < 100; waited++) {
		assert_wait_timeout((event_t)&scan_over, THREAD_UNINT, 100, NSEC_PER_MSEC);
		if (scan_over != 0) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
	return error != 0 ? error : scan_over > 0 ? 0 : EIO;
}

/* ---- what the driver hands over ---- */

void
bcm_sta_event(const struct bcm_event *event)
{
	if (event->type == EVENT_ESCAN_RESULT) {
		scan_result(event);
		return;
	}
	hakios_say("bcm_sta: event %u: status %u, reason %u, flags %#x, %lu bytes\n", event->type, event->status, event->reason,
	    event->flags, (unsigned long)event->length);
}

void
bcm_sta_frame(__unused const uint8_t *frame, __unused size_t length)
{
}

/* ---- the start ---- */

static int
events_wanted(void)
{
	static const uint8_t wanted[] = { EVENT_SET_SSID, EVENT_AUTH, EVENT_DEAUTH, EVENT_DEAUTH_IND, EVENT_ASSOC, EVENT_DISASSOC,
		EVENT_DISASSOC_IND, EVENT_LINK, EVENT_ROAM, EVENT_PSK_SUP, EVENT_ESCAN_RESULT };
	uint8_t mask[16] = { 0 };

	for (unsigned i = 0; i < sizeof(wanted); i++) {
		mask[wanted[i] / 8] |= (uint8_t)(1u << wanted[i] % 8);
	}
	return bcm4375_set("event_msgs", mask, sizeof(mask));
}

void
bcm_sta_start(void)
{
	struct hakios_sta_scan every = { 0 };
	uint32_t zero = 0;
	int error;

	heard = kalloc_data(HEARD_MOST * sizeof(*heard), Z_WAITOK | Z_ZERO);
	if (heard == NULL || rules_load() != 0) {
		return;
	}
	(void)bcm4375_get("cur_etheraddr", own_address, sizeof(own_address));
	hakios_say("bcm_sta: its address begins %02x:%02x:%02x\n", own_address[0], own_address[1], own_address[2]);
	say_text("cap");
	say_text("clmver");
	say_number("sup_wpa");
	say_number("mfp");
	say_number("wsec");
	(void)events_wanted();
	error = bcm4375_command(WLC_UP, &zero, sizeof(zero));
	hakios_say("bcm_sta: the radio is %s\n", error == 0 ? "on" : "NOT ON");
	error = sta_scan(&every);
	hakios_say("bcm_sta: a scan: %s; %u access points\n", error == 0 ? "done" : "FAILED", heard_count);
	for (unsigned i = 0; i < heard_count; i++) {
		hakios_say("bcm_sta: heard %u: %u MHz, %d dBm, a name of %u letters, %u bytes of elements\n", i, heard[i].frequency,
		    heard[i].rssi, heard[i].ssid_length, heard[i].elements_length);
	}
}

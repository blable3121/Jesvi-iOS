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
#include <sys/kpi_mbuf.h>
#include <sys/random.h>
#include <sys/systm.h>

#include "bcm4375.h"
#include "cache.h"
#include "kernel.h"
#include "log.h"
#include "lx_wpa.h"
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

/* what a network is protected with, as the firmware is told */
#define SECURITY_TKIP           2u
#define SECURITY_AES            4u
#define KEYS_WPA2_PASSPHRASE    0x80u
#define CIPHER_TKIP             2u
#define CIPHER_CCM              4u

struct escan {
	uint32_t version;                       /* 2 */
	uint16_t action, number;
	/* from here on: "scan parameters", version 2 */
	uint16_t form, length;
	uint32_t name_length;
	uint8_t name[32], bssid[6];
	int8_t kind;
	uint8_t pad;
	uint32_t flags;                         /* 1: only listen */
	int32_t probes, active_ms, passive_ms, home_ms;
	uint32_t channels;                      /* how many, and in the upper half how many names */
	uint16_t channel[64];
};

struct join {
	uint32_t name_length;
	uint8_t name[32], bssid[6];
	uint16_t bssids;
	int32_t channels;
	uint16_t channel[2];
};

struct key {
	uint32_t index, length;
	uint8_t key[32];
	uint32_t pad[18], cipher, flags, pad2[3];
	int32_t counter_known;
	uint32_t pad3, counter_high;
	uint16_t counter_low, pad4;
	uint32_t pad5[2];
	uint8_t address[6], pad6[2];
};
_Static_assert(sizeof(struct key) == 164 && offsetof(struct escan, channel) == 80 && sizeof(struct join) == 52, "a request's size");

static LCK_GRP_DECLARE(sta_group, "hakios_bcm_sta");
static LCK_MTX_DECLARE(heard_lock, &sta_group);
static struct hakios_sta_bss *heard;
static unsigned heard_count;
static volatile int scan_over;                  /* 0 under way, 1 done, -1 given up */
static uint16_t scan_number;
static uint8_t own_address[6];

/* ---- the network joined, or being joined ---- */
static LCK_MTX_DECLARE(state_lock, &sta_group);
static struct hakios_sta_state station;
static struct hakios_sta_channel channel_list[80];
static unsigned channel_count;
static struct lx_wpa wpa;
static uint8_t own_rsn[22];
static bool protected_network;
static volatile int link;                       /* 1 the firmware has joined, -1 it has not or no more */
static volatile uint32_t link_reason;
static volatile bool leaving;                   /* what goes is meant to */
static volatile uint32_t station_bell;          /* a message of the handshake, or the link: whoever waits looks */

/* messages of the handshake as they come in, for whoever may make requests */
#define MESSAGES                8
#define MESSAGE_MOST            512
static struct { uint16_t length; uint8_t bytes[MESSAGE_MOST]; } message[MESSAGES];
static volatile uint32_t messages_in, messages_out;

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

/* A channel, 20 MHz wide, in the firmware's way. */
static uint16_t
frequency_spec(unsigned f)
{
	return (uint16_t)(f >= 5000 ? 0xd000 | (f - 5000) / 5 : 0x1000 | (f == 2484 ? 14 : (f - 2407) / 5));
}

/* A short sleep that ends when something has rung since `seen`. */
static void
station_wait(uint32_t seen, unsigned ms)
{
	assert_wait_timeout((event_t)&station_bell, THREAD_UNINT, ms, NSEC_PER_MSEC);
	if (station_bell != seen) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	}
	thread_block(THREAD_CONTINUE_NULL);
}

static void
station_ring(void)
{
	station_bell++;
	thread_wakeup((event_t)&station_bell);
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
bcm_scan(const struct hakios_sta_scan *what)
{
	static struct escan scan;
	unsigned count = 0;
	int error;

	bzero(&scan, sizeof(scan));
	scan.version = 2;
	scan.action = 1;
	scan.form = 2;
	scan.length = 76;
	scan.number = ++scan_number;
	memset(scan.bssid, 0xff, 6);
	scan.kind = 2;
	scan.flags = what->passive ? 1 : 0;
	scan.name_length = what->ssid_length;
	memcpy(scan.name, what->ssid, what->ssid_length);
	scan.probes = scan.home_ms = -1;
	scan.active_ms = scan.passive_ms = what->dwell_ms != 0 ? what->dwell_ms : -1;
	for (; count < what->frequency_count && count < 64; count++) {
		scan.channel[count] = frequency_spec(what->frequencies[count]);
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

/* ---- the network's protection ---- */

static const uint8_t *
element(const uint8_t *elements, size_t length, uint8_t kind)
{
	for (size_t at = 0; at + 2 <= length && at + 2 + elements[at + 1] <= length; at += 2u + elements[at + 1]) {
		if (elements[at] == kind) {
			return elements + at;
		}
	}
	return NULL;
}

/* Whether a network can be joined with a passphrase: NULL, and what it ciphers frames to everybody with; or what is in the way. */
static const char *
protection(const struct hakios_sta_bss *bss, unsigned *group_cipher, bool *protected_frames)
{
	static const uint8_t suite[3] = { 0x00, 0x0f, 0xac };
	const uint8_t *rsn = element(bss->elements, bss->elements_length, 48), *at, *end;
	bool ccmp = false, passphrase = false;
	unsigned count;

	if (rsn == NULL || rsn[1] < 8 || memcmp(rsn + 4, suite, 3) != 0) {
		return "it is not protected the way of WPA2";
	}
	at = rsn + 8;
	end = rsn + 2 + rsn[1];
	*group_cipher = rsn[7];
	count = le16(at);
	for (at += 2; count != 0 && end - at >= 4; count--, at += 4) {
		ccmp |= memcmp(at, suite, 3) == 0 && at[3] == 4;
	}
	if (end - at < 2) {
		return "it names no kind of key";
	}
	count = le16(at);
	for (at += 2; count != 0 && end - at >= 4; count--, at += 4) {
		passphrase |= memcmp(at, suite, 3) == 0 && at[3] == 2;
	}
	*protected_frames = end - at >= 2 && (at[0] & 0x40) != 0;
	if (*group_cipher != 4 && *group_cipher != 2) {
		return "it ciphers frames to everybody with something other than CCMP or TKIP";
	}
	if (!ccmp || !passphrase) {
		return ccmp ? "it takes no passphrase of the WPA2 kind (WPA3 only, or an enterprise's)" : "it does not offer CCMP";
	}
	return *protected_frames ? "it requires protected management frames, which are not done here" : NULL;
}

static int
key_set(const uint8_t *key, unsigned length, unsigned index, const uint8_t *peer, const uint8_t counter[8])
{
	static struct key k;
	int error;

	bzero(&k, sizeof(k));
	k.index = index;
	k.length = length;
	memcpy(k.key, key, length);
	k.cipher = length == 32 ? CIPHER_TKIP : CIPHER_CCM;
	if (length == 32) {
		/* (the firmware wants Michael's keys the way round the access point has them) */
		memcpy(k.key + 16, key + 24, 8);
		memcpy(k.key + 24, key + 16, 8);
	}
	if (peer != NULL) {
		memcpy(k.address, peer, 6);
	} else {
		k.flags = 2;
		k.counter_known = 1;
		k.counter_high = le32(counter + 2);
		k.counter_low = le16(counter);
	}
	error = bcm4375_set("wsec_key", &k, sizeof(k));
	bzero(&k, sizeof(k));
	return error;
}

/*
 * The messages of the handshake that have come in, each answered. On the thread that joins while it joins, on the
 * station's own later (a new key for the group). What the last one was; an errno's negative for what cannot go on.
 */
static int
messages_answer(void)
{
	static uint8_t reply[14 + LX_WPA_REPLY_MOST];
	int last = LX_WPA_NOTHING;

	while (messages_out != messages_in) {
		const uint8_t *frame = message[messages_out % MESSAGES].bytes;
		unsigned length = message[messages_out % MESSAGES].length, reply_length = 0;
		const char *why = "";
		int said = LX_WPA_NOTHING, error = 0;

		if (memcmp(frame + 6, wpa.peer, 6) == 0) {
			said = lx_wpa_message(&wpa, frame + 14, length - 14, reply + 14, &reply_length, &why);
		}
		hakios_barrier();
		messages_out++;
		if (reply_length != 0) {
			memcpy(reply, wpa.peer, 6);
			memcpy(reply + 6, own_address, 6);
			reply[12] = 0x88;
			reply[13] = 0x8e;
			if (!bcm4375_send(NULL, reply, 14 + reply_length)) {
				hakios_say("bcm_sta: AN ANSWER OF THE HANDSHAKE DID NOT GO OUT\n");
			}
			/* (it goes out as it is: with the key set first it would be ciphered with a key the other does not use yet) */
			bcm4375_send_wait(300);
		}
		if (said == LX_WPA_KEYS) {
			error = key_set(wpa.pairwise, 16, 0, wpa.peer, NULL);
		}
		if (said == LX_WPA_KEYS || said == LX_WPA_GROUP) {
			error = error != 0 ? error : key_set(wpa.group, wpa.group_length, wpa.group_index, NULL, wpa.group_counter);
		}
		hakios_say("bcm_sta: the handshake: a message of %u bytes: %s%s; %d\n", length - 14, said == LX_WPA_ANSWER ? "the first, answered" :
		    said == LX_WPA_KEYS ? "the third, signed with the key we have too: the keys are set" : said == LX_WPA_GROUP ?
		    "a new key for the group" : said == LX_WPA_AGAIN ? "one already taken" : said == LX_WPA_REFUSED ? "REFUSED: " :
		    said == LX_WPA_BAD ? "NOT GOOD: " : "not one to answer", why, error);
		if (error != 0 || said == LX_WPA_REFUSED) {
			return -EIO;
		}
		if (said == LX_WPA_KEYS || last != LX_WPA_KEYS) {
			last = said;
		}
	}
	return last;
}

/* ---- joining and leaving ---- */

static void
phase_set(enum hakios_sta_phase phase, int error)
{
	lck_mtx_lock(&state_lock);
	station.phase = phase;
	station.last_error = error;
	if (phase != HAKIOS_STA_JOINED) {
		station.tx_kbps = 0;
		station.noise = 0;
	}
	lck_mtx_unlock(&state_lock);
}

static void
network_leave(void)
{
	uint8_t reason[16] = { 0 };

	if (station.phase != HAKIOS_STA_JOINED && station.phase != HAKIOS_STA_JOINING) {
		return;
	}
	leaving = true;
	hakios_net_link_state(false);
	memcpy(reason + 4, station.bss.bssid, 6);
	reason[0] = 8;                                  /* "leaving" */
	(void)bcm4375_command(WLC_DISASSOC, reason, 12);
	bcm4375_flow_close();
	bzero(&wpa, sizeof(wpa));
	messages_out = messages_in;
	link = 0;
	leaving = false;
	phase_set(HAKIOS_STA_IDLE, 0);
}

static int
sta_leave(void)
{
	network_leave();
	return 0;
}

/* The access point of that name heard best (or the one asked for), copied out of the last scan. */
static bool
target_find(const struct hakios_sta_join *what, struct hakios_sta_bss *target)
{
	static const uint8_t any[6];
	bool found = false;

	lck_mtx_lock(&heard_lock);
	for (unsigned i = 0; i < heard_count; i++) {
		if (heard[i].ssid_length == what->ssid_length && memcmp(heard[i].ssid, what->ssid, what->ssid_length) == 0 &&
		    (memcmp(what->bssid, any, 6) == 0 || memcmp(what->bssid, heard[i].bssid, 6) == 0) &&
		    (!found || heard[i].rssi > target->rssi)) {
			memcpy(target, &heard[i], sizeof(*target));
			found = true;
		}
	}
	lck_mtx_unlock(&heard_lock);
	return found;
}

static int
network_join(const struct hakios_sta_join *what, const struct hakios_sta_bss *target)
{
	unsigned group_cipher = 0;
	bool protected_frames = false;
	const char *obstacle = NULL;
	struct join join = { 0 };
	uint32_t one = 1, zero = 0;
	int error, said = LX_WPA_NOTHING;

	protected_network = what->security != HAKIOS_STA_OPEN;
	if (protected_network) {
		obstacle = protection(target, &group_cipher, &protected_frames);
	} else if (target->capability & 0x10) {
		obstacle = "it is protected, and is asked for as if it were not";
	}
	hakios_say("bcm_sta: to join: %u MHz, %d dBm, %s%s\n", target->frequency, target->rssi, obstacle != NULL ? "IT CANNOT BE: " :
	    protected_network ? "WPA2" : "open", obstacle != NULL ? obstacle : "");
	if (obstacle != NULL) {
		return ENOTSUP;
	}
	bzero(&wpa, sizeof(wpa));
	memcpy(wpa.own, own_address, 6);
	memcpy(wpa.peer, target->bssid, 6);
	if (protected_network) {
		const uint8_t *rsn = element(target->elements, target->elements_length, 48);

		memcpy(own_rsn, "\x30\x14\x01\x00\x00\x0f\xac\x04\x01\x00\x00\x0f\xac\x04\x01\x00\x00\x0f\xac\x02\x00\x00", 22);
		own_rsn[7] = (uint8_t)group_cipher;
		wpa.group_cipher = group_cipher;
		if (what->passphrase_length != 0) {
			lx_wpa_pmk(what->passphrase, what->passphrase_length, what->ssid, what->ssid_length, wpa.pmk);
		} else {
			memcpy(wpa.pmk, what->pmk, sizeof(wpa.pmk));
		}
		read_random(wpa.own_nonce, sizeof(wpa.own_nonce));
		wpa.rsn = own_rsn;
		wpa.rsn_length = sizeof(own_rsn);
		wpa.target_rsn = rsn;
		wpa.target_rsn_length = 2u + rsn[1];
	}
	messages_out = messages_in;
	link = 0;
	error = bcm4375_command(WLC_SET_INFRA, &one, sizeof(one));
	error = error != 0 ? error : bcm4375_set_number("auth", 0);
	error = error != 0 ? error : bcm4375_set_number("mfp", 0);
	error = error != 0 ? error : bcm4375_set_number("wsec", !protected_network ? 0 : SECURITY_AES | (group_cipher == 2 ? SECURITY_TKIP : 0));
	error = error != 0 ? error : bcm4375_set_number("wpa_auth", protected_network ? KEYS_WPA2_PASSPHRASE : 0);
	error = error != 0 ? error : bcm4375_set("wpaie", own_rsn, protected_network ? sizeof(own_rsn) : 0);
	(void)bcm4375_command(WLC_SET_PM, &zero, sizeof(zero));
	if (error != 0) {
		return error;
	}
	join.name_length = target->ssid_length;
	memcpy(join.name, target->ssid, target->ssid_length);
	memcpy(join.bssid, target->bssid, 6);
	join.channels = 1;
	join.channel[0] = frequency_spec(target->frequency);
	error = bcm4375_command(WLC_SET_SSID, &join, sizeof(join));
	for (unsigned waited = 0; error == 0 && link == 0 && waited < 100; waited++) {
		uint32_t seen = station_bell;

		if (link == 0) {
			station_wait(seen, 100);
		}
	}
	if (error != 0 || link != 1) {
		hakios_say("bcm_sta: NOT JOINED: %d, link %d, reason %u\n", error, link, link_reason);
		return error != 0 ? error : link == 0 ? ETIMEDOUT : ECONNREFUSED;
	}
	if ((error = bcm4375_flow_open(target->bssid, own_address)) != 0) {
		return error;
	}
	for (unsigned waited = 0; protected_network && waited < 80; waited++) {
		uint32_t seen = station_bell;

		said = messages_answer();
		if (said == LX_WPA_KEYS || said < LX_WPA_BAD) {
			break;
		}
		if (link != 1) {
			/* (most let whoever has the wrong passphrase wait and then go: no answer of theirs to message 2) */
			hakios_say("bcm_sta: THE ACCESS POINT LETS US GO in the handshake (reason %u): not its passphrase, most likely\n", link_reason);
			return EACCES;
		}
		station_wait(seen, 100);
	}
	if (protected_network && said != LX_WPA_KEYS) {
		hakios_say("bcm_sta: NO KEYS: the handshake did not come to its end (%d)\n", said);
		return said == LX_WPA_ANSWER || said == LX_WPA_NOTHING ? EACCES : EIO;
	}
	return 0;
}

static bool     sta_quality(void);

static int
sta_join(const struct hakios_sta_join *what)
{
	static struct hakios_sta_bss target;
	struct hakios_sta_scan scan = { 0 };
	uint32_t saving = 2;
	bool found;
	int error;

	network_leave();
	phase_set(HAKIOS_STA_JOINING, 0);
	scan.ssid_length = what->ssid_length;
	memcpy(scan.ssid, what->ssid, sizeof(scan.ssid));
	found = target_find(what, &target);
	for (unsigned attempt = 0; attempt < 3 && !found; attempt++) {
		(void)bcm_scan(&scan);
		found = target_find(what, &target);
	}
	if (!found) {
		hakios_say("bcm_sta: the network wanted (a name of %u letters) IS NOT HEARD\n", what->ssid_length);
		phase_set(HAKIOS_STA_IDLE, ENOENT);
		return ENOENT;
	}
	lck_mtx_lock(&state_lock);
	memcpy(&station.bss, &target, sizeof(station.bss));
	lck_mtx_unlock(&state_lock);
	if ((error = network_join(what, &target)) != 0) {
		network_leave();
		phase_set(HAKIOS_STA_IDLE, error);
		return error;
	}
	phase_set(HAKIOS_STA_JOINED, 0);
	(void)bcm4375_command(WLC_SET_PM, &saving, sizeof(saving));
	(void)sta_quality();
	hakios_net_link_state(true);
	hakios_say("bcm_sta: JOINED\n");
	return 0;
}

/* The network is gone by itself, or a message of the handshake came after the join: the station's own thread. */
static void
station_runs(__unused void *parameter, __unused wait_result_t result)
{
	thread_set_thread_name(current_thread(), "wifi-station");
	for (;;) {
		uint32_t seen = station_bell;

		if (station.phase == HAKIOS_STA_JOINED && !leaving) {
			if (link != 1) {
				hakios_say("bcm_sta: THE NETWORK IS LOST (reason %u)\n", link_reason);
				hakios_net_link_state(false);
				bcm4375_flow_close();
				phase_set(HAKIOS_STA_IDLE, ENETDOWN);
				hakios_sta_lost(ENETDOWN);
			} else if (protected_network && messages_answer() < LX_WPA_BAD) {
				link_reason = 0;
				link = -1;
				continue;
			}
		}
		station_wait(seen, 2000);
	}
}

/* ---- what else is asked ---- */

static int
sta_scan(const struct hakios_sta_scan *what)
{
	enum hakios_sta_phase before = station.phase;
	int error;

	if (before != HAKIOS_STA_JOINED) {
		phase_set(HAKIOS_STA_SCANNING, station.last_error);
	}
	error = bcm_scan(what);
	if (before != HAKIOS_STA_JOINED) {
		phase_set(before, station.last_error);
	}
	return error;
}

static void
sta_heard(void (*each)(const struct hakios_sta_bss *bss, void *context), void *context)
{
	lck_mtx_lock(&heard_lock);
	for (unsigned i = 0; i < heard_count; i++) {
		each(&heard[i], context);
	}
	lck_mtx_unlock(&heard_lock);
}

static int
sta_power(bool on)
{
	uint32_t zero = 0;
	int error;

	if (!on) {
		network_leave();
	}
	error = bcm4375_command(on ? WLC_UP : WLC_DOWN, &zero, sizeof(zero));
	phase_set(on && error == 0 ? HAKIOS_STA_IDLE : HAKIOS_STA_OFF, 0);
	return error;
}

static void
sta_state(struct hakios_sta_state *state)
{
	lck_mtx_lock(&state_lock);
	memcpy(state, &station, sizeof(*state));
	lck_mtx_unlock(&state_lock);
}

static unsigned
sta_channels(struct hakios_sta_channel *channels, unsigned most)
{
	unsigned count = channel_count < most ? channel_count : most;

	memcpy(channels, channel_list, count * sizeof(*channels));
	return count;
}

static bool
sta_quality(void)
{
	struct { int32_t value; uint8_t address[8]; } rssi = { 0 };
	int32_t noise = 0;
	uint32_t rate = 0;
	bool changed;

	if (bcm4375_command(WLC_GET_RSSI, &rssi, sizeof(rssi)) != 0 || bcm4375_command(WLC_GET_RATE, &rate, sizeof(rate)) != 0) {
		return false;
	}
	(void)bcm4375_command(WLC_GET_PHY_NOISE, &noise, sizeof(noise));
	lck_mtx_lock(&state_lock);
	changed = station.bss.rssi != (int16_t)rssi.value || station.tx_kbps != rate * 500;
	if (rssi.value < 0) {
		station.bss.rssi = (int16_t)rssi.value;
	}
	station.tx_kbps = rate * 500;
	station.noise = (int16_t)(noise < 0 ? noise : 0);
	lck_mtx_unlock(&state_lock);
	return changed;
}

static struct hakios_sta_ops sta_ops = {
	.power = sta_power,
	.scan = sta_scan,
	.heard = sta_heard,
	.join = sta_join,
	.leave = sta_leave,
	.state = sta_state,
	.channels = sta_channels,
	.quality = sta_quality,
};

/* ---- the link behind en0 ---- */

static bool
link_transmit(mbuf_t packet, size_t length)
{
	return bcm4375_send(packet, NULL, length);
}

static struct hakios_net_link sta_link = {
	.name = "the phone's radio (BCM4375)",
	.wireless = true,
	.transmit = link_transmit,
};

/* ---- what the driver hands over, on its thread ---- */

void
bcm_sta_event(const struct bcm_event *event)
{
	switch (event->type) {
	case EVENT_ESCAN_RESULT:
		scan_result(event);
		return;
	case EVENT_LINK:
		if (event->flags & 1) {
			link = 1;
		} else {
			link_reason = event->reason;
			link = -1;
		}
		break;
	case EVENT_SET_SSID:
		if (event->status != STATUS_SUCCESS && link == 0) {
			link_reason = event->status;
			link = -1;
		}
		break;
	case EVENT_DEAUTH:
	case EVENT_DEAUTH_IND:
	case EVENT_DISASSOC_IND:
		link_reason = event->reason;
		link = -1;
		break;
	default:
		break;
	}
	hakios_say("bcm_sta: event %u: status %u, reason %u, flags %#x\n", event->type, event->status, event->reason, event->flags);
	station_ring();
}

void
bcm_sta_frame(const uint8_t *frame, size_t length)
{
	if (length >= 14 && frame[12] == 0x88 && frame[13] == 0x8e) {
		if (length <= MESSAGE_MOST && messages_in - messages_out < MESSAGES) {
			message[messages_in % MESSAGES].length = (uint16_t)length;
			memcpy(message[messages_in % MESSAGES].bytes, frame, length);
			hakios_barrier();
			messages_in++;
			station_ring();
		}
	} else if (length <= HAKIOS_NET_FRAME_MAX) {
		hakios_net_input(frame, length);
	}
}

/* ---- the start ---- */

static int
events_wanted(void)
{
	static const uint8_t wanted[] = { EVENT_SET_SSID, EVENT_AUTH, EVENT_DEAUTH, EVENT_DEAUTH_IND, EVENT_ASSOC, EVENT_DISASSOC,
		EVENT_DISASSOC_IND, EVENT_LINK, EVENT_PSK_SUP, EVENT_ESCAN_RESULT };
	uint8_t mask[16] = { 0 };

	for (unsigned i = 0; i < sizeof(wanted); i++) {
		mask[wanted[i] / 8] |= (uint8_t)(1u << wanted[i] % 8);
	}
	return bcm4375_set("event_msgs", mask, sizeof(mask));
}

/* What the radio may tune to, by the rules it was given: asked once. */
static void
channels_ask(void)
{
	struct { char name[4]; int32_t revision; char code[4]; } country = { 0 };

	channel_count = 0;
	for (unsigned channel = 1; channel <= 177 && channel_count < 80; channel++) {
		bool five = channel > 14;
		uint32_t about = (five ? 0xd000u : 0x1000u) | channel;

		if (five && (channel < 36 || (channel < 149 ? channel % 4 != 0 : channel % 4 != 1))) {
			continue;
		}
		if (bcm4375_get("per_chan_info", &about, sizeof(about)) != 0 || (about & 2) == 0 || (about & 0x40) != 0) {
			continue;
		}
		channel_list[channel_count].frequency = channel_frequency(channel, five);
		channel_list[channel_count++].flags = (uint16_t)(((about & 0x20) ? HAKIOS_STA_CHANNEL_PASSIVE : 0) |
		    ((about & 8) ? HAKIOS_STA_CHANNEL_RADAR : 0));
	}
	if (bcm4375_get("country", &country, sizeof(country)) == 0) {
		memcpy(station.country, country.name, 2);
	}
	hakios_say("bcm_sta: %u channels; the rules of %.2s/%d\n", channel_count, country.name, country.revision);
}

/* What a firmware that has just started is told, and its radio switched on. */
static int
radio_start(void)
{
	uint32_t zero = 0;
	int error = rules_load();

	if (error == 0) {
		(void)events_wanted();
		(void)bcm4375_set_number("roam_off", 1);        /* (another access point would want another handshake) */
		error = bcm4375_command(WLC_UP, &zero, sizeof(zero));
	}
	hakios_say("bcm_sta: the radio is %s\n", error == 0 ? "on" : "NOT ON");
	return error;
}

void
bcm_sta_again(void)
{
	/* (whoever is joined learns from station_runs() that this network is lost, and joins again) */
	link_reason = 0;
	link = -1;
	if (radio_start() != 0) {
		phase_set(HAKIOS_STA_OFF, 0);
	} else if (station.phase == HAKIOS_STA_OFF) {
		phase_set(HAKIOS_STA_IDLE, 0);
	}
	station_bell++;
	thread_wakeup((event_t)&station_bell);
}

void
bcm_sta_start(bool trial)
{
	struct hakios_sta_scan every = { 0 };
	thread_t thread;
	int error;

	heard = kalloc_data(HEARD_MOST * sizeof(*heard), Z_WAITOK | Z_ZERO);
	if (heard == NULL || bcm4375_get("cur_etheraddr", own_address, sizeof(own_address)) != 0) {
		return;
	}
	/* the interface before anything else: Darwin's Wi-Fi side looks for it once, as soon as it runs */
	memcpy(sta_link.address, own_address, 6);
	memcpy(sta_ops.address, own_address, 6);
	if (!hakios_net_attach(&sta_link)) {
		hakios_say("bcm_sta: EN0 HAS A LINK ALREADY\n");
	}
	error = radio_start();
	if (trial) {
		say_text("cap");
		say_text("clmver");
		say_number("mfp");
	}
	channels_ask();
	phase_set(error == 0 ? HAKIOS_STA_IDLE : HAKIOS_STA_OFF, 0);
	if (trial) {
		uint64_t began = now_us();

		error = bcm_scan(&every);
		hakios_say("bcm_sta: a scan: %s in %llu ms; %u access points\n", error == 0 ? "done" : "FAILED", (now_us() - began) / 1000,
		    heard_count);
		for (unsigned i = 0; i < heard_count; i++) {
			hakios_say("bcm_sta: heard %u: %u MHz, %d dBm, a name of %u letters, %u bytes of elements\n", i, heard[i].frequency,
			    heard[i].rssi, heard[i].ssid_length, heard[i].elements_length);
		}
	}
	if (kernel_thread_start(station_runs, NULL, &thread) != KERN_SUCCESS) {
		return;
	}
	thread_deallocate(thread);
	hakios_sta_attach(&sta_ops);
}

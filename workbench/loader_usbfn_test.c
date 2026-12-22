/*
 * The loader's USB device over UEFI's USB function protocol (arch/arm64/boot/src/usbfn.c), compiled as it is into a host
 * program, with a made-up controller and the computer at its other end: what Windows and Linux ask of a new device, in
 * the order they ask it, and a command and its answer after that. A device that answers one of these wrongly is one the
 * phone's loader cannot be reached through.
 *
 *   loader_usbfn_test SCENARIO
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "efi.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"

static efi_boot_services *BS;
#include "src/usbfn.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- the descriptors, as usb.c gives them ---------------------------------------------------------------- */

static const uint8_t dev_desc[18] = { 18, 1, 0x10, 0x02, 0, 0, 0, 64, 0xd1, 0x18, 0x0d, 0xd0, 0x00, 0x01, 1, 2, 3, 1 };
static const uint8_t cfg_desc[32] = {
	9, 2, 32, 0, 1, 1, 0, 0x80, 0x50, 9, 4, 0, 0, 2, 0xff, 0x42, 0x03, 4,
	7, 5, 0x81, 2, 0x00, 0x02, 0, 7, 5, 0x01, 2, 0x00, 0x02, 0,
};
static const uint8_t qualifier[10] = { 10, 6, 0x00, 0x02, 0xff, 0xff, 0xff, 64, 1, 0 };
static const uint8_t str0[4] = { 4, 3, 0x09, 0x04 }, str1[8] = { 8, 3, 'X', 0, 'N', 0, 'U', 0 };

/* ---- a controller: what was asked of it, and the messages it has for its user ------------------------------- */

static struct { uint32_t message; usbfn_payload payload; } waiting[16];
static unsigned waits, given;
static bool started, enabled, stalled, unstalled;
static unsigned stalled_endpoint, unstalled_endpoint, unstalled_direction;
static uint8_t answer[4096];                    /* what went to the host on endpoint 0 */
static int64_t answered;                        /* ... its length, -1: nothing did */
static struct { unsigned endpoint, direction; uint64_t size; void *buffer; unsigned times; } moved;
static usbfn_device_info *told;

static efi_status EFIAPI
start_controller(efi_usbfn_io *self)
{
	started = true;
	return 0;
}

static efi_status EFIAPI
configure(efi_usbfn_io *self, usbfn_device_info *info)
{
	if (!started) {
		return EFI_ERROR_BIT | 6;
	}
	told = info;
	enabled = true;
	return 0;
}

static efi_status EFIAPI
allocate(efi_usbfn_io *self, uint64_t size, void **buffer)
{
	*buffer = calloc(1, size);
	return 0;
}

static efi_status EFIAPI
set_stall(efi_usbfn_io *self, uint8_t endpoint, uint32_t direction, uint8_t *state)
{
	if (*state) {
		stalled = true;
		stalled_endpoint = endpoint;
	} else {
		unstalled = true;
		unstalled_endpoint = endpoint;
		unstalled_direction = direction;
	}
	return 0;
}

static efi_status EFIAPI
event_handler(efi_usbfn_io *self, uint32_t *message, uint64_t *size, usbfn_payload *payload)
{
	if (*size < sizeof(usbfn_payload)) {
		return EFI_ERROR_BIT | 5;
	}
	if (given == waits) {
		*message = UsbfnMsgNone;
		*size = 0;
		return 0;
	}
	*message = waiting[given].message;
	*payload = waiting[given++].payload;
	return 0;
}

static efi_status EFIAPI
transfer(efi_usbfn_io *self, uint8_t endpoint, uint32_t direction, uint64_t *size, void *buffer)
{
	if (endpoint == 0) {
		answered = (int64_t)*size;
		memcpy(answer, buffer, *size);
		return 0;
	}
	moved.endpoint = endpoint;
	moved.direction = direction;
	moved.size = *size;
	moved.buffer = buffer;
	moved.times++;
	return 0;
}

static efi_usbfn_io controller = { .revision = 0x10000, .start_controller = start_controller, .configure_enable_endpoints = configure,
	.allocate_transfer_buffer = allocate, .set_endpoint_stall_state = set_stall, .event_handler = event_handler, .transfer = transfer };
static bool there = true;

static efi_status EFIAPI
locate_protocol(const efi_guid *guid, void *registration, void **interface)
{
	static const efi_guid want = EFI_USBFN_IO_GUID;

	if (!there || memcmp(guid, &want, sizeof(want)) != 0) {
		return EFI_ERROR_BIT | 14;
	}
	*interface = &controller;
	return 0;
}

static efi_boot_services services = { .locate_protocol = locate_protocol };
static usb_device_protocol *device;

static void
plugged_in(void)
{
	static const void *configuration = cfg_desc, *strings[2] = { str0, str1 };
	static usb_device_descriptor_set set;

	BS = &services;
	device = usbfn_find();
	CHECK(device != NULL, "found");
	set.device_descriptor = dev_desc;
	set.descriptors = &configuration;
	set.device_qualifier = qualifier;
	set.string_count = 2;
	set.strings = strings;
	CHECK(device->start_ex(&set) == 0 && enabled, "started, then its endpoints");
}

/* one message, and what the loader's server is told of it */
static uint32_t
message(uint32_t what, usbfn_payload payload, usb_device_event_data *data)
{
	uint32_t event = 99;
	uint64_t size = 0;

	waiting[0].message = what;
	waiting[0].payload = payload;
	waits = 1;
	given = 0;
	CHECK(device->handle_event(&event, &size, data) == 0, "taken");
	return event;
}

/* a request of the host's on endpoint 0: the answer's length, -1 for a stall, -2 for one without an answer */
static int64_t
request(uint8_t type, uint8_t what, uint16_t value, uint16_t index, uint16_t length, uint32_t *event)
{
	usb_device_event_data data;
	uint32_t e;

	answered = -1;
	stalled = unstalled = false;
	e = message(UsbfnMsgSetupPacket, (usbfn_payload){ .setup = { type, what, value, index, length } }, &data);
	if (event != NULL) {
		*event = e == UsbDeviceEventDeviceStateChange ? 100 + data.device_state : e;
	} else {
		CHECK(e == UsbDeviceEventNoEvent, "nothing for the server: %u", e);
	}
	CHECK(!(stalled && answered >= 0), "not both an answer and a stall");
	return stalled ? -1 : answered >= 0 ? answered : -2;
}

/* ---- scenarios -------------------------------------------------------------------------------------------- */

/* what a computer asks of a new device before it uses it */
static void
a_new_device(void)
{
	uint32_t event;

	plugged_in();
	CHECK(request(0x80, 6, 0x0100, 0, 64, NULL) == 18 && answer[0] == 18 && answer[2] == 0 && answer[3] == 2 && answer[8] == 0xd1 && answer[9] == 0x18,
	    "the device's descriptor, of USB 2.0");
	CHECK(request(0x80, 6, 0x0100, 0, 8, NULL) == 8, "or as much of it as is asked for");
	CHECK(request(0x80, 6, 0x0200, 0, 9, NULL) == 9 && answer[2] == 32, "a configuration's head");
	CHECK(request(0x80, 6, 0x0200, 0, 255, NULL) == 32 && memcmp(answer, cfg_desc, 32) == 0, "and all of it");
	CHECK(request(0x80, 6, 0x0300, 0, 255, NULL) == 4 && memcmp(answer, str0, 4) == 0, "the languages");
	CHECK(request(0x80, 6, 0x0301, 0x409, 255, NULL) == 8 && memcmp(answer, str1, 8) == 0, "a string");
	CHECK(request(0x80, 6, 0x0302, 0x409, 255, NULL) == -1, "a string there is none of: a stall");
	CHECK(request(0x80, 6, 0x0600, 0, 10, NULL) == 10 && memcmp(answer, qualifier, 10) == 0, "the qualifier");
	CHECK(request(0x80, 6, 0x0f00, 0, 5, NULL) == -1, "no BOS");
	CHECK(request(0x80, 0, 0, 0, 2, NULL) == 2 && answer[0] == 0, "its status");
	CHECK(request(0x80, 8, 0, 0, 1, NULL) == 1 && answer[0] == 0, "not configured yet");
	CHECK(request(0x00, 9, 1, 0, 0, &event) == -2 && event == 100 + UsbDeviceStateConnected, "configured: the server is told: %u", event);
	CHECK(request(0x80, 8, 0, 0, 1, NULL) == 1 && answer[0] == 1, "and that is its configuration");
	CHECK(request(0x02, 1, 0, 0x81, 0, NULL) == -2 && unstalled && unstalled_endpoint == 1 && unstalled_direction == UsbfnHostIn, "a halt cleared");
	CHECK(request(0x21, 0x22, 3, 0, 0, NULL) == -1 && stalled_endpoint == 0, "a class's request: a stall");
	CHECK(request(0x40, 1, 0, 0, 8, NULL) == -1, "data nobody asked for: a stall");
}

/* Microsoft's descriptors: WinUSB for the interface, and the GUID fastboot.exe finds it by */
static void
windows_driver(void)
{
	static const char guid[] = "{F72FE0D4-CBCB-407D-8814-9ED673D0DD6B}";
	uint32_t length, at;
	uint8_t code;
	bool same = true;

	plugged_in();
	CHECK(request(0x80, 6, 0x03ee, 0, 255, NULL) == 18 && answer[0] == 18 && memcmp(answer + 2, "M\0S\0F\0T\0001\0000\0000\0", 14) == 0, "\"MSFT100\"");
	code = answer[16];
	CHECK(request(0xc0, code, 0, 4, 16, NULL) == 16 && answer[0] == 40 && answer[6] == 4 && answer[8] == 1, "one interface's");
	CHECK(request(0xc0, code, 0, 4, 40, NULL) == 40 && memcmp(answer + 18, "WINUSB\0\0", 8) == 0, "WinUSB");
	CHECK(request(0xc1, code, 0, 5, 10, NULL) == 10, "the properties' head");
	length = answer[0] | (uint32_t)answer[1] << 8;
	CHECK(request(0xc1, code, 0, 5, (uint16_t)length, NULL) == (int64_t)length && length == 142, "the properties: %u", length);
	CHECK(answer[6] == 5 && answer[8] == 1 && answer[10] == length - 10 && answer[14] == 1, "one, a text");
	at = 18;
	CHECK(answer[at] == 40 && answer[at + 2] == 'D' && answer[at + 2 + 40 - 4] == 'D', "its name");
	at += 2 + 40;
	CHECK(answer[at] == 2 * sizeof(guid) && at + 4 + 2 * sizeof(guid) == length, "its length, which ends the answer");
	for (unsigned i = 0; i < sizeof(guid); i++) {
		same = same && answer[at + 4 + 2 * i] == guid[i] && answer[at + 5 + 2 * i] == 0;
	}
	CHECK(same, "the GUID");
	CHECK(request(0xc0, code + 1, 0, 4, 40, NULL) == -1, "another vendor's request: a stall");
}

/* a command and its answer; a cable pulled out and put back */
static void
transfers(void)
{
	usb_device_event_data data;
	static uint8_t buffer[512];
	usbfn_payload p;
	uint32_t event;

	plugged_in();
	CHECK(told->configurations[0]->interfaces[0]->endpoints[0] != NULL && ((const uint8_t *)told->configurations[0]->interfaces[0]->endpoints[0])[2] == 0x81 &&
	    ((const uint8_t *)told->configurations[0]->interfaces[0]->endpoints[1])[2] == 0x01 &&
	    ((const uint8_t *)told->configurations[0]->interfaces[0]->interface)[4] == 2, "the controller knows the two endpoints");
	request(0x00, 9, 1, 0, 0, &event);
	CHECK(device->send(0x01, sizeof(buffer), buffer) == 0 && moved.endpoint == 1 && moved.direction == UsbfnHostOut && moved.size == 512 &&
	    moved.buffer == buffer, "waiting for a command");
	memset(&p, 0, sizeof(p));
	p.transfer.bytes = 14;
	p.transfer.status = UsbfnTransferComplete;
	p.transfer.endpoint = 1;
	p.transfer.direction = UsbfnHostOut;
	p.transfer.buffer = buffer;
	CHECK(message(UsbfnMsgEndpointStatusChangedRx, p, &data) == UsbDeviceEventTransferNotification && data.transfer.endpoint_index == 0x01 &&
	    data.transfer.bytes_completed == 14 && data.transfer.status == UsbDeviceTransferStatusCompleteOK && data.transfer.data_buffer == buffer, "it came");
	CHECK(device->send(0x81, 4, buffer) == 0 && moved.direction == UsbfnHostIn && moved.size == 4, "the answer");
	p.transfer.direction = UsbfnHostIn;
	CHECK(message(UsbfnMsgEndpointStatusChangedTx, p, &data) == UsbDeviceEventTransferNotification && data.transfer.endpoint_index == 0x81, "it went");
	p.transfer.status = 2;
	CHECK(message(UsbfnMsgEndpointStatusChangedTx, p, &data) == UsbDeviceEventTransferNotification &&
	    data.transfer.status == UsbDeviceTransferStatusCancelled, "one that was ended is not one that went");
	p.transfer.endpoint = 0;
	CHECK(message(UsbfnMsgEndpointStatusChangedTx, p, &data) == UsbDeviceEventNoEvent, "endpoint 0's are not the server's");
	CHECK(message(UsbfnMsgBusEventReset, p, &data) == UsbDeviceEventDeviceStateChange && data.device_state == UsbDeviceStateDisconnected, "a reset");
	CHECK(message(UsbfnMsgBusEventReset, p, &data) == UsbDeviceEventNoEvent, "a second is no news");
	CHECK(request(0x00, 9, 1, 0, 0, &event) == -2 && event == 100 + UsbDeviceStateConnected, "in use again");
	CHECK(request(0x00, 9, 0, 0, 0, &event) == -2, "configuration none");
	there = false;
	CHECK(usbfn_find() == NULL, "firmware without the protocol");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "a_new_device", a_new_device }, { "windows_driver", windows_driver }, { "transfers", transfers },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}

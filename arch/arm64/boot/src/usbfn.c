/* Part of the loader (included by loader.c, not compiled alone): the USB device protocol usb.c speaks, over UEFI's own USB function protocol. */
/* ------------------------------------------------------------------------ */
/*
 * UEFI 2.5 has a protocol for a USB device controller (EFI_USBFN_IO_PROTOCOL), and Mu-Silicium has it for Samsung's
 * phones; it moves transfers and nothing more. What is above that is here: the host's requests for the descriptors, and
 * Microsoft's descriptors by which Windows gives the interface WinUSB and the GUID that fastboot.exe looks for, so that
 * no driver has to be installed on the computer.
 */
#define USBFN_MS_REQUEST        0x20            /* the vendor request Windows is told to ask with */

static const uint8_t usbfn_ms_string[18] = { 18, 3, 'M', 0, 'S', 0, 'F', 0, 'T', 0, '1', 0, '0', 0, '0', 0, USBFN_MS_REQUEST, 0 };
static const uint8_t usbfn_ms_compatible[40] = {
	40, 0, 0, 0, 0x00, 0x01, 4, 0, 1, 0, 0, 0, 0, 0, 0, 0,
	0, 1, 'W', 'I', 'N', 'U', 'S', 'B', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};
static const char usbfn_ms_name[] = "DeviceInterfaceGUID", usbfn_ms_guid[] = "{F72FE0D4-CBCB-407D-8814-9ED673D0DD6B}";
#define USBFN_MS_PROPERTIES     (10 + 10 + 2 * sizeof(usbfn_ms_name) + 4 + 2 * sizeof(usbfn_ms_guid))

static efi_usbfn_io *USBFN;
static usb_device_descriptor_set usbfn_set;
static uint8_t *usbfn_answer;                   /* what goes to the host on endpoint 0 */
static uint8_t usbfn_configuration;

static uint32_t
usbfn_put(uint32_t at, uint32_t value, unsigned bytes)
{
	for (; bytes != 0; bytes--, value >>= 8) {
		usbfn_answer[at++] = (uint8_t)value;
	}
	return at;
}

static uint32_t
usbfn_put_text(uint32_t at, const char *text, uint32_t characters)
{
	for (uint32_t i = 0; i < characters; i++) {
		at = usbfn_put(at, (uint8_t)text[i], 2);
	}
	return at;
}

/* The answer to a request that wants one, into usbfn_answer: its length, 0 if there is none. */
static uint32_t
usbfn_answer_to(const usb_setup *setup)
{
	const uint8_t *from = NULL;
	uint32_t n = 0;

	if ((setup->type & 0x60) == 0x40 && setup->request == USBFN_MS_REQUEST && setup->index == 4) {
		from = usbfn_ms_compatible;
		n = sizeof(usbfn_ms_compatible);
	} else if ((setup->type & 0x60) == 0x40 && setup->request == USBFN_MS_REQUEST && setup->index == 5) {
		n = usbfn_put(0, USBFN_MS_PROPERTIES, 4);
		n = usbfn_put(n, 0x0100, 2);
		n = usbfn_put(n, 5, 2);
		n = usbfn_put(n, 1, 2);                         /* one property, */
		n = usbfn_put(n, USBFN_MS_PROPERTIES - 10, 4);
		n = usbfn_put(n, 1, 4);                         /* a text (REG_SZ) */
		n = usbfn_put(n, 2 * sizeof(usbfn_ms_name), 2);
		n = usbfn_put_text(n, usbfn_ms_name, sizeof(usbfn_ms_name));
		n = usbfn_put(n, 2 * sizeof(usbfn_ms_guid), 4);
		return usbfn_put_text(n, usbfn_ms_guid, sizeof(usbfn_ms_guid));
	} else if ((setup->type & 0x60) != 0) {
		return 0;
	} else if (setup->request == 0) {                       /* GET_STATUS */
		return usbfn_put(0, 0, 2);
	} else if (setup->request == 8) {                       /* GET_CONFIGURATION */
		return usbfn_put(0, usbfn_configuration, 1);
	} else if (setup->request == 6) {                       /* GET_DESCRIPTOR */
		uint8_t which = (uint8_t)setup->value;

		switch (setup->value >> 8) {
		case 1:
			from = usbfn_set.device_descriptor;
			n = from[0];
			break;
		case 2:
			from = usbfn_set.descriptors[0];
			n = from[2] | (uint32_t)from[3] << 8;
			break;
		case 3:
			from = which == 0xee ? usbfn_ms_string : which < usbfn_set.string_count ? usbfn_set.strings[which] : NULL;
			n = from != NULL ? from[0] : 0;
			break;
		case 6:
			from = usbfn_set.device_qualifier;
			n = from[0];
			break;
		default:
			break;
		}
	}
	if (from != NULL) {
		memcpy(usbfn_answer, from, n);
	}
	return n;
}

/* A request on endpoint 0. (An address and the end of each request are the driver's own.) Returns whether the host has
 * just taken the device into use. */
static int
usbfn_request(const usb_setup *setup)
{
	uint8_t stall = 1;
	uint64_t n;

	if (setup->type & 0x80) {
		n = usbfn_answer_to(setup);
		n = n < setup->length ? n : setup->length;
		if (n != 0 && !EFI_ERROR(USBFN->transfer(USBFN, 0, UsbfnHostIn, &n, usbfn_answer))) {
			return 0;
		}
	} else if (setup->length == 0 && (setup->type & 0x60) == 0) {
		switch (setup->request) {
		case 9:                                         /* SET_CONFIGURATION */
			usbfn_configuration = (uint8_t)setup->value;
			return usbfn_configuration != 0;
		case 1:                                         /* CLEAR_FEATURE: an endpoint's halt */
			if ((setup->type & 0x1f) == 2 && setup->value == 0) {
				stall = 0;
				USBFN->set_endpoint_stall_state(USBFN, setup->index & 0xf,
				    setup->index & 0x80 ? UsbfnHostIn : UsbfnHostOut, &stall);
			}
			return 0;
		case 3:                                         /* SET_FEATURE */
		case 11:                                        /* SET_INTERFACE */
			return 0;
		default:
			break;
		}
	}
	USBFN->set_endpoint_stall_state(USBFN, 0, UsbfnHostOut, &stall);
	return 0;
}

static efi_status
usbfn_send(uint8_t endpoint, uint64_t size, void *buffer)
{
	return USBFN->transfer(USBFN, endpoint & 0xf, endpoint & 0x80 ? UsbfnHostIn : UsbfnHostOut, &size, buffer);
}

static efi_status EFIAPI
usbfn_handle_event(uint32_t *event, uint64_t *size, usb_device_event_data *data)
{
	uint32_t message = UsbfnMsgNone;
	usbfn_payload payload;
	uint64_t n = sizeof(payload);
	efi_status s = USBFN->event_handler(USBFN, &message, &n, &payload);

	*event = UsbDeviceEventNoEvent;
	if (EFI_ERROR(s)) {
		return s;
	}
	switch (message) {
	case UsbfnMsgSetupPacket:
		if (usbfn_request(&payload.setup)) {
			*event = UsbDeviceEventDeviceStateChange;
			data->device_state = UsbDeviceStateConnected;
		}
		break;
	case UsbfnMsgBusEventDetach:
	case UsbfnMsgBusEventReset:
		if (usbfn_configuration != 0) {
			usbfn_configuration = 0;
			*event = UsbDeviceEventDeviceStateChange;
			data->device_state = UsbDeviceStateDisconnected;
		}
		break;
	case UsbfnMsgEndpointStatusChangedRx:
	case UsbfnMsgEndpointStatusChangedTx:
		if (payload.transfer.endpoint != 0) {
			*event = UsbDeviceEventTransferNotification;
			data->transfer.status = payload.transfer.status == UsbfnTransferComplete ? UsbDeviceTransferStatusCompleteOK :
			    UsbDeviceTransferStatusCancelled;
			data->transfer.endpoint_index = payload.transfer.endpoint | (payload.transfer.direction == UsbfnHostIn ? 0x80 : 0);
			data->transfer.bytes_completed = payload.transfer.bytes;
			data->transfer.data_buffer = payload.transfer.buffer;
		}
		break;
	default:
		break;
	}
	*size = sizeof(*data);
	return 0;
}

static efi_status EFIAPI
usbfn_allocate(uint64_t size, void **buffer)
{
	return USBFN->allocate_transfer_buffer(USBFN, size, buffer);
}

static efi_status EFIAPI
usbfn_free(void *buffer)
{
	return USBFN->free_transfer_buffer(USBFN, buffer);
}

/* (one configuration of one interface with two endpoints, as usb.c describes it: 9 bytes, 9 bytes, 7 each) */
static efi_status
usbfn_start(usb_device_descriptor_set *set)
{
	static const void *endpoints[2];
	static uint8_t device[18];
	static usbfn_interface_info interface, *interfaces[1] = { &interface };
	static usbfn_config_info configuration, *configurations[1] = { &configuration };
	static usbfn_device_info info;
	const uint8_t *c = set->descriptors[0];
	efi_status s = USBFN->start_controller(USBFN);

	if (EFI_ERROR(s) || (usbfn_answer == NULL &&
	    EFI_ERROR(s = USBFN->allocate_transfer_buffer(USBFN, 4096, (void **)&usbfn_answer)))) {
		return s;
	}
	usbfn_configuration = 0;        /* (it may have been started before: usb_lend.c) */
	usbfn_set = *set;
	/* USB 2.0, without a BOS to be asked for, and a release of its own: Windows remembers by it who has no descriptors
	 * of Microsoft's */
	memcpy(device, set->device_descriptor, sizeof(device));
	device[2] = 0x00;
	device[12] = 0x27;
	usbfn_set.device_descriptor = device;
	endpoints[0] = c + 18;
	endpoints[1] = c + 25;
	interface.interface = c + 9;
	interface.endpoints = endpoints;
	configuration.configuration = c;
	configuration.interfaces = interfaces;
	info.device = device;
	info.configurations = configurations;
	return USBFN->configure_enable_endpoints(USBFN, &info);
}

/* Off the bus, its transfers forgotten: until usbfn_start() the port is somebody else's. */
static int
usbfn_stop(void)
{
	return !EFI_ERROR(USBFN->stop_controller(USBFN));
}

static usb_device_protocol usbfn_device = {
	.send = usbfn_send,
	.handle_event = usbfn_handle_event,
	.allocate_transfer_buffer = usbfn_allocate,
	.free_transfer_buffer = usbfn_free,
	.start_ex = usbfn_start,
};

/* The firmware's, if it has one. */
static usb_device_protocol *
usbfn_find(void)
{
	static const efi_guid guid = EFI_USBFN_IO_GUID;

	return EFI_ERROR(BS->locate_protocol(&guid, NULL, (void **)&USBFN)) ? NULL : &usbfn_device;
}

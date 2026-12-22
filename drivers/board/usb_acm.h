/*
 * A USB serial port (CDC-ACM) as plain C: a setup packet goes in, what to answer comes out. The controller's driver
 * (dwc3.c) does the transfers; workbench/dwc3_driver_test.c plays the host.
 *
 * One configuration, class 02 at the device level: interface 0 the control interface with an interrupt endpoint (0x82)
 * nothing is ever sent on, interface 1 the data with bulk OUT 0x01 and bulk IN 0x81. Linux's cdc_acm (/dev/ttyACM0),
 * macOS's and Windows 10's own drivers (COMn) take it as it is. The identity is pid.codes' for tests (1209:0001): for
 * development, never to be shipped. From the USB 2.0 specification, chapter 9, and CDC 1.2 and PSTN 1.2.
 */
#ifndef _HAKIOS_USB_ACM_H_
#define _HAKIOS_USB_ACM_H_

#include <libkern/libkern.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ACM_EP0_MPS             64
#define ACM_EP_OUT              0x01
#define ACM_EP_IN               0x81
#define ACM_EP_NOTIFY           0x82

enum acm_action {
	ACM_STALL,              /* not answered */
	ACM_STATUS,             /* no data: the status stage */
	ACM_IN,                 /* send data (len bytes), then the status stage */
	ACM_OUT,                /* receive len bytes, for acm_out_done(), then the status stage */
};

/* what the controller has to do besides */
#define ACM_DO_ADDRESS          0x01u   /* value: the address, before the status stage */
#define ACM_DO_CONFIG           0x02u   /* value: 1, the endpoints up; 0, down */
#define ACM_DO_HALT             0x04u   /* ep: halted */
#define ACM_DO_CLEAR_HALT       0x08u   /* ep: no longer */

struct acm_reply {
	enum acm_action action;
	const uint8_t   *data;
	uint16_t        len;
	uint32_t        effects;
	uint8_t         value, ep;
};

struct acm {
	bool            high_speed;
	uint8_t         address, config;
	uint8_t         halted;                 /* bit 0: OUT, 1: IN, 2: the notifications' */
	uint8_t         lines;                  /* bit 0: DTR (a program has the port open), 1: RTS */
	uint8_t         out_request;            /* the request whose data is awaited */
	uint8_t         line_coding[7];         /* a value to give back: nothing depends on it */
	uint8_t         buf[128];
};

static inline uint8_t
acm_ep_bit(uint16_t ep)
{
	return ep == ACM_EP_OUT ? 1 : ep == ACM_EP_IN ? 2 : ep == ACM_EP_NOTIFY ? 4 : 0;
}

/* a bus reset: as just plugged in */
static inline void
acm_reset(struct acm *s)
{
	s->address = s->config = s->halted = s->lines = s->out_request = 0;
}

/* the configuration at a speed; TYPE 2, or 7 for "the other speed" */
static inline uint16_t
acm_config_descriptor(uint8_t *out, bool high_speed, uint8_t type)
{
	const uint8_t lo = high_speed ? 0x00 : 64, hi = high_speed ? 0x02 : 0;          /* packets of 512, or 64 */
	const uint8_t d[67] = {
		9, type, sizeof(d), 0, 2, 1, 0, 0xc0, 50,               /* 2 interfaces, self-powered, 100 mA */
		9, 4, 0, 0, 1, 0x02, 0x02, 0x00, 0,                     /* interface 0: ACM, no AT commands */
		5, 0x24, 0x00, 0x10, 0x01,                              /* CDC 1.10 */
		5, 0x24, 0x01, 0x00, 1,                                 /* no call management */
		4, 0x24, 0x02, 0x02,                                    /* line coding and state */
		5, 0x24, 0x06, 0, 1,                                    /* control interface 0, data interface 1 */
		7, 5, ACM_EP_NOTIFY, 3, 16, 0, (uint8_t)(high_speed ? 9 : 32),
		9, 4, 1, 0, 2, 0x0a, 0x00, 0x00, 0,                     /* interface 1: data */
		7, 5, ACM_EP_OUT, 2, lo, hi, 0,
		7, 5, ACM_EP_IN, 2, lo, hi, 0,
	};

	memcpy(out, d, sizeof(d));
	return sizeof(d);
}

static inline void
acm_in(struct acm_reply *r, const void *data, uint16_t len, uint16_t asked)
{
	r->data = data;
	r->len = len < asked ? len : asked;
	r->action = asked == 0 ? ACM_STATUS : ACM_IN;
}

static inline void
acm_descriptor(struct acm *s, uint8_t type, uint8_t index, uint16_t asked, struct acm_reply *r)
{
	static const uint8_t device[18] = { 18, 1, 0x00, 0x02, 0x02, 0, 0, ACM_EP0_MPS, 0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1 };
	static const uint8_t qualifier[10] = { 10, 6, 0x00, 0x02, 0x02, 0, 0, ACM_EP0_MPS, 1, 0 };
	static const uint8_t english[4] = { 4, 3, 0x09, 0x04 };
	static const char *const strings[] = { NULL, "HakiOS", "HakiOS kernel log and console", "0" };

	if (type == 1) {
		acm_in(r, device, sizeof(device), asked);
	} else if ((type == 2 || type == 7) && index == 0) {
		acm_in(r, s->buf, acm_config_descriptor(s->buf, type == 2 ? s->high_speed : !s->high_speed, type), asked);
	} else if (type == 3 && index == 0) {
		acm_in(r, english, sizeof(english), asked);
	} else if (type == 3 && index < sizeof(strings) / sizeof(strings[0])) {
		uint8_t n = 2;

		for (const char *c = strings[index]; *c != 0 && n + 2u <= sizeof(s->buf); c++, n += 2) {
			s->buf[n] = (uint8_t)*c;
			s->buf[n + 1] = 0;
		}
		s->buf[0] = n;
		s->buf[1] = 3;
		acm_in(r, s->buf, n, asked);
	} else if (type == 6) {
		acm_in(r, qualifier, sizeof(qualifier), asked);
	}
}

/* One setup packet. What r->data points at stays until the next. */
static inline void
acm_setup(struct acm *s, const uint8_t p[8], struct acm_reply *r)
{
	const uint8_t type = p[0], request = p[1], to = type & 0x1f;    /* to: 0 the device, 1 an interface, 2 an endpoint */
	const uint16_t value = (uint16_t)(p[2] | p[3] << 8), index = (uint16_t)(p[4] | p[5] << 8), len = (uint16_t)(p[6] | p[7] << 8);
	const uint8_t bit = acm_ep_bit(index);
	const bool in = (type & 0x80) != 0;
	static const uint8_t zeros[2];

	memset(r, 0, sizeof(*r));
	s->out_request = 0;
	switch ((type & 0x60) << 3 | request) {
	case 0x000:                                     /* GET_STATUS */
		if (!in || (to == 2 && (index & 0x7f) != 0 && bit == 0) || to > 2) {
			break;
		}
		s->buf[0] = to == 0 ? 1 : to == 2 && (s->halted & bit) ? 1 : 0;         /* self-powered; halted */
		s->buf[1] = 0;
		acm_in(r, s->buf, 2, len);
		break;
	case 0x001:                                     /* CLEAR_FEATURE, */
	case 0x003:                                     /* SET_FEATURE: an endpoint's halt; remote wake-up is taken, not done */
		if (in || len != 0 || !((to == 0 && value == 1) || (to == 2 && value == 0))) {
			break;
		}
		if (to == 2 && (index & 0x7f) != 0) {
			if (bit == 0 || s->config == 0) {
				break;
			}
			s->halted = request == 1 ? s->halted & ~bit : s->halted | bit;
			r->effects = request == 1 ? ACM_DO_CLEAR_HALT : ACM_DO_HALT;
			r->ep = (uint8_t)index;
		}
		r->action = ACM_STATUS;
		break;
	case 0x005:                                     /* SET_ADDRESS */
		if (in || to != 0 || value > 127 || s->config != 0) {
			break;
		}
		s->address = r->value = (uint8_t)value;
		r->effects = ACM_DO_ADDRESS;
		r->action = ACM_STATUS;
		break;
	case 0x006:                                     /* GET_DESCRIPTOR */
		if (in && to == 0) {
			acm_descriptor(s, (uint8_t)(value >> 8), (uint8_t)value, len, r);
		}
		break;
	case 0x008:                                     /* GET_CONFIGURATION */
		if (in) {
			acm_in(r, &s->config, 1, len);
		}
		break;
	case 0x009:                                     /* SET_CONFIGURATION */
		if (in || to != 0 || value > 1 || s->address == 0) {
			break;
		}
		s->config = r->value = (uint8_t)value;
		s->halted = 0;
		r->effects = ACM_DO_CONFIG;
		r->action = ACM_STATUS;
		break;
	case 0x00a:                                     /* GET_INTERFACE: its only setting */
		if (in && s->config != 0 && index < 2) {
			acm_in(r, zeros, 1, len);
		}
		break;
	case 0x00b:                                     /* SET_INTERFACE */
		if (!in && s->config != 0 && index < 2 && value == 0) {
			r->action = ACM_STATUS;
		}
		break;
	case 0x120:                                     /* SET_LINE_CODING */
		if (!in && index == 0 && len == sizeof(s->line_coding)) {
			s->out_request = request;
			r->len = len;
			r->action = ACM_OUT;
		}
		break;
	case 0x121:                                     /* GET_LINE_CODING */
		if (in && index == 0) {
			acm_in(r, s->line_coding, sizeof(s->line_coding), len);
		}
		break;
	case 0x122:                                     /* SET_CONTROL_LINE_STATE */
	case 0x123:                                     /* SEND_BREAK */
		if (!in && index == 0 && len == 0) {
			s->lines = request == 0x22 ? value & 3 : s->lines;
			r->action = ACM_STATUS;
		}
		break;
	}
}

/* the data of the request answered ACM_OUT; false: not what it should be */
static inline bool
acm_out_done(struct acm *s, const uint8_t *data, uint32_t len)
{
	bool good = s->out_request == 0x20 && len == sizeof(s->line_coding);

	if (good) {
		memcpy(s->line_coding, data, len);
	}
	s->out_request = 0;
	return good;
}

#endif /* _HAKIOS_USB_ACM_H_ */

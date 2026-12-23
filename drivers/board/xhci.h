/*
 * A USB host controller of the xHCI kind with one device straight on its port (xhci.c): what headphones need, and no more.
 * One thread uses it, and polls: no interrupt is taken.
 */
#ifndef _HAKIOS_XHCI_H_
#define _HAKIOS_XHCI_H_

#include <mach/mach_types.h>
#include <stdbool.h>
#include <stdint.h>

#define XHCI_MEMORY             0x48000u        /* what the controller reads and writes: in one piece, not cached, 4 KB aligned */
#define XHCI_PACKET_MOST        512u            /* bytes of sound in one packet */
#define XHCI_PACKETS_MOST       240u            /* on their way at once */

enum xhci_speed { XHCI_NOTHING = 0, XHCI_FULL = 1, XHCI_LOW = 2, XHCI_HIGH = 3 };

/* The controller at REGS out of its reset and running. 0, or an errno. */
int xhci_start(vm_offset_t regs, volatile uint8_t *memory, uint64_t physical);
/* It stands still and touches no memory from here on. May be called with interrupts off, and when it was never started. */
void xhci_stop(void);

/* Is something in the port? */
bool xhci_connected(void);
/* The port reset, the device given an address. Its speed; XHCI_NOTHING: that did not work. */
enum xhci_speed xhci_attach(void);

/* A request on endpoint 0, DATA to the device or from it as TYPE's top bit says. Bytes moved, or a negative errno. */
int xhci_request(uint8_t type, uint8_t request, uint16_t value, uint16_t index, void *data, uint16_t length);

/* The endpoint for the samples, and the one that says how fast they are played (address 0: none). 0, or an errno. */
int xhci_open(uint8_t out, uint8_t out_interval, uint16_t out_packet, uint8_t back, uint8_t back_interval, uint16_t back_packet);

/* What has happened since the last look is taken in. */
void xhci_poll(void);
/* Packets of sound on their way. */
uint32_t xhci_sound_ahead(void);
/* Where the next packet's bytes go; then it is given, LENGTH bytes long; then, after the last of several, the controller is told. */
volatile uint8_t *xhci_sound_next(void);
void xhci_sound_give(uint32_t length);
void xhci_sound_go(void);
/* The latest word of the other endpoint, up to 4 bytes: how many, 0 if there is none since the last time. */
uint32_t xhci_back(uint8_t *said);

/* what went wrong since the start: packets that were not sent in time or not well, and times it had none to send */
struct xhci_troubles { uint32_t missed, failed, dry; };
struct xhci_troubles xhci_troubles(void);

#endif /* _HAKIOS_XHCI_H_ */

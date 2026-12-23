/*
 * The USB-C port of an Exynos 990 Galaxy as its MAX77705 has it (board/max77705.c), for who drives what is plugged into it.
 */
#ifndef _HAKIOS_USB_PORT_H_
#define _HAKIOS_USB_PORT_H_

#include <stdbool.h>

/* what the CC pins say is in the port */
enum hakios_port {
	HAKIOS_PORT_EMPTY = 0,
	HAKIOS_PORT_COMPUTER = 1,       /* a computer or a charger: it gives the 5 V */
	HAKIOS_PORT_DEVICE = 2,         /* headphones and the like: they are given it */
	HAKIOS_PORT_ANALOG = 3,         /* an adapter without electronics, which this phone has no wires for */
	HAKIOS_PORT_PERHAPS = 4,        /* a pin is held, and the chip does not say by whom: worth a try with 5 V */
};

int hakios_max77705_port(void);         /* enum hakios_port; -1: the chip does not answer */
bool hakios_max77705_power(bool on);    /* 5 V to the port, or not */
bool hakios_max77705_lines(void);       /* its D+ and D- to the processor */
bool hakios_max77705_look(void);        /* devices are looked for too, not only computers and chargers */
void hakios_max77705_left(void);        /* something has been pulled out */
void hakios_max77705_say(void);         /* what the chip said of the port at the last look, into the log if it is new */

#endif /* _HAKIOS_USB_PORT_H_ */

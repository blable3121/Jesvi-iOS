/*
 * An Exynos SPI master (the SPI of a USI block, "samsung,exynos-spi"), polled, the chip select by hand: for a driver
 * whose messages are short and whose thread may wait for them. The driver describes its bus in a struct exynos_spi,
 * then spi_map(), spi_on(), and for each message spi_select(), spi_transfer() (as many as it is made of), spi_select().
 *
 * S-Boot leaves such a block off and in reset. spi_on() forces its clocks' gates open and its clock request on, sets the
 * divider (the wire runs at a quarter of what comes out of it), makes the USI an SPI, takes it out of reset and sets the
 * controller: master, bytes, no DMA, no interrupts. Nothing of the block is touched before that.
 *
 * A transfer goes half a FIFO at a time: channels off and reset, which empties both FIFOs; the bytes in; channels on. The
 * wire's clock runs only while there is something to send, and every byte sent brings one back, so a thread that is
 * taken off its processor in the middle loses nothing.
 *
 * The registers are those of Samsung's GPL spi-s3c64xx.c and usi_v2.c (facts, no code); after the iOS 16 port's
 * redwood_exynos_spi.c (blable3121/Jesvi-iOS), which ran a Galaxy S20's sensor hub with them.
 *
 * The file that includes this one has rd() and wr() (board/mmio.h) and hakios_say().
 */
#ifndef HAKIOS_EXYNOS_SPI_H
#define HAKIOS_EXYNOS_SPI_H

#include "kernel.h"
#include "time.h"

struct exynos_spi {
	const char *name;
	uint32_t at;                    /* the controller */
	uint32_t mode_at;               /* the USI's mode word, in its block's system registers */
	uint32_t clocks_at;             /* the block's clock controller, and in it: */
	uint32_t gates[3];              /*   the gates, bit 20 by hand, bit 21 open */
	uint32_t request;               /*   the clock request */
	uint32_t divider, source;       /*   the divider, and what feeds it (bit 4: 400 MHz, else the 26 MHz crystal) */
	uint32_t ratio;                 /* the divider's, less one */
	uint32_t fifo;                  /* bytes (samsung,spi-fifosize) */
	bool idle_high, second_edge;    /* spi-cpol, spi-cpha */
	/* the bus's own */
	vm_offset_t regs, mode, clocks;
	uint32_t errors;
};

#define SPI_CONFIG              0x00
#define SPI_SEND                (1u << 0)
#define SPI_RECEIVE             (1u << 1)
#define SPI_SECOND_EDGE         (1u << 2)
#define SPI_IDLE_HIGH           (1u << 3)
#define SPI_RESET               (1u << 5)
#define SPI_MODE                0x08
#define SPI_TRAILING            (0x3ffu << 19)
#define SPI_SELECT              0x0c            /* 1: not selected */
#define SPI_INTERRUPTS          0x10
#define SPI_STATUS              0x14
#define SPI_TX                  0x18
#define SPI_RX                  0x1c
#define SPI_PACKET              0x20
#define SPI_PENDING             0x24
#define SPI_PENDING_ALL         0x1eu
#define SPI_SWAP                0x28
#define SPI_FEEDBACK            0x2c
#define SPI_USI                 0xc4            /* 1: in reset */
#define SPI_GATE_BY_HAND        (1u << 20)
#define SPI_GATE_OPEN           (1u << 21)
#define SPI_DIVIDER_BUSY        (1u << 16)
#define SPI_USI_IS_SPI          2u
#define SPI_LOAD_US             10000u          /* at most, for half a FIFO */

static inline bool
spi_map(struct exynos_spi *s)
{
	const uint32_t page = s->mode_at & ~0xfffu;

	s->regs = ml_io_map(s->at, 0x1000);
	s->clocks = ml_io_map(s->clocks_at, 0x4000);
	s->mode = ml_io_map(page, 0x1000);
	if (s->regs == 0 || s->clocks == 0 || s->mode == 0) {
		return false;
	}
	s->mode += s->mode_at - page;
	return true;
}

static inline uint32_t spi_sent(const struct exynos_spi *s, uint32_t status) { return status >> 6 & (2 * s->fifo - 1); }
static inline uint32_t spi_received(const struct exynos_spi *s, uint32_t status) { return status >> 15 & (2 * s->fifo - 1); }

static inline void
spi_empty(struct exynos_spi *s)
{
	const uint32_t config = rd(s->regs + SPI_CONFIG) & ~(SPI_SEND | SPI_RECEIVE);

	wr(s->regs + SPI_PACKET, 0);
	wr(s->regs + SPI_CONFIG, config);
	wr(s->regs + SPI_CONFIG, config | SPI_RESET);
	for (unsigned looks = 0; looks < 1000 && spi_sent(s, rd(s->regs + SPI_STATUS)) != 0; looks++) {
		spin_us(1);
	}
	for (unsigned looks = 0; looks < 1000 && spi_received(s, rd(s->regs + SPI_STATUS)) != 0; looks++) {
		(void)rd(s->regs + SPI_RX);
	}
	wr(s->regs + SPI_CONFIG, config);
	wr(s->regs + SPI_PENDING, SPI_PENDING_ALL);
	wr(s->regs + SPI_PENDING, 0);
}

/* the wire's speed, in kHz */
static inline uint32_t
spi_khz(const struct exynos_spi *s)
{
	return (rd(s->clocks + s->source) & 1u << 4 ? 400000u : 26000u) / ((rd(s->clocks + s->divider) & 0xf) + 1) / 4;
}

static inline void
spi_on(struct exynos_spi *s)
{
	for (unsigned i = 0; i < sizeof(s->gates) / sizeof(s->gates[0]); i++) {
		wr(s->clocks + s->gates[i], rd(s->clocks + s->gates[i]) | SPI_GATE_BY_HAND | SPI_GATE_OPEN);
	}
	wr(s->clocks + s->request, rd(s->clocks + s->request) | 3);
	wr(s->clocks + s->divider, (rd(s->clocks + s->divider) & ~0xfu) | s->ratio);
	for (unsigned us = 0; us < 1000 && (rd(s->clocks + s->divider) & SPI_DIVIDER_BUSY) != 0; us++) {
		spin_us(1);
	}
	wr(s->mode, SPI_USI_IS_SPI);
	(void)rd(s->mode);                      /* (it has got there before the controller itself is written to) */
	wr(s->regs + SPI_USI, 0);
	wr(s->regs + SPI_SELECT, 1);
	wr(s->regs + SPI_INTERRUPTS, 0);
	wr(s->regs + SPI_PACKET, 0);
	wr(s->regs + SPI_SWAP, 0);
	wr(s->regs + SPI_CONFIG, (s->idle_high ? SPI_IDLE_HIGH : 0) | (s->second_edge ? SPI_SECOND_EDGE : 0));
	wr(s->regs + SPI_MODE, SPI_TRAILING);
	wr(s->regs + SPI_FEEDBACK, 0);
	spi_empty(s);
}

static inline void
spi_select(struct exynos_spi *s, bool on)
{
	wr(s->regs + SPI_SELECT, on ? 0 : 1);
}

/* LENGTH bytes out of OUT and as many into IN; false: the controller did not finish in time. */
static inline bool
spi_transfer(struct exynos_spi *s, const uint8_t *out, uint8_t *in, uint32_t length)
{
	for (uint32_t done = 0, n; done < length; done += n) {
		uint32_t got = 0;
		uint64_t start;

		n = MIN(length - done, s->fifo / 2);
		spi_empty(s);
		for (uint32_t i = 0; i < n; i++) {
			wr(s->regs + SPI_TX, out[done + i]);
		}
		wr(s->regs + SPI_CONFIG, rd(s->regs + SPI_CONFIG) | SPI_SEND | SPI_RECEIVE);
		start = now_us();
		while (got < n) {
			const uint64_t now = now_us();
			const uint32_t status = rd(s->regs + SPI_STATUS);

			for (uint32_t there = spi_received(s, status); there != 0 && got < n; there--) {
				in[done + got++] = (uint8_t)rd(s->regs + SPI_RX);
			}
			if (got < n && now - start > SPI_LOAD_US) {
				if (s->errors++ < 3) {
					hakios_say("%s: a transfer of %u bytes stopped after %u: status %x\n", s->name, length, done + got, status);
				}
				spi_empty(s);
				return false;
			}
		}
		wr(s->regs + SPI_CONFIG, rd(s->regs + SPI_CONFIG) & ~(SPI_SEND | SPI_RECEIVE));
	}
	return true;
}

#endif /* HAKIOS_EXYNOS_SPI_H */

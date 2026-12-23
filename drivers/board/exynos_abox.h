/*
 * The Exynos 990's sound block, "ABOX": DMAs that fetch samples from memory or put them there, a matrix that mixes and
 * converts them, and serial buses to the chips outside ("UAIF"). Samsung has it run by a processor inside it with a
 * firmware of its own; the two drivers here set up the one path each needs by hand and leave that processor off:
 * board/exynos_sound.c the speakers', which also gives the block its power and clocks, and board/exynos_mic.c the
 * microphone's. The registers are Samsung's abox_soc_3.h's and cmucal-sfr.c's (facts, no code); that it can be done
 * without the firmware, and the matrix' words, the iOS 16 port of these phones found out (NOTICE.md).
 */
#ifndef HAKIOS_EXYNOS_ABOX_H
#define HAKIOS_EXYNOS_ABOX_H

#include "mmio.h"
#include "time.h"

/* the block's registers and its clock controller's, once it is under power with its clocks on; false until then */
bool hakios_exynos_abox(vm_offset_t *registers, vm_offset_t *clocks);
/* memory below 4 GB for its DMAs (they have 32 bits of address), not cached: SIZE bytes at AT of what the loader kept; 0: none */
vm_offset_t hakios_exynos_abox_memory(uint32_t at, uint32_t size, uint32_t *physical);
#define ABOX_MEMORY_SPEAKERS    0x00000u        /* (64 KB each) */
#define ABOX_MEMORY_MICROPHONE  0x10000u
/* a pin of gpp4 driven: the speakers' amplifiers are talked to over two others of that bank, and it takes turns with that */
void hakios_exynos_gpp4(unsigned pin, bool high);

void hakios_exynos_sound_init(void);
void hakios_exynos_sound_quiesce(void);
void hakios_exynos_mic_init(void);
void hakios_exynos_mic_quiesce(void);

#define ABOX_KEEPS_CLOCK        0x0038u         /* a bit for each of its clocks, which it then does not let go of */
#define ABOX_KEEPS_BUS_CLOCK(n) (1u << (2 + (n)))
#define ABOX_BUSES_FROM         0x0040u         /* what each serial bus plays, four bits each: 1, the mixer */
#define ABOX_DMAS_FROM          0x0044u         /* what each DMA towards memory gets, five bits each from bit 0 on */
#define ABOX_BUS(n)             (0x0500u + 0x10 * (n))
#define BUS_CONTROL             0x0u            /* out (0), in (1), it makes the clock (2) */
#define BUS_OUT                 (1u << 0)
#define BUS_IN                  (1u << 1)
#define BUS_MAKES_CLOCK         (1u << 2)
#define BUS_FORMAT              0x4u
#define ABOX_DMA_OUT(n)         (0x1000u + 0x100 * (n))
#define ABOX_DMA_IN(n)          (0x3000u + 0x100 * (n))
#define DMA_CONTROL             0x00u           /* on (0), the samples' format (12-8), its bursts (22-19) */
#define DMA_ON                  (1u << 0)
#define DMA_BEGIN               0x08u
#define DMA_END                 0x0cu
#define DMA_PIECE               0x10u           /* what its place is counted in */
#define DMA_FROM                0x14u
#define DMA_VOLUME              0x18u
#define DMA_VOLUME_STEP         0x1cu
#define DMA_BITS                0x24u
#define DMA_STATE               0x30u           /* at work (31), which piece (27-20), bytes into it (19-0) */
#define DMA_AT_WORK             (1u << 31)

/*
 * Into the memory shared with it, a word at a time: it is mapped as a device's is, where bzero()'s "dc zva" and a copy that is
 * not aligned are faults.
 */
static inline void
abox_memory_write(vm_offset_t to, const uint32_t *from, uint32_t bytes)
{
	for (uint32_t i = 0; i < bytes / 4; i++) {
		((volatile uint32_t *)to)[i] = from != NULL ? from[i] : 0;
	}
}

static inline uint32_t
abox_dma_at(vm_offset_t dma, uint32_t piece, uint32_t size)
{
	const uint32_t state = rd(dma + DMA_STATE);

	return ((state >> 20 & 0xff) * piece + (state & 0xfffff)) % size;
}

/* a clock controller's switches: a clock's gate opened by hand, a unit's request for its clock made for it; a divider or a choice set */
#define GATE_BY_HAND            (1u << 20)
#define GATE_OPEN               (1u << 21)
#define GATE_BY_ITSELF          (1u << 28)
#define REQUEST_ITS_OWN         (1u << 0)
#define REQUEST_MADE            (1u << 1)
#define CLOCK_CHANGES           (1u << 16)

static inline void
clock_gate(vm_offset_t gate)
{
	const uint32_t was = rd(gate);

	wr(gate, (was & GATE_BY_HAND) ? was | GATE_OPEN : was & ~GATE_BY_ITSELF);
}

static inline void
clock_request(vm_offset_t request)
{
	wr(request, (rd(request) & ~REQUEST_ITS_OWN) | REQUEST_MADE);
}

static inline void
clock_set(vm_offset_t at, uint32_t mask, uint32_t value)
{
	wr(at, (rd(at) & ~mask) | value);
	for (unsigned waited = 0; (rd(at) & CLOCK_CHANGES) != 0 && waited < 1000; waited += 10) {
		spin_us(10);
	}
}

#endif /* HAKIOS_EXYNOS_ABOX_H */

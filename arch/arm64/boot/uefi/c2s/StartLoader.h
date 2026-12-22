#ifndef _HAKIOS_START_LOADER_H_
#define _HAKIOS_START_LOADER_H_

//
// Where the boot shim puts the payload: c2sPkg's memory map keeps it, and the loader is built for it
// (LOADER_CFLAGS, arch/arm64/boot/src/conventions.h).
//
#define PAYLOAD_BASE     0xC4000000ULL
#define PAYLOAD_MAX_SIZE 0x04000000ULL

VOID
StartLoader (VOID);

#endif

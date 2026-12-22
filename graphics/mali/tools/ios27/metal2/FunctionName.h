// SPDX-License-Identifier: MIT
// tools/ios27/metal2/FunctionName.h: a library function's whole name, for -[MTLLibrary functionNames]
// (NativeBridgeMetalFrontend.mm). Plain C; host test tests/function-name-test.sh.
//
// A name read into a fixed 256-byte buffer lost its end, and the application that asks for the function by the name it was
// given gets nil. Core Image fuses a filter chain into one kernel whose name lists the chain: 365 bytes for an HDR photo.
// Found by UniXNU's NativeMetal (80ef94b), whose Metal cut the name in the same way.
#ifndef SWEET_FUNCTION_NAME_H
#define SWEET_FUNCTION_NAME_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

struct NmbLibrary;
// nmb_library_function_name: copies at most size - 1 bytes and a NUL (nothing for a null out), returns the full length.
typedef size_t (*SweetNameReader)(const struct NmbLibrary *library, uint32_t index, char *out, size_t size);

// The name, NUL-terminated, for the caller to free; NULL without memory.
static inline char *
sweetFunctionName(SweetNameReader read, const struct NmbLibrary *library, uint32_t index)
{
	const size_t length = read(library, index, NULL, 0);
	char *name = (char *)malloc(length + 1);
	if (name) {
		name[0] = 0;   // a reader that fails writes nothing
		read(library, index, name, length + 1);
	}
	return name;
}

#endif

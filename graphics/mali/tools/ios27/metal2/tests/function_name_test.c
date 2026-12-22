// SPDX-License-Identifier: MIT
// tools/ios27/metal2/tests/function_name_test.c: FunctionName.h against a reader with nmb_library_function_name's contract
// (mali-metal's mmd_library_function_name, the bridge's copy_out), run by function-name-test.sh.
#include "FunctionName.h"

#include <stdio.h>
#include <string.h>

struct NmbLibrary {
	size_t length[8];
	uint32_t count;
};

static char
letter(size_t i)
{
	return (char)('a' + i % 26);
}

static size_t
reader(const struct NmbLibrary *library, uint32_t index, char *out, size_t size)
{
	if (index >= library->count) {
		return 0;
	}
	const size_t length = library->length[index];
	if (out && size) {
		const size_t n = length < size - 1 ? length : size - 1;
		for (size_t i = 0; i < n; i++) {
			out[i] = letter(i);
		}
		out[n] = 0;
	}
	return length;
}

int
main(void)
{
	// below, at and above the old buffer, Core Image's 365, and the longest a metallib's 16-bit field can say
	const struct NmbLibrary library = {{0, 9, 255, 256, 257, 365, 65535}, 7};
	for (uint32_t i = 0; i <= library.count; i++) {
		const size_t want = i < library.count ? library.length[i] : 0;
		char *name = sweetFunctionName(reader, &library, i);
		if (!name || strlen(name) != want) {
			printf("name %u: %zu bytes, want %zu\n", i, name ? strlen(name) : 0, want);
			return 1;
		}
		for (size_t j = 0; j < want; j++) {
			if (name[j] != letter(j)) {
				printf("name %u differs at byte %zu\n", i, j);
				return 1;
			}
		}
		free(name);
	}
	return 0;
}

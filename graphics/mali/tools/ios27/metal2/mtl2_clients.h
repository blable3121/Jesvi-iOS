/* SPDX-License-Identifier: MIT */
/*
 * The syntax of /var/local/mtl2-clients (which processes HotMetal2 gives a Metal device) and /var/local/mtl2-native
 * (which of those get mali-metal): one parser, plain C. HotMetal2.mm's listed() includes it;
 * tools/ios27/metal/gen-native-dispatch.py copies it into the NativeMetalDispatch.c it writes (nmd_listed());
 * tools/ios27/metal2/tests/mtl2_clients_test.c checks it on a host.
 *
 * Words, separated by spaces, tabs, commas or new lines; from '#' to the end of a line is a comment.
 *   PATTERN    a process whose name matches gets one
 *   -PATTERN   a process whose name matches never does (wins over every PATTERN, in any order)
 * PATTERN is a shell pattern (fnmatch(3), no flags): "*" is every process, "*Poster*" every poster extension
 * (AegirPoster, CollectionsPoster, MercuryPosterExtension, ...) and PosterBoard. A word without * ? or [ is a name,
 * compared exactly, as the lists were read before patterns (names, "*", "-NAME"): every old list means the same.
 * The name is the process's (getprogname()). Only the first MTL2_CLIENTS_MAX bytes of a file are read.
 */
#ifndef MTL2_CLIENTS_H
#define MTL2_CLIENTS_H

#include <fnmatch.h>
#include <stdio.h>
#include <string.h>

#define MTL2_CLIENTS_MAX 4096

/* whether `name` is listed in `text` (changed: comments blanked, words cut by strtok_r) */
static inline int
mtl2_clients_match(char *text, const char *name)
{
	for (char *p = text; *p; p++) {
		if (*p == '#') {
			while (*p && *p != '\n')
				*p++ = ' ';
			if (!*p)
				break;
		}
	}
	char *save = NULL;
	int yes = 0;
	for (char *w = strtok_r(text, " ,\t\r\n", &save); w; w = strtok_r(NULL, " ,\t\r\n", &save)) {
		if (w[0] == '-') {
			if (w[1] && fnmatch(w + 1, name, 0) == 0)
				return 0;
		} else if (fnmatch(w, name, 0) == 0) {
			yes = 1;
		}
	}
	return yes;
}

/* whether `name` is listed in the file `path` (0 when it is absent or unreadable) */
static inline int
mtl2_clients_listed(const char *path, const char *name)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return 0;
	char text[MTL2_CLIENTS_MAX + 1];
	size_t n = fread(text, 1, MTL2_CLIENTS_MAX, f);
	fclose(f);
	text[n] = 0;
	return mtl2_clients_match(text, name);
}

#endif /* MTL2_CLIENTS_H */

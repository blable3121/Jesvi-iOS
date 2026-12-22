/* SPDX-License-Identifier: MIT */
/*
 * Host test of tools/ios27/metal2/mtl2_clients.h, the syntax of /var/local/mtl2-clients and /var/local/mtl2-native:
 * every list in the old syntax (names, "*", "-NAME") means what it meant (against a copy of the old parser, over
 * random lists), shell patterns, exclusions in any order, comments, separators, a missing or oversized file.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../mtl2_clients.h"

static int failures;

#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
	printf("\n"); } } while (0)

/* the parser HotMetal2.mm and gen-native-dispatch.py had before patterns */
static int
old_listed(const char *list, const char *prog)
{
	char text[2048] = { 0 };
	strncpy(text, list, sizeof(text) - 1);
	char *save = NULL;
	int yes = 0;
	for (char *name = strtok_r(text, " ,\t\r\n", &save); name; name = strtok_r(NULL, " ,\t\r\n", &save)) {
		if (name[0] == '-' && !strcmp(name + 1, prog))
			return 0;
		if (!strcmp(name, "*") || !strcmp(name, prog))
			yes = 1;
	}
	return yes;
}

static int
match(const char *list, const char *name)
{
	char text[MTL2_CLIENTS_MAX + 1];
	snprintf(text, sizeof(text), "%s", list);
	return mtl2_clients_match(text, name);
}

static const char *const procs[] = {
	"backboardd", "SpringBoard", "PosterBoard", "SBRendererService", "AegirPoster", "CollectionsPoster",
	"MercuryPosterExtension", "NullPoster", "PhotosPosterProvider", "WeatherPoster", "Preferences", "MobileSafari",
	"com.apple.WebKit.GPU", "mediaserverd", "x",
};
#define NPROCS (sizeof(procs) / sizeof(procs[0]))

int
main(void)
{
	/* the old syntax, by example */
	CHECK(match("backboardd", "backboardd") && !match("backboardd", "SpringBoard"), "a name");
	CHECK(match("backboardd SBRendererService", "SBRendererService"), "two names");
	CHECK(match("backboardd,PosterBoard\tSBRendererService\r\nx", "x") && match("a,PosterBoard", "PosterBoard"),
	    "separators");
	CHECK(match("*", "anything") && !match("* -backboardd", "backboardd") && !match("-backboardd *", "backboardd") &&
	    match("* -backboardd", "SpringBoard"), "*, -NAME in either order");
	CHECK(!match("", "backboardd") && !match(" \n\t,", "backboardd"), "an empty list");
	CHECK(!match("-", "backboardd") && match("- backboardd x", "x"), "a lone '-' is ignored");
	CHECK(!match("backboard", "backboardd") && !match("backboarddd", "backboardd"), "a name is compared exactly");

	/* random lists of the old syntax (no pattern characters but "*"): the same answer as before */
	srand(1212);
	for (int t = 0; t < 20000; t++) {
		char list[600] = { 0 };
		int words = rand() % 8;
		for (int w = 0; w < words; w++) {
			int r = rand() % 10;
			const char *sep = (const char *[]){ " ", ",", "\t", "\n", "\r\n", ", " }[rand() % 6];
			if (r == 0)
				strcat(list, "*");
			else if (r < 3)
				strcat(list, "-"), strcat(list, procs[rand() % NPROCS]);
			else
				strcat(list, procs[rand() % NPROCS]);
			strcat(list, sep);
		}
		for (size_t i = 0; i < NPROCS; i++) {
			int want = old_listed(list, procs[i]), got = match(list, procs[i]);
			if (want != got) {
				CHECK(0, "list \"%s\", %s: %d, the old parser %d", list, procs[i], got, want);
				t = 20000;
				break;
			}
		}
	}

	/* patterns */
	const char *posters = "*Poster*";
	for (size_t i = 0; i < NPROCS; i++) {
		int want = strstr(procs[i], "Poster") != NULL;
		CHECK(match(posters, procs[i]) == want, "*Poster* and %s: %d", procs[i], !want);
	}
	CHECK(!match("*Poster* -NullPoster", "NullPoster") && match("*Poster* -NullPoster", "AegirPoster"),
	    "a pattern minus a name");
	CHECK(!match("-*Poster* *", "PosterBoard") && match("-*Poster* *", "backboardd"), "everything but a pattern");
	CHECK(match("*PosterExtension", "MercuryPosterExtension") && !match("*PosterExtension", "PosterBoard"), "a suffix");
	CHECK(match("[A-Z]*Poster", "AegirPoster") && !match("[a-z]*Poster", "AegirPoster"), "a bracket expression");
	CHECK(match("backboard?", "backboardd") && !match("backboard?", "backboarddd"), "?");
	CHECK(match("com.apple.WebKit.*", "com.apple.WebKit.GPU"), "dots are plain");

	/* comments */
	const char *doc = "# the wallpaper path (each client wires ~57 MiB)\n"
	                  "backboardd SBRendererService   # snapshots\n"
	                  "PosterBoard *Poster*#every poster extension\n"
	                  "-NullPoster # never\n"
	                  "#SpringBoard";
	CHECK(match(doc, "backboardd") && match(doc, "SBRendererService") && match(doc, "PosterBoard") &&
	    match(doc, "WeatherPoster") && !match(doc, "NullPoster") && !match(doc, "SpringBoard") &&
	    !match(doc, "snapshots") && !match(doc, "never") && !match(doc, "the"), "comments");
	CHECK(!match("#*", "backboardd") && !match("# *\n", "backboardd") && match("#\n*", "backboardd"),
	    "a commented-out '*'");
	CHECK(match("x#y", "x") && !match("x#y", "y"), "'#' inside a word starts a comment");

	/* the file */
	char path[] = "/tmp/mtl2-clients-test.XXXXXX";
	int fd = mkstemp(path);
	CHECK(fd >= 0, "mkstemp");
	FILE *f = fdopen(fd, "w");
	fputs(doc, f);
	fclose(f);
	CHECK(mtl2_clients_listed(path, "PosterBoard") && !mtl2_clients_listed(path, "NullPoster"), "read from a file");
	f = fopen(path, "w");
	for (int i = 0; i < MTL2_CLIENTS_MAX - 6; i++)
		fputc(' ', f);
	fputs("early latecomer", f);   /* "early" ends at byte MTL2_CLIENTS_MAX - 1; "latecomer" is past the end */
	fclose(f);
	CHECK(mtl2_clients_listed(path, "early") && !mtl2_clients_listed(path, "latecomer"),
	    "only the first %d bytes are read", MTL2_CLIENTS_MAX);
	unlink(path);
	CHECK(!mtl2_clients_listed(path, "backboardd"), "no file: nobody");

	if (failures) {
		printf("mtl2_clients_test: %d FAILED\n", failures);
		return 1;
	}
	printf("mtl2_clients_test: all passed\n");
	return 0;
}

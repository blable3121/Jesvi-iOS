/* A program's signature made to fit the program again (resign.c). */
#ifndef HAKIOS_RESIGN_H
#define HAKIOS_RESIGN_H

/* The Mach-O at PATH: how many hashes of pages were wrong and are right now; 0: none was, or it is no signed Mach-O;
 * -1: it could not be read or written (errno). */
long resign_file(const char *path);

/* Every Mach-O below the directory PATH; -1 if one of them failed (errno: the last one's). */
long resign_tree(const char *path);

#endif

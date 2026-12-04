/*
 * trollstore_once: TrollStore on a fresh data volume (A, 2026-11-20).
 *
 * The image carries the official TrollStore release (opa334, MIT; /System/Library/Redwood/TrollStore/TrollStore.tar,
 * userland/build.sh). Once per data volume (marker /var/root/.trollstore-v1) this extracts it to
 * /var/root/trollstore-bootstrap and runs TrollStore's own `trollstorehelper install-trollstore`, as it was installed
 * by hand on 2026-11-11 (tools/SIDELOADING.md): the helper registers TrollStore as a system app with a data container.
 * A user who deleted TrollStore keeps it deleted (the marker stays). Boot job: com.redwood.trollstore.
 */
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define TAR "/System/Library/Redwood/TrollStore/TrollStore.tar"
#define DIR_ "/var/root/trollstore-bootstrap"
#define MARKER "/var/root/.trollstore-v1"

static int
run(char *const argv[])
{
	pid_t pid;
	int st = 0;

	if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) != 0) return -1;
	if (waitpid(pid, &st, 0) < 0) return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/*
 * c2s (2026-12-04): a data volume without the package prefix has no tar at all (/var/jb empty, iOS has none), so
 * the release is unpacked here when there is no tar: ustar/GNU/pax, directories, files and symbolic links, modes
 * kept; names with ".." or a leading "/" refused.
 */
static unsigned long long
oct(const char *p, size_t n)
{
	unsigned long long v = 0;

	for (size_t i = 0; i < n && p[i] >= '0' && p[i] <= '7'; i++) {
		v = v * 8 + (unsigned)(p[i] - '0');
	}
	return v;
}

static int
mkparents(char *path)
{
	for (char *q = strchr(path + 1, '/'); q != NULL; q = strchr(q + 1, '/')) {
		*q = 0;
		mkdir(path, 0755);
		*q = '/';
	}
	return 0;
}

static int
untar_builtin(const char *tarpath, const char *dest)
{
	FILE *f = fopen(tarpath, "rb");
	unsigned char h[512];
	char longname[1024] = "", name[1200], path[1400];
	int files = 0;

	if (f == NULL) return -1;
	while (fread(h, 1, 512, f) == 512) {
		unsigned long long size, mode;
		char type;

		if (h[0] == 0) break;                           /* the two zero blocks at the end */
		size = oct((char *)h + 124, 12);
		mode = oct((char *)h + 100, 8) & 07777;
		type = (char)h[156];
		if (type == 'L' || type == 'x' || type == 'g') {        /* GNU long name / pax headers */
			char *buf = malloc(size + 1);
			if (buf == NULL || fread(buf, 1, size, f) != size) { free(buf); fclose(f); return -1; }
			buf[size] = 0;
			if (type == 'L') {
				snprintf(longname, sizeof(longname), "%s", buf);
			} else if (type == 'x') {
				char *k = strstr(buf, " path=");
				if (k != NULL) {
					char *e = strchr(k + 6, '\n');
					if (e != NULL) *e = 0;
					snprintf(longname, sizeof(longname), "%s", k + 6);
				}
			}
			free(buf);
			fseek(f, (long)((512 - size % 512) % 512), SEEK_CUR);
			continue;
		}
		if (longname[0]) {
			snprintf(name, sizeof(name), "%s", longname);
			longname[0] = 0;
		} else if (memcmp(h + 257, "ustar", 5) == 0 && h[345]) {
			snprintf(name, sizeof(name), "%.155s/%.100s", (char *)h + 345, (char *)h);
		} else {
			snprintf(name, sizeof(name), "%.100s", (char *)h);
		}
		if (name[0] == '/' || strstr(name, "..") != NULL) { fclose(f); return -1; }
		snprintf(path, sizeof(path), "%s/%s", dest, name);
		mkparents(path);
		if (type == '5') {
			mkdir(path, mode ? (mode_t)mode : 0755);
		} else if (type == '2') {
			char target[101];
			snprintf(target, sizeof(target), "%.100s", (char *)h + 157);
			unlink(path);
			symlink(target, path);
		} else if (type == '0' || type == 0) {
			int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode ? (mode_t)mode : 0644);
			char buf[65536];
			unsigned long long left = size;
			if (fd < 0) { fclose(f); return -1; }
			while (left > 0) {
				size_t want = left < sizeof(buf) ? (size_t)left : sizeof(buf);
				if (fread(buf, 1, want, f) != want || write(fd, buf, want) != (ssize_t)want) { close(fd); fclose(f); return -1; }
				left -= want;
			}
			fchmod(fd, mode ? (mode_t)mode : 0644);
			close(fd);
			files++;
			fseek(f, (long)((512 - size % 512) % 512), SEEK_CUR);
			continue;
		}
		fseek(f, (long)((size + 511) / 512 * 512), SEEK_CUR);
	}
	fclose(f);
	printf("trollstore_once: unpacked %d files without tar\n", files);
	return files > 0 ? 0 : -1;
}

int
main(void)
{
	struct stat st;

	if (stat(MARKER, &st) == 0 || stat(TAR, &st) != 0) return 0;
	/* SpringBoard and the installer services first: the helper registers the app with LaunchServices */
	sleep(20);
	mkdir(DIR_, 0700);
	/* iOS has no tar of its own: the package prefix's (/var/jb, grafted by init before launchd) */
	char *tar = access("/var/jb/usr/bin/tar", X_OK) == 0 ? "/var/jb/usr/bin/tar" : "/usr/bin/tar";
	char *untar[] = { tar, "-xf", TAR, "-C", DIR_, NULL };
	if ((access(tar, X_OK) == 0 ? run(untar) : untar_builtin(TAR, DIR_)) != 0) {
		printf("trollstore_once: extracting %s failed\n", TAR);
		return 1;
	}
	char *install[] = { DIR_ "/TrollStore.app/trollstorehelper", "install-trollstore", TAR, NULL };
	int r = run(install);
	printf("trollstore_once: trollstorehelper install-trollstore: exit %d\n", r);
	if (r == 0) close(open(MARKER, O_WRONLY | O_CREAT | O_TRUNC, 0644));
	return r == 0 ? 0 : 1;
}

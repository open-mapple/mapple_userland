/*
 * logcap: keeps the unified log store's folders under fixed sizes. logd never trims its store here (CacheDelete
 * does not work on the non-APFS root) and a full root keeps the modem from starting. Started with no arguments by
 * mappled's autorun, runs as root: one pass an hour, oldest .tracev3 files first. `logcap once`: one pass, then exit.
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef LOG_ROOT
#define LOG_ROOT "/private/var/db/diagnostics"
#endif
#define MIB        (1024LL * 1024)
#define PASS_SECS  3600

static const struct {
	const char *dir;
	long long limit;
} folders[] = {
	{ LOG_ROOT "/Persist", 80 * MIB },
	{ LOG_ROOT "/Special", 40 * MIB },
	{ LOG_ROOT "/Signpost", 15 * MIB },
	{ LOG_ROOT "/HighVolume", 10 * MIB },
};

struct file {
	char path[1024];
	char name[256];
	long long size;
	time_t mtime;
};

static int
oldest_first(const void *a, const void *b)
{
	const struct file *x = a, *y = b;
	if (x->mtime != y->mtime) {
		return x->mtime < y->mtime ? -1 : 1;
	}
	return strcmp(x->name, y->name);
}

static void
trim(const char *dir, long long limit)
{
	DIR *d = opendir(dir);
	if (d == NULL) {
		if (errno != ENOENT) {
			fprintf(stderr, "logcap: %s: %s\n", dir, strerror(errno));
		}
		return;
	}
	struct file *files = NULL;
	size_t n = 0, cap = 0;
	long long total = 0;
	struct dirent *e;
	while ((e = readdir(d)) != NULL) {
		size_t len = strlen(e->d_name);
		struct stat st;
		struct file *f;
		if (len < 8 || strcmp(e->d_name + len - 8, ".tracev3") != 0) {
			continue;
		}
		if (n == cap) {
			struct file *grown = realloc(files, (cap = cap ? cap * 2 : 64) * sizeof(*files));
			if (grown == NULL) {
				break;
			}
			files = grown;
		}
		f = &files[n];
		snprintf(f->name, sizeof(f->name), "%s", e->d_name);
		snprintf(f->path, sizeof(f->path), "%s/%s", dir, e->d_name);
		if (lstat(f->path, &st) != 0 || !S_ISREG(st.st_mode)) {
			continue;
		}
		f->size = st.st_size;
		f->mtime = st.st_mtime;
		total += f->size;
		n++;
	}
	closedir(d);

	long long before = total;
	int removed = 0;
	qsort(files, n, sizeof(*files), oldest_first);
	/* the newest file is the one logd is writing to */
	for (size_t i = 0; i + 1 < n && total > limit; i++) {
		if (unlink(files[i].path) != 0) {
			fprintf(stderr, "logcap: %s: %s\n", files[i].path, strerror(errno));
			continue;
		}
		total -= files[i].size;
		removed++;
	}
	free(files);
	if (removed > 0) {
		printf("logcap: %s: %d removed, %lld -> %lld MiB\n", dir, removed, before / MIB, total / MIB);
		fflush(stdout);
	}
}

int
main(int argc, char **argv)
{
	int once = argc > 1 && strcmp(argv[1], "once") == 0;
	for (;;) {
		for (size_t i = 0; i < sizeof(folders) / sizeof(folders[0]); i++) {
			trim(folders[i].dir, folders[i].limit);
		}
		if (once) {
			return 0;
		}
		sleep(PASS_SECS);
	}
}

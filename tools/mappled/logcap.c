/*
 * logcap: keeps the unified log store's folders under fixed sizes. logd never trims its store here (CacheDelete
 * does not work on the non-APFS root) and a full root keeps the modem from starting. Started with no arguments by
 * launchd (build/mapple's root-tweaks.py), runs as root: one pass an hour, oldest .tracev3 files first.
 * `logcap once`: one pass, then exit.
 * coresymbolicationd's cache, rebuilt after a crash report, is trimmed the same way, its newest file included; the
 * daemon keeps the file open, so it is killed too (launchd starts it again on demand).
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#ifndef LOG_ROOT
#define LOG_ROOT "/private/var/db/diagnostics"
#endif
#ifndef SYMCACHE_DIR
#define SYMCACHE_DIR "/private/var/root/Library/Caches/com.apple.coresymbolicationd"
#endif
#ifndef SYMCACHE_PROC
#define SYMCACHE_PROC "coresymbolicationd"
#endif
#define MIB        (1024LL * 1024)
#define PASS_SECS  3600

static const struct {
	const char *dir;
	long long limit;
	const char *suffix;     /* NULL: every regular file */
	int keep_newest;
} folders[] = {
	{ LOG_ROOT "/Persist", 80 * MIB, ".tracev3", 1 },
	{ LOG_ROOT "/Special", 40 * MIB, ".tracev3", 1 },
	{ LOG_ROOT "/Signpost", 15 * MIB, ".tracev3", 1 },
	{ LOG_ROOT "/HighVolume", 10 * MIB, ".tracev3", 1 },
	{ SYMCACHE_DIR, 64 * MIB, NULL, 0 },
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
kill_by_name(const char *name)
{
	int mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL };
	size_t len = 0;
	struct kinfo_proc *procs;
	if (sysctl(mib, 3, NULL, &len, NULL, 0) != 0 || (procs = malloc(len += len / 4)) == NULL) {
		return;
	}
	if (sysctl(mib, 3, procs, &len, NULL, 0) == 0) {
		for (size_t i = 0; i < len / sizeof(*procs); i++) {
			pid_t pid = procs[i].kp_proc.p_pid;
			if (strncmp(procs[i].kp_proc.p_comm, name, MAXCOMLEN) == 0 && kill(pid, SIGKILL) == 0) {
				printf("logcap: %s (%d) killed\n", name, pid);
			}
		}
	}
	free(procs);
}

static int
trim(const char *dir, long long limit, const char *suffix, int keep_newest)
{
	DIR *d = opendir(dir);
	if (d == NULL) {
		if (errno != ENOENT) {
			fprintf(stderr, "logcap: %s: %s\n", dir, strerror(errno));
		}
		return 0;
	}
	struct file *files = NULL;
	size_t n = 0, cap = 0;
	long long total = 0;
	struct dirent *e;
	while ((e = readdir(d)) != NULL) {
		size_t len = strlen(e->d_name);
		struct stat st;
		struct file *f;
		if (suffix != NULL ? len < strlen(suffix) || strcmp(e->d_name + len - strlen(suffix), suffix) != 0 :
		    e->d_name[0] == '.') {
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
	/* the newest log file is the one logd is writing to */
	for (size_t i = 0; i + (keep_newest ? 1 : 0) < n && total > limit; i++) {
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
	return removed;
}

int
main(int argc, char **argv)
{
	int once = argc > 1 && strcmp(argv[1], "once") == 0;
	for (;;) {
		for (size_t i = 0; i < sizeof(folders) / sizeof(folders[0]); i++) {
			if (trim(folders[i].dir, folders[i].limit, folders[i].suffix, folders[i].keep_newest) > 0 &&
			    strcmp(folders[i].dir, SYMCACHE_DIR) == 0) {
				kill_by_name(SYMCACHE_PROC);
				fflush(stdout);
			}
		}
		if (once) {
			return 0;
		}
		sleep(PASS_SECS);
	}
}

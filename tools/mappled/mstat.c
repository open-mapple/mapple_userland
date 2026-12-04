/*
 * mstat: load, processes and memory on the phone, for timing the UI. Built next to mappled (build.sh), pushed to
 * /private/var/root/mapple-dev/mstat and run through the link (`run mstat ...`); one line per sample on stdout.
 *   mstat cpu MS N       N samples of MS ms: busy % of each CPU (0-5 A55, 6-7 A76) and of each cluster
 *   mstat top MS [N]     the N busiest processes over MS ms (% of one CPU, threads), processes started and gone
 *   mstat mem            free / active / inactive / wired / compressed memory, compressor activity, pressure
 *   mstat burn SEC       eight threads spinning for SEC seconds (a load for the thermal trip test)
 *   mstat ls DIR         names, sizes and change times in DIR (the phone has no ls; to find files to pull)
 *   mstat mv FROM TO     rename(2), e.g. a bundle moved aside back into place (the phone has no mv)
 *   mstat sync           sync(2): before the link's reboot, which resets at once
 *   mstat mkdir DIR      mkdir(2), mode 755
 *   mstat chown U G PATH chown(2), e.g. a pushed preference file back to mobile (501 501)
 *   mstat sysctl NAME..  each value read: an int, a string, or the length and an FNV-1a hash (to compare two names)
 *   mstat kill PID [SIG] kill(2), SIGTERM by default (e.g. backboardd, so the UI starts again)
 *   mstat set NAME VALUE an int sysctl written (kern.mapple_gpu_bocache, kern.mapple_gpu_pressure, ...)
 *   mstat jetsam [NAME..] memorystatus priority band and memory limit (MB) of those processes (all without names)
 *   mstat jetsam set PID BAND  that process on BAND, its memory limit left as it is (launchd's JetsamProperties of a
 *                        job in the cache are not applied to ours: mappled is put above the UI this way)
 *   mstat pressure PID [warn|critical]  a memory pressure notification to one process (DEVELOPMENT kernels)
 *   mstat fill MB [SEC]  MB of memory written with a pattern from each word's address, read back after SEC seconds
 *                        (default 30): words that changed mean something else writes into the VM's pages
 *   mstat gpu memory     the GPU driver's memory lines (kern.mapple_gpu_memory): per process GPU memory, imports, and
 *                        the pages prepared (wired) and completed for the GPU: user memory and IOSurfaces
 *   mstat kmem [KIB]     the kernel's memory by zone and by allocation site (mach_memory_info, as zprint): each line
 *                        of at least KIB KiB (default 256), largest first; two of them diffed on the Mac
 *   mstat log PROC [SEC] the unified log of process PROC over the last SEC seconds (default 120), read live
 *   mstat chain PID      what the blocked threads of PID wait on, hop by hop, from one stackshot of all processes (mstat_stack.c)
 *   mstat stack PID [N]  N stackshots of PID (default 1), 1 s apart: each thread's state, wait and frames (mstat_stack.c)
 *   mstat mg KEY..       MobileGestalt's answer to each key (MGCopyAnswer), e.g. main-screen-width DeviceClass
 *   mstat surfaces       every live IOSurface (kern.mapple_surf_list, DEVELOPMENT kernels): size, maker, users; totals
 *   mstat gpu objects    each Metal process writes its live buffers and textures to vmg-stats/<pid>.objects; the totals
 *   mstat gpu            per process using the Metal driver: Mesa's BO cache and what pressure gave back
 *   mstat poster [reset NAME]  PosterBoard's data container and its Application Support; reset moves NAME aside
 *                        (the lock screen falls back to a default poster when PosterBoard starts again)
 */
#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <dlfcn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <notify.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach_debug/mach_debug.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include <xpc/xpc.h>

/* libproc and sys/proc_info.h are not in the iOS SDK: the same declarations */
#define PROC_PIDTASKINFO 4
struct proc_taskinfo {
	uint64_t pti_virtual_size, pti_resident_size, pti_total_user, pti_total_system, pti_threads_user,
	    pti_threads_system;
	int32_t pti_policy, pti_faults, pti_pageins, pti_cow_faults, pti_messages_sent, pti_messages_received,
	    pti_syscalls_mach, pti_syscalls_unix, pti_csw, pti_threadnum, pti_numrunning, pti_priority;
};
int proc_listallpids(void *buffer, int buffersize);
int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize);
int proc_name(int pid, void *buffer, uint32_t buffersize);
/* sys/kern_memorystatus.h, also not in the SDK */
int memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t buffersize);
#define MEMORYSTATUS_CMD_GET_PRIORITY_LIST 1
#define MEMORYSTATUS_CMD_SET_PRIORITY_PROPERTIES 2
typedef struct {
	pid_t pid;
	int32_t priority;
	uint64_t user_data;
	int32_t limit;          /* MB */
	uint32_t state;
} memorystatus_priority_entry_t;

#define NCPU_MAX 16
#define NPROC_MAX 1024

static uint64_t
now_ns(void)
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void
sleep_ms(unsigned ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };
	nanosleep(&ts, NULL);
}

static int
cpu_ticks(uint64_t busy[NCPU_MAX], uint64_t total[NCPU_MAX])
{
	natural_t n = 0;
	processor_info_array_t info;
	mach_msg_type_number_t count;
	if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &n, &info, &count) != KERN_SUCCESS) {
		return 0;
	}
	processor_cpu_load_info_t l = (processor_cpu_load_info_t)info;
	for (natural_t i = 0; i < n && i < NCPU_MAX; i++) {
		busy[i] = (uint64_t)l[i].cpu_ticks[CPU_STATE_USER] + l[i].cpu_ticks[CPU_STATE_SYSTEM] + l[i].cpu_ticks[CPU_STATE_NICE];
		total[i] = busy[i] + l[i].cpu_ticks[CPU_STATE_IDLE];
	}
	vm_deallocate(mach_task_self(), (vm_address_t)info, count * sizeof(int));
	return (int)(n < NCPU_MAX ? n : NCPU_MAX);
}

static int
cmd_cpu(unsigned ms, unsigned samples)
{
	uint64_t b0[NCPU_MAX], t0[NCPU_MAX], b1[NCPU_MAX], t1[NCPU_MAX];
	int n = cpu_ticks(b0, t0);
	if (n == 0) {
		printf("mstat: host_processor_info failed\n");
		return 1;
	}
	for (unsigned s = 0; s < samples; s++) {
		sleep_ms(ms);
		cpu_ticks(b1, t1);
		uint64_t cb[2] = { 0, 0 }, ct[2] = { 0, 0 };
		printf("cpu");
		for (int i = 0; i < n; i++) {
			uint64_t db = b1[i] - b0[i], dt = t1[i] - t0[i];
			printf("%s %3llu", i == 6 ? " |" : "", dt ? db * 100 / dt : 0);
			cb[i >= 6] += db;
			ct[i >= 6] += dt;
			b0[i] = b1[i];
			t0[i] = t1[i];
		}
		printf("  A55 %llu%% A76 %llu%%\n", ct[0] ? cb[0] * 100 / ct[0] : 0, ct[1] ? cb[1] * 100 / ct[1] : 0);
		fflush(stdout);
	}
	return 0;
}

struct pinfo {
	int pid;
	uint64_t cpu;
	int threads;
};

static int
snapshot(struct pinfo *p)
{
	static int pids[NPROC_MAX];
	int n = proc_listallpids(pids, sizeof(pids)), k = 0;
	for (int i = 0; i < n && i < NPROC_MAX; i++) {
		struct proc_taskinfo ti;
		if (pids[i] > 0 && proc_pidinfo(pids[i], PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) == (int)sizeof(ti)) {
			p[k++] = (struct pinfo){ pids[i], ti.pti_total_user + ti.pti_total_system, ti.pti_threadnum };
		}
	}
	return k;
}

static int
by_cpu(const void *a, const void *b)
{
	uint64_t x = ((const struct pinfo *)a)->cpu, y = ((const struct pinfo *)b)->cpu;
	return x < y ? 1 : x > y ? -1 : 0;
}

static int
cmd_top(unsigned ms, unsigned shown)
{
	static struct pinfo a[NPROC_MAX], b[NPROC_MAX], d[NPROC_MAX];
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	int na = snapshot(a);
	uint64_t t0 = now_ns();
	sleep_ms(ms);
	int nb = snapshot(b);
	uint64_t wall = now_ns() - t0, sum = 0;
	int nd = 0, started = 0, gone = 0;
	for (int i = 0; i < nb; i++) {
		int j = 0;
		while (j < na && a[j].pid != b[i].pid) {
			j++;
		}
		uint64_t used = b[i].cpu - (j < na ? a[j].cpu : 0);
		started += j == na;
		d[nd++] = (struct pinfo){ b[i].pid, used * tb.numer / tb.denom, b[i].threads };
		sum += d[nd - 1].cpu;
	}
	for (int j = 0; j < na; j++) {
		int i = 0;
		while (i < nb && b[i].pid != a[j].pid) {
			i++;
		}
		gone += i == nb;
	}
	qsort(d, (size_t)nd, sizeof(d[0]), by_cpu);
	printf("top over %llu ms: %d processes (%d started, %d gone), all together %llu.%llu%% of one CPU\n",
	    wall / 1000000, nb, started, gone, sum * 100 / wall, sum * 1000 / wall % 10);
	for (int i = 0; i < nd && i < (int)shown; i++) {
		char name[64] = "?";
		proc_name(d[i].pid, name, sizeof(name));
		printf("  %5d %-28s %3llu.%llu%% %3d threads\n", d[i].pid, name, d[i].cpu * 100 / wall,
		    d[i].cpu * 1000 / wall % 10, d[i].threads);
	}
	fflush(stdout);
	return 0;
}

static int
sysctl_int(const char *name)
{
	int v = -1;
	size_t len = sizeof(v);
	return sysctlbyname(name, &v, &len, NULL, 0) == 0 ? v : -1;
}

static int
cmd_sysctl(int n, char **names)
{
	static unsigned char buf[16384];
	int bad = 0;
	for (int i = 0; i < n; i++) {
		size_t len = sizeof(buf) - 1;
		if (sysctlbyname(names[i], buf, &len, NULL, 0) != 0) {
			printf("%s: ", names[i]);
			fflush(stdout);
			perror(NULL);
			bad = 1;
			continue;
		}
		size_t text = 0;
		while (text < len && buf[text] >= 0x20 && buf[text] < 0x7f) {
			text++;
		}
		if (len == sizeof(int)) {
			printf("%s: %d\n", names[i], *(int *)buf);
		} else if (len > 0 && (text == len || (text == len - 1 && buf[text] == 0))) {
			buf[len] = 0;
			printf("%s: \"%s\"\n", names[i], (char *)buf);
		} else {
			uint32_t h = 2166136261u;
			for (size_t j = 0; j < len; j++) {
				h = (h ^ buf[j]) * 16777619u;
			}
			printf("%s: %zu bytes, fnv %08x\n", names[i], len, h);
		}
	}
	return bad;
}

static int
cmd_jetsam(int n, char **names)
{
	int size = memorystatus_control(MEMORYSTATUS_CMD_GET_PRIORITY_LIST, 0, 0, NULL, 0);
	if (size <= 0) {
		perror("memorystatus_control");
		return 1;
	}
	memorystatus_priority_entry_t *e = malloc((size_t)size + 4096);
	size = memorystatus_control(MEMORYSTATUS_CMD_GET_PRIORITY_LIST, 0, 0, e, (size_t)size + 4096);
	if (size <= 0) {
		perror("memorystatus_control");
		return 1;
	}
	for (int i = 0; i < size / (int)sizeof(*e); i++) {
		char name[64] = "";
		proc_name(e[i].pid, name, sizeof(name));
		int want = n == 0;
		for (int k = 0; k < n; k++) {
			want |= strcmp(name, names[k]) == 0;
		}
		if (want) {
			printf("%6d %-28s band %3d, limit %d MB\n", e[i].pid, name, e[i].priority, e[i].limit);
		}
	}
	free(e);
	return 0;
}

static int
cmd_pressure(int pid, const char *level)
{
	uint64_t flags = level != NULL && strcmp(level, "critical") == 0 ? 0x4 : 0x2;   /* NOTE_MEMORYSTATUS_PRESSURE_* */
	uint64_t v = (flags << 32) | (uint32_t)pid;
	if (sysctlbyname("kern.memorystatus_vm_pressure_send", NULL, NULL, &v, sizeof(v)) != 0) {
		perror("kern.memorystatus_vm_pressure_send");
		return 1;
	}
	printf("pressure %s sent to %d\n", flags == 0x4 ? "critical" : "warn", pid);
	return 0;
}

/* The Metal driver's statistics pages (driver/vmg_shm_stats.h): version 4 ends with the BO cache's bytes, the pressure
 * notifications that emptied it and what they gave back. */
static int
cmd_text_sysctl(const char *name)
{
	size_t len = 0;
	if (sysctlbyname(name, NULL, &len, NULL, 0) != 0) {
		perror(name);
		return 1;
	}
	char *buf = malloc(len + 1);
	if (buf == NULL || sysctlbyname(name, buf, &len, NULL, 0) != 0) {
		perror(name);
		return 1;
	}
	buf[len] = 0;
	fputs(buf, stdout);
	free(buf);
	return 0;
}

static int
cmd_gpu_objects(void)
{
	const char *dir = "/private/var/tmp/vmg-stats";
	notify_post("com.mapple.gpu.objects");
	sleep(2);
	DIR *d = opendir(dir);
	if (d == NULL) {
		perror(dir);
		return 1;
	}
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		char path[512], line[512], name[64] = "?";
		size_t len = strlen(de->d_name);
		if (len < 9 || strcmp(de->d_name + len - 8, ".objects") != 0) {
			continue;
		}
		snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
		FILE *f = fopen(path, "r");
		if (f == NULL) {
			continue;
		}
		proc_name(atoi(de->d_name), name, sizeof(name));
		printf("%s[%d] (%s):\n", name, atoi(de->d_name), path);
		while (fgets(line, sizeof(line), f)) {
			if (strncmp(line, "total ", 6) == 0) {
				printf("  %s", line);
			}
		}
		fclose(f);
	}
	closedir(d);
	return 0;
}

static int
cmd_gpu(void)
{
	const char *dir = "/private/var/tmp/vmg-stats";
	DIR *d = opendir(dir);
	if (d == NULL) {
		perror(dir);
		return 1;
	}
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		char path[512];
		uint32_t head[4];
		snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
		FILE *f = fopen(path, "r");
		if (f == NULL) {
			continue;
		}
		uint64_t tail[3] = { 0, 0, 0 };
		if (fread(head, sizeof(head), 1, f) == 1 && head[0] == 0x534d4756u && head[1] >= 4 && head[2] >= 40 &&
		    fseek(f, (long)head[2] - (long)sizeof(tail), SEEK_SET) == 0 && fread(tail, sizeof(tail), 1, f) == 1) {
			char name[64] = "?";
			proc_name((int)head[3], name, sizeof(name));
			if (kill((pid_t)head[3], 0) == 0) {
				printf("%6u %-28s BO cache %llu KiB, %llu pressure notifications gave back %llu KiB\n", head[3], name,
				    tail[0] >> 10, tail[1], tail[2] >> 10);
			}
		}
		fclose(f);
	}
	closedir(d);
	return 0;
}

static int cmd_ls(const char *dir);

/* One line per path for the root sync: type, mode, owner, then the SHA-256 (files) or the target (links).
 * Directories are walked unless list is set; then only their entries' types and names, one level. */
static int
sum_path(const char *path, int list)
{
	struct stat st;
	if (lstat(path, &st) != 0) {
		printf("- %s\n", path);
		return 1;
	}
	int rc = 0;
	if (S_ISDIR(st.st_mode)) {
		if (!list) {
			printf("d %04o %u %u - %s\n", st.st_mode & 07777, st.st_uid, st.st_gid, path);
		}
		DIR *d = opendir(path);
		if (d == NULL) {
			perror(path);
			return 1;
		}
		struct dirent *e;
		while ((e = readdir(d)) != NULL) {
			if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
				continue;
			}
			char sub[1024];
			snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
			if (list) {
				printf("%c %s\n", e->d_type == DT_DIR ? 'd' : e->d_type == DT_LNK ? 'l' : 'f', sub);
			} else {
				rc |= sum_path(sub, 0);
			}
		}
		closedir(d);
	} else if (S_ISLNK(st.st_mode)) {
		char t[1024];
		ssize_t n = readlink(path, t, sizeof(t) - 1);
		t[n < 0 ? 0 : n] = 0;
		printf("l %04o %u %u %s -> %s\n", st.st_mode & 07777, st.st_uid, st.st_gid, path, t);
	} else {
		FILE *f = fopen(path, "rb");
		if (f == NULL) {
			perror(path);
			return 1;
		}
		CC_SHA256_CTX c;
		unsigned char buf[1 << 16], md[CC_SHA256_DIGEST_LENGTH];
		size_t n;
		CC_SHA256_Init(&c);
		while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
			CC_SHA256_Update(&c, buf, (CC_LONG)n);
		}
		rc = ferror(f);
		fclose(f);
		CC_SHA256_Final(md, &c);
		printf("f %04o %u %u ", st.st_mode & 07777, st.st_uid, st.st_gid);
		for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
			printf("%02x", md[i]);
		}
		printf(" %s%s\n", path, rc ? " (read error)" : "");
	}
	return rc;
}

/* Removes PATH (a directory only with recurse). Never user data or the modem's files. */
static int
rm_path(const char *path, int recurse)
{
	if (path[0] != '/' || strstr(path, "/mobile") != NULL || strstr(path, "nvram") != NULL ||
	    strstr(path, "nvdata") != NULL || strstr(path, "modem") != NULL || strstr(path, "/..") != NULL) {
		fprintf(stderr, "%s: refused\n", path);
		return 1;
	}
	struct stat st;
	if (lstat(path, &st) != 0) {
		perror(path);
		return 1;
	}
	int rc = 0;
	if (S_ISDIR(st.st_mode)) {
		if (!recurse) {
			fprintf(stderr, "%s: a directory (rm -r)\n", path);
			return 1;
		}
		DIR *d = opendir(path);
		if (d == NULL) {
			perror(path);
			return 1;
		}
		struct dirent *e;
		while ((e = readdir(d)) != NULL) {
			if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
				char sub[1024];
				snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
				rc |= rm_path(sub, 1);
			}
		}
		closedir(d);
		if (rc == 0 && rmdir(path) != 0) {
			perror(path);
			rc = 1;
		}
	} else if (unlink(path) != 0) {
		perror(path);
		rc = 1;
	}
	if (rc == 0) {
		printf("removed %s\n", path);
	}
	return rc;
}

/* PosterBoard's data container: the one whose metadata names com.apple.PosterBoard. */
static int
poster_container(char *out, size_t len)
{
	const char *base = "/private/var/mobile/Containers/Data/Application";
	DIR *d = opendir(base);
	if (d == NULL) {
		perror(base);
		return 0;
	}
	struct dirent *de;
	int found = 0;
	while (!found && (de = readdir(d)) != NULL) {
		char meta[512], buf[4096];
		snprintf(meta, sizeof(meta), "%s/%s/.com.apple.mobile_container_manager.metadata.plist", base, de->d_name);
		FILE *f = fopen(meta, "r");
		if (f == NULL) {
			continue;
		}
		size_t n = fread(buf, 1, sizeof(buf), f);
		fclose(f);
		if (memmem(buf, n, "com.apple.PosterBoard", 21) != NULL) {
			snprintf(out, len, "%s/%s", base, de->d_name);
			found = 1;
		}
	}
	closedir(d);
	return found;
}

static int
cmd_poster(const char *reset)
{
	char c[512], dir[700], from[900], to[960];
	if (!poster_container(c, sizeof(c))) {
		printf("no PosterBoard data container\n");
		return 1;
	}
	snprintf(dir, sizeof(dir), "%s/Library/Application Support", c);
	printf("PosterBoard: %s\n", c);
	if (reset == NULL) {
		return cmd_ls(dir);
	}
	snprintf(from, sizeof(from), "%s/%s", dir, reset);
	snprintf(to, sizeof(to), "%s.mapple-saved-%ld", from, (long)time(NULL));
	if (rename(from, to) != 0) {
		perror(from);
		return 1;
	}
	sync();
	printf("%s -> %s (synced; kill PosterBoard for a default lock screen)\n", from, to);
	return 0;
}

static int
cmd_mem(void)
{
	vm_statistics64_data_t vs;
	mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
	vm_size_t page = 0;
	uint64_t memsize = 0;
	size_t len = sizeof(memsize);
	if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vs, &count) != KERN_SUCCESS ||
	    host_page_size(mach_host_self(), &page) != KERN_SUCCESS) {
		printf("mstat: host_statistics64 failed\n");
		return 1;
	}
	sysctlbyname("hw.memsize", &memsize, &len, NULL, 0);
	uint64_t mb = page / 1024;
#define MB(x) ((uint64_t)(x) * mb / 1024)
	printf("mem of %llu MB: free %llu, active %llu, inactive %llu, speculative %llu, wired %llu, compressor %llu MB "
	    "(holding %llu MB); compressions %llu, decompressions %llu, swapins %llu; level %d%%, pressure %d (1 normal, 2 "
	    "warn, 4 critical), available %d pages\n", memsize >> 20, MB(vs.free_count), MB(vs.active_count),
	    MB(vs.inactive_count), MB(vs.speculative_count), MB(vs.wire_count), MB(vs.compressor_page_count),
	    MB(vs.total_uncompressed_pages_in_compressor), vs.compressions, vs.decompressions, vs.swapins,
	    sysctl_int("kern.memorystatus_level"), sysctl_int("kern.memorystatus_vm_pressure_level"),
	    sysctl_int("kern.memorystatus_available_pages"));
	fflush(stdout);
	return 0;
}

static volatile int burning = 1;

static void *
spin(void *arg)
{
	volatile uint64_t x = (uint64_t)(uintptr_t)arg;
	while (burning) {
		x = x * 6364136223846793005ull + 1;
	}
	return NULL;
}

static int
cmd_burn(unsigned sec)
{
	pthread_t t[8];
	for (int i = 0; i < 8; i++) {
		pthread_create(&t[i], NULL, spin, (void *)(uintptr_t)(i + 1));
	}
	printf("burn: 8 threads for %u s\n", sec);
	fflush(stdout);
	sleep(sec);
	burning = 0;
	for (int i = 0; i < 8; i++) {
		pthread_join(t[i], NULL);
	}
	printf("burn: done\n");
	return 0;
}

static int
cmd_ls(const char *dir)
{
	DIR *d = opendir(dir);
	if (d == NULL) {
		perror(dir);
		return 1;
	}
	struct dirent *e;
	while ((e = readdir(d)) != NULL) {
		char path[1024];
		struct stat st;
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		if (e->d_name[0] != '.' && lstat(path, &st) == 0) {
			printf("%10lld %10ld %s%s\n", (long long)st.st_size, (long)st.st_ctime, e->d_name, S_ISDIR(st.st_mode) ? "/" : "");
		}
	}
	closedir(d);
	return 0;
}

/* osfmk/mach/vm_statistics.h (kernel private) */
#define SITE_TYPE       0xff
#define SITE_WIRED      0x100
#define SITE_NAMED      0x400
#define SITE_ZONE       0x800
static const char *const kern_tags[] = {
	"none", "osfmk", "bsd", "iokit", "libkern", "oskext", "kext", "ipc", "stack", "cpu", "pmap", "pte", "zone", "kalloc",
	"compressor", "compressed_data", "phantom_cache", "waitq", "diag", "log", "file", "mbuf", "ubc", "security", "mlock",
	"reason", "skywalk", "ltable", "hv", "kalloc_data", "retired", "kalloc_type", "triage", "recount",
};
static const char *const kern_counts[] = {
	"managed", "reserved", "wired", "wired_managed", "stolen", "lopage", "map_kernel", "map_zone", "map_kalloc",
	"wired_boot", "boot_stolen", "wired_static_kernelcache", "map_kalloc_large_data", "map_kernel_data",
};

struct kmem_line { uint64_t kib; char text[160]; };

static int
kmem_cmp(const void *a, const void *b)
{
	const struct kmem_line *x = a, *y = b;
	return x->kib < y->kib ? 1 : x->kib > y->kib ? -1 : 0;
}

static int
cmd_kmem(unsigned min_kib)
{
	mach_port_t priv = MACH_PORT_NULL;
	mach_zone_name_t *names = NULL;
	mach_zone_info_t *zones = NULL;
	mach_memory_info_t *sites = NULL;
	mach_msg_type_number_t nn = 0, nz = 0, ns = 0;
	kern_return_t kr = host_get_host_priv_port(mach_host_self(), &priv);
	if (kr == KERN_SUCCESS) {
		kr = mach_memory_info(priv, &names, &nn, &zones, &nz, &sites, &ns);
	}
	if (kr != KERN_SUCCESS) {
		printf("kmem: mach_memory_info: %s (root needed)\n", mach_error_string(kr));
		return 1;
	}
	struct kmem_line *l = calloc(nz + ns, sizeof(*l));
	unsigned n = 0;
	for (unsigned i = 0; i < nz && i < nn; i++) {
		uint64_t kib = zones[i].mzi_cur_size >> 10;
		if (kib >= min_kib) {
			l[n].kib = kib;
			snprintf(l[n++].text, sizeof(l[0].text), "zone %s: %llu elements of %llu, %llu KiB free", names[i].mzn_name,
			    (unsigned long long)zones[i].mzi_count, (unsigned long long)zones[i].mzi_elem_size,
			    (unsigned long long)((zones[i].mzi_cur_size - zones[i].mzi_count * zones[i].mzi_elem_size) >> 10));
		}
	}
	for (unsigned i = 0; i < ns; i++) {
		mach_memory_info_t *m = &sites[i];
		uint64_t kib = m->size >> 10, type = m->flags & SITE_TYPE;
		char what[96];
		if (kib < min_kib || (m->flags & SITE_ZONE)) {
			continue;       /* zones are listed above */
		}
		if (m->flags & SITE_NAMED) {
			snprintf(what, sizeof(what), "named %s", m->name);
		} else if (type == 3) {
			snprintf(what, sizeof(what), "count %s", m->site < sizeof(kern_counts) / sizeof(*kern_counts) ?
			    kern_counts[m->site] : "?");
		} else if (type == 0 && m->site < sizeof(kern_tags) / sizeof(*kern_tags)) {
			snprintf(what, sizeof(what), "tag %s", kern_tags[m->site]);
		} else if (type == 0) {
			snprintf(what, sizeof(what), "tag %llu %s", (unsigned long long)m->site, m->name);
		} else if (type == 1) {
			snprintf(what, sizeof(what), "kmod %llu %s", (unsigned long long)m->site, m->name);
		} else {
			snprintf(what, sizeof(what), "site 0x%llx %s", (unsigned long long)m->site, m->name);
		}
		l[n].kib = kib;
		snprintf(l[n++].text, sizeof(l[0].text), "%s%s, peak %llu KiB", what, (m->flags & SITE_WIRED) ? " (wired)" : "",
		    (unsigned long long)(m->peak >> 10));
	}
	qsort(l, n, sizeof(*l), kmem_cmp);
	for (unsigned i = 0; i < n; i++) {
		printf("%9llu KiB  %s\n", (unsigned long long)l[i].kib, l[i].text);
	}
	free(l);
	vm_deallocate(mach_task_self(), (vm_address_t)names, nn * sizeof(*names));
	vm_deallocate(mach_task_self(), (vm_address_t)zones, nz * sizeof(*zones));
	vm_deallocate(mach_task_self(), (vm_address_t)sites, ns * sizeof(*sites));
	return 0;
}

int mstat_log(const char *process, unsigned seconds);   /* mstat_log.m */
int mstat_stack(int pid, unsigned count);               /* mstat_stack.c */
int mstat_chain(int pid);

/* in libSystem on iOS too, but marked macOS-only in the SDK's header */
extern xpc_connection_t mach_service_connection(const char *name, dispatch_queue_t queue, uint64_t flags)
    __asm__("_xpc_connection_create_mach_service");

/* BlueTool's XPC service asked to run a script ({kMsgId: RunBuiltinScript, kMsgArgs: {script: NAME}}: boot, init, deepsleep) */
static int
cmd_bluetool(const char *script)
{
	xpc_connection_t c = mach_service_connection("com.apple.BlueTool", NULL, 0);
	xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0), args = xpc_dictionary_create(NULL, NULL, 0);

	xpc_connection_set_event_handler(c, ^(xpc_object_t e) { (void)e; });
	xpc_connection_resume(c);
	xpc_dictionary_set_string(args, "script", script);
	xpc_dictionary_set_string(m, "kMsgId", "RunBuiltinScript");
	xpc_dictionary_set_value(m, "kMsgArgs", args);
	xpc_object_t r = xpc_connection_send_message_with_reply_sync(c, m);
	char *d = xpc_copy_description(r);
	printf("%s\n", d != NULL ? d : "(nothing)");
	free(d);
	return xpc_get_type(r) == XPC_TYPE_DICTIONARY ? 0 : 1;
}

static int
cmd_mg(int n, char **keys)
{
	void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_NOW);
	CFTypeRef (*copy)(CFStringRef, CFDictionaryRef) = mg ? dlsym(mg, "MGCopyAnswer") : NULL;
	if (!copy) {
		printf("mg: no MGCopyAnswer\n");
		return 1;
	}
	for (int i = 0; i < n; i++) {
		CFStringRef k = CFStringCreateWithCString(NULL, keys[i], kCFStringEncodingUTF8);
		CFTypeRef v = copy(k, NULL);
		CFStringRef d = v ? CFCopyDescription(v) : NULL;
		char buf[512] = "(none)";
		if (d) CFStringGetCString(d, buf, sizeof(buf), kCFStringEncodingUTF8);
		printf("%s: %s\n", keys[i], buf);
		if (d) CFRelease(d);
		if (v) CFRelease(v);
		CFRelease(k);
	}
	return 0;
}

static int
cmd_fill(unsigned mb, unsigned secs)
{
	const size_t chunk = 64u << 20;
	unsigned n = (mb + 63) / 64, got = 0;
	uint64_t **c = calloc(n, sizeof(*c)), bad = 0;

	for (; got < n; got++) {
		c[got] = mmap(NULL, chunk, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
		if (c[got] == MAP_FAILED) {
			break;
		}
		for (size_t w = 0; w < chunk / 8; w++) {
			uint64_t x = (uint64_t)&c[got][w] * 0x9e3779b97f4a7c15ull;
			c[got][w] = x ^ (x >> 29);
		}
	}
	printf("fill: %u MB written; reading back in %u s\n", got * 64, secs);
	fflush(stdout);
	sleep(secs);
	for (unsigned i = 0; i < got; i++) {
		for (size_t w = 0; w < chunk / 8; w++) {
			uint64_t x = (uint64_t)&c[i][w] * 0x9e3779b97f4a7c15ull;
			if (c[i][w] != (x ^ (x >> 29)) && bad++ < 8) {
				printf("fill: %p is %016llx\n", (void *)&c[i][w], (unsigned long long)c[i][w]);
			}
		}
		munmap(c[i], chunk);
	}
	printf("fill: %u MB read back, %llu words changed\n", got * 64, (unsigned long long)bad);
	return bad != 0;
}

int
main(int argc, char **argv)
{
	unsigned a = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 0, b = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 0) : 0;
	if (argc > 1 && strcmp(argv[1], "cpu") == 0 && a > 0) {
		return cmd_cpu(a, b ? b : 1);
	}
	if (argc > 1 && strcmp(argv[1], "top") == 0 && a > 0) {
		return cmd_top(a, b ? b : 15);
	}
	if (argc > 1 && strcmp(argv[1], "mem") == 0) {
		return cmd_mem();
	}
	if (argc > 1 && strcmp(argv[1], "burn") == 0 && a > 0) {
		return cmd_burn(a > 600 ? 600 : a);
	}
	if (argc > 2 && strcmp(argv[1], "ls") == 0) {
		return cmd_ls(argv[2]);
	}
	if (argc > 2 && strcmp(argv[1], "rm") == 0) {
		int recurse = strcmp(argv[2], "-r") == 0, rc = 0;
		for (int i = 2 + recurse; i < argc; i++) {
			rc |= rm_path(argv[i], recurse);
		}
		return rc;
	}
	if (argc > 2 && strcmp(argv[1], "sum") == 0) {
		int list = strcmp(argv[2], "-l") == 0, rc = 0;
		if (argc > 3 && strcmp(argv[2], "-f") == 0) {	/* the paths one per line in a file, "l PATH" for -l */
			FILE *f = fopen(argv[3], "r");
			if (f == NULL) {
				perror(argv[3]);
				return 1;
			}
			char line[1024];
			while (fgets(line, sizeof(line), f) != NULL) {
				line[strcspn(line, "\n")] = 0;
				if (line[0] != 0) {
					rc |= strncmp(line, "l ", 2) == 0 ? sum_path(line + 2, 1) : sum_path(line, 0);
				}
			}
			fclose(f);
			return rc;
		}
		for (int i = 2 + list; i < argc; i++) {
			rc |= sum_path(argv[i], list);
		}
		return rc;
	}
	if (argc > 2 && strcmp(argv[1], "mkdir") == 0) {
		if (mkdir(argv[2], 0755) != 0) {
			perror("mkdir");
			return 1;
		}
		printf("%s made\n", argv[2]);
		return 0;
	}
	if (argc > 4 && strcmp(argv[1], "chown") == 0) {
		if (chown(argv[4], (uid_t)strtoul(argv[2], NULL, 10), (gid_t)strtoul(argv[3], NULL, 10)) != 0) {
			perror("chown");
			return 1;
		}
		printf("%s owned by %s:%s\n", argv[4], argv[2], argv[3]);
		return 0;
	}
	if (argc > 1 && strcmp(argv[1], "sync") == 0) {
		sync();
		printf("synced\n");
		return 0;
	}
	if (argc > 3 && strcmp(argv[1], "mv") == 0) {
		if (rename(argv[2], argv[3]) != 0) {
			perror("rename");
			return 1;
		}
		printf("%s -> %s\n", argv[2], argv[3]);
		return 0;
	}
	if (argc > 2 && strcmp(argv[1], "kill") == 0) {
		int sig = argc > 3 ? atoi(argv[3]) : SIGTERM;
		if (kill((pid_t)a, sig) != 0) {
			perror("kill");
			return 1;
		}
		printf("signal %d sent to %u\n", sig, a);
		return 0;
	}
	if (argc > 3 && strcmp(argv[1], "set") == 0) {
		char *end, text[512] = "";
		int v = (int)strtol(argv[3], &end, 0);
		for (int i = 3; i < argc; i++) {                /* not a number: a string, the words joined again */
			strlcat(text, argv[i], sizeof(text));
			strlcat(text, i + 1 < argc ? " " : "", sizeof(text));
		}
		int failed = *end == 0 && argc == 4 ? sysctlbyname(argv[2], NULL, NULL, &v, sizeof(v)) :
		    sysctlbyname(argv[2], NULL, NULL, text, strlen(text) + 1);
		if (failed != 0) {
			perror(argv[2]);
			return 1;
		}
		printf("%s = %s\n", argv[2], text);
		return 0;
	}
	if (argc > 4 && strcmp(argv[1], "jetsam") == 0 && strcmp(argv[2], "set") == 0) {
		struct { int32_t priority; uint64_t user_data; } props = { atoi(argv[4]), 0 };
		int pid = atoi(argv[3]);
		if (memorystatus_control(MEMORYSTATUS_CMD_SET_PRIORITY_PROPERTIES, pid, 0, &props, sizeof(props)) != 0) {
			perror("memorystatus_control");
			return 1;
		}
		return cmd_jetsam(0, NULL) == 0 ? 0 : 1;
	}
	if (argc > 1 && strcmp(argv[1], "jetsam") == 0) {
		return cmd_jetsam(argc - 2, argv + 2);
	}
	if (argc > 2 && strcmp(argv[1], "pressure") == 0) {
		return cmd_pressure((int)a, argc > 3 ? argv[3] : NULL);
	}
	if (argc > 2 && strcmp(argv[1], "fill") == 0 && a > 0) {
		return cmd_fill(a, argc > 3 ? b : 30);
	}
	if (argc > 1 && strcmp(argv[1], "kmem") == 0) {
		return cmd_kmem(argc > 2 ? a : 256);
	}
	if (argc > 2 && strcmp(argv[1], "log") == 0) {
		return mstat_log(argv[2], argc > 3 ? b : 120);
	}
	if (argc > 2 && strcmp(argv[1], "stack") == 0) {
		return mstat_stack((int)a, b ? b : 1);
	}
	if (argc > 2 && strcmp(argv[1], "chain") == 0) {
		return mstat_chain((int)a);
	}
	if (argc > 2 && strcmp(argv[1], "bluetool") == 0) {
		return cmd_bluetool(argv[2]);
	}
	if (argc > 2 && strcmp(argv[1], "mg") == 0) {
		return cmd_mg(argc - 2, argv + 2);
	}
	if (argc > 1 && strcmp(argv[1], "surfaces") == 0) {
		return cmd_text_sysctl("kern.mapple_surf_list");
	}
	if (argc > 2 && strcmp(argv[1], "gpu") == 0 && strcmp(argv[2], "memory") == 0) {
		return cmd_text_sysctl("kern.mapple_gpu_memory");
	}
	if (argc > 2 && strcmp(argv[1], "gpu") == 0 && strcmp(argv[2], "objects") == 0) {
		return cmd_gpu_objects();
	}
	if (argc > 1 && strcmp(argv[1], "gpu") == 0) {
		return cmd_gpu();
	}
	if (argc > 1 && strcmp(argv[1], "poster") == 0) {
		return cmd_poster(argc > 3 && strcmp(argv[2], "reset") == 0 ? argv[3] : NULL);
	}
	if (argc > 2 && strcmp(argv[1], "sysctl") == 0) {
		return cmd_sysctl(argc - 2, argv + 2);
	}
	printf("usage: mstat cpu MS N | top MS [N] | mem | burn SEC | ls DIR | sum [-l] PATH.. | sum -f LIST | rm [-r] PATH.. | mv FROM TO | sync | mkdir DIR | chown U G PATH | sysctl NAME.. | kill PID [SIG] |\n"
	    "       set NAME VALUE | jetsam [NAME..] | pressure PID [warn|critical] | gpu [objects|memory] | kmem [KIB] | log PROC [SEC] | stack PID [N] | chain PID | mg KEY.. | bluetool SCRIPT | surfaces | poster [reset NAME] | fill MB [SEC]\n");
	return 2;
}

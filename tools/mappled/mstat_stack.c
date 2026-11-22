/*
 * mstat chain PID: who the blocked threads of PID wait on, hop by hop, from one stackshot of every process.
 * mstat stack: a stackshot of one process (the kernel's stack_snapshot_with_config, as ReportCrash and spindump take
 * them; nothing runs in the process). Per thread: state, what it waits on and who holds it, user and kernel frames.
 * User frames are printed as address and either cache+OFFSET (from the shared cache's first mapping) or
 * IMAGE-UUID+OFFSET; mapple-import/stack-sym.py turns them into symbols. Kernel frames are unslid.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* libsystem_kernel (sys/stackshot.h is not in the SDK) */
typedef struct stackshot_config stackshot_config_t;
stackshot_config_t *stackshot_config_create(void);
int stackshot_config_set_pid(stackshot_config_t *config, int pid);
int stackshot_config_set_size_hint(stackshot_config_t *config, uint32_t suggested_size);
int stackshot_config_set_flags(stackshot_config_t *config, uint64_t flags);
int stackshot_capture_with_config(stackshot_config_t *config);
void *stackshot_config_get_stackshot_buffer(stackshot_config_t *config);
uint32_t stackshot_config_get_stackshot_size(stackshot_config_t *config);
int stackshot_config_dealloc(stackshot_config_t *config);

/* osfmk/kern/debug.h */
#define SS_GET_DQ                   0x1
#define SS_SAVE_LOADINFO            0x2
#define SS_KCDATA_FORMAT            0x10000
#define SS_ENABLE_BT_FAULTING       0x20000     /* paged-out user stacks faulted in, or they end after one frame */
#define SS_COLLECT_SHAREDCACHE_LAYOUT 0x80000
#define SS_NO_IO_STATS              0x800000
#define SS_THREAD_WAITINFO          0x1000000

/* osfmk/kern/kcdata.h */
#define KC_BEGIN_STACKSHOT      0x59a25807u
#define KC_ARRAY                0x11u
#define KC_CONTAINER_BEGIN      0x13u
#define KC_CONTAINER_END        0x14u
#define KC_ARRAY_PAD0           0x20u
#define KC_LOADINFO64           0x31u
#define KC_BUFFER_END           0xf19158edu
#define KC_TASK                 0x903u
#define KC_THREAD               0x904u
#define KC_TASK_SNAPSHOT        0x905u
#define KC_THREAD_SNAPSHOT      0x906u
#define KC_SHAREDCACHE_LOADINFO 0x908u
#define KC_THREAD_NAME          0x909u
#define KC_KERN_STACKLR64       0x914u
#define KC_USER_STACKLR64       0x916u
#define KC_THREAD_WAITINFO      0x91du
#define KC_DISPATCH_QUEUE_LABEL 0x928u
#define KC_TURNSTILEINFO        0x929u

/* osfmk/mach/shared_region.h, arm64 */
#define SHARED_REGION_END       (0x180000000ull + 0x100000000ull)

#define MAX_THREADS 1024

struct item { uint32_t type, size; uint64_t flags; };

struct thread {
	const uint8_t *snap;            /* thread_snapshot_v2 and later: the fields read are in all of them */
	const char *name, *queue;
	int name_len, queue_len;
	const uint8_t *user, *kern;     /* uint64_t frames, unaligned */
	uint32_t n_user, n_kern;
};

struct waits {
	const uint8_t *p;
	uint32_t n, elem;
};

static uint64_t
u64(const uint8_t *p, size_t off)
{
	uint64_t v;
	memcpy(&v, p + off, sizeof(v));
	return v;
}

static uint32_t
u32(const uint8_t *p, size_t off)
{
	uint32_t v;
	memcpy(&v, p + off, sizeof(v));
	return v;
}

static int16_t
i16(const uint8_t *p, size_t off)
{
	int16_t v;
	memcpy(&v, p + off, sizeof(v));
	return v;
}

static void
uuid_text(char out[37], const uint8_t *u)
{
	snprintf(out, 37, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", u[0], u[1], u[2], u[3],
	    u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}

/* block_hint_t (osfmk/kern/block_hint.h) */
static const char *const wait_types[] = {
	"none", "kernel mutex", "mach_msg receive", "mach_msg receive on port set", "mach_msg send",
	"mach_msg send in transit", "semaphore", "kernel rwlock read", "kernel rwlock write", "kernel rwlock upgrade",
	"ulock", "pthread mutex", "pthread rwlock read", "pthread rwlock write", "pthread condvar", "parked workqueue",
	"workloop sync wait", "waitpid", "sleep with inheritor", "eventlink", "compressor",
};

/* STACKSHOT_WAITOWNER_*, from UINT64_MAX - 1 down */
static const char *const wait_owners[] = {
	"kernel", "port locked", "port set locked", "in transit", "mutex spinning", "thread requested", "suspended",
};

static void
wait_desc(char *b, size_t n, uint8_t type, uint64_t owner, uint64_t context)
{
	char name[24], tail[48];
	if (type < sizeof(wait_types) / sizeof(*wait_types)) {
		snprintf(name, sizeof(name), "%s", wait_types[type]);
	} else {
		snprintf(name, sizeof(name), "type %u", type);
	}
	if (owner >= UINT64_MAX - 7 && owner < UINT64_MAX && type != 17) {
		snprintf(tail, sizeof(tail), ", %s", wait_owners[UINT64_MAX - 1 - owner]);
	} else if (owner == 0) {
		snprintf(tail, sizeof(tail), ", owner unknown");
	} else if (type == 4 || type == 6 || type == 17) {
		snprintf(tail, sizeof(tail), ", pid %lld", (long long)owner);       /* waitpid: -1 any child, other negatives a group */
	} else if (type == 2 || type == 5) {
		snprintf(tail, sizeof(tail), ", port 0x%llx", (unsigned long long)owner);
	} else {
		snprintf(tail, sizeof(tail), ", owner thread 0x%llx", (unsigned long long)owner);
	}
	snprintf(b, n, "%s 0x%llx%s", name, (unsigned long long)context, tail);
}

static void
print_wait(FILE *out, const uint8_t *w, uint32_t elem)
{
	char d[96];
	wait_desc(d, sizeof(d), w[24], u64(w, 0), u64(w, 16));
	fprintf(out, "    wait: %s%s\n", d, elem >= 31 && (u32(w, 27) & 1) ? ", special reply port" : "");
}

static void
turnstile_desc(char *b, size_t n, uint64_t context, uint64_t flags)
{
	if (flags & 0x10) {
		snprintf(b, n, "blocked on pid %llu", (unsigned long long)context);
	} else if (flags & 0x4) {
		snprintf(b, n, "blocked on workqueue 0x%llx", (unsigned long long)context);
	} else if (flags & 0x8) {
		snprintf(b, n, "blocked on thread 0x%llx", (unsigned long long)context);
	} else {
		snprintf(b, n, "inheritor unknown (flags 0x%llx)", (unsigned long long)flags);
	}
}

static void
print_turnstile(FILE *out, const uint8_t *t)
{
	char d[64];
	turnstile_desc(d, sizeof(d), u64(t, 8), u64(t, 18));
	fprintf(out, "    turnstile: %s, hops %u, priority %u\n", d, t[17], t[16]);
}

static void
print_frames(FILE *out, int user, const uint8_t *f, uint32_t n, const uint8_t *images, uint32_t n_images,
    uint64_t cache_base)
{
	for (uint32_t i = 0; i < n; i++) {
		uint64_t a = u64(f, i * 8ull);
		fprintf(out, "    %s %2u 0x%016llx", user ? "user" : "kern", i, (unsigned long long)a);
		if (!user) {
			fprintf(out, "\n");
			continue;
		}
		if (cache_base != 0 && a >= cache_base && a < SHARED_REGION_END) {
			fprintf(out, "  cache+0x%llx\n", (unsigned long long)(a - cache_base));
			continue;
		}
		/* ponytail: the nearest image below the address (load info has no sizes); 256 MiB bounds a stray pointer */
		const uint8_t *best = NULL;
		for (uint32_t k = 0; k < n_images; k++) {
			uint64_t base = u64(images, k * 24ull);
			if (base != 0 && base <= a && (best == NULL || base > u64(best, 0))) {
				best = images + k * 24ull;
			}
		}
		if (best != NULL && a - u64(best, 0) < (256u << 20)) {
			char u[37];
			uuid_text(u, best + 8);
			fprintf(out, "  %s+0x%llx\n", u, (unsigned long long)(a - u64(best, 0)));
		} else {
			fprintf(out, "\n");
		}
	}
}

static uint64_t
cache_first_mapping(const uint8_t *d, uint32_t size)
{
	if (size >= 40) {
		return u64(d, 32);      /* sharedCacheSlidFirstMapping */
	}
	return size >= 32 ? u64(d, 24) : 0x180000000ull + u64(d, 0);
}

/* mstat chain: who a blocked thread waits on, hop by hop, over a stackshot of every process. */
#define MAX_NODES 6144
#define MAX_HOPS 64

struct cnode {
	uint64_t tid, wowner, wctx, tctx, sflags;
	int pid;
	uint32_t state;
	uint8_t wvalid, wtype, tkind;           /* tkind: 0 none, 1 thread, 2 pid, 3 workqueue, 4 unknown */
	char proc[33], name[24], queue[40];
};

static void
copy_str(char *dst, size_t n, const uint8_t *d, uint32_t size)
{
	size_t l = strnlen((const char *)d, size < n - 1 ? size : n - 1);
	memcpy(dst, d, l);
	dst[l] = 0;
}

/* The nodes of one stackshot of all processes; returns how many, or -1 if it isn't one. */
static int
chain_parse(FILE *out, const uint8_t *p, uint32_t size, struct cnode *tab, uint32_t max)
{
	const uint8_t *end = p + size;
	uint32_t n = 0, t0 = 0, depth = 0, cur = max, containers[8];
	const uint8_t *task = NULL;
	struct waits waits = { 0 }, turnstiles = { 0 };
	struct item it;

	if (size < sizeof(it) || (memcpy(&it, p, sizeof(it)), it.type != KC_BEGIN_STACKSHOT)) {
		fprintf(out, "chain: not a stackshot (begins 0x%x)\n", size >= 4 ? u32(p, 0) : 0);
		return -1;
	}
	for (p += sizeof(it) + it.size; p + sizeof(it) <= end; p += sizeof(it) + it.size) {
		memcpy(&it, p, sizeof(it));
		const uint8_t *d = p + sizeof(it);
		if (it.size > (size_t)(end - d) || it.type == KC_BUFFER_END) {
			break;
		}
		uint32_t type = it.type, count = 1, elem = it.size, outer = depth ? containers[depth - 1] : 0;
		if (type == KC_ARRAY || (type & ~0xfu) == KC_ARRAY_PAD0) {
			type = (uint32_t)(it.flags >> 32);
			count = (uint32_t)it.flags;
			elem = count ? (it.size - (it.type == KC_ARRAY ? 0 : (it.type & 0xf))) / count : 0;
		}
		if (type == KC_CONTAINER_BEGIN) {
			if (depth == sizeof(containers) / sizeof(*containers)) {
				break;
			}
			containers[depth++] = u32(d, 0);
			if (containers[depth - 1] == KC_TASK) {
				task = NULL;
				waits = turnstiles = (struct waits){ 0 };
				t0 = n;
			} else if (containers[depth - 1] == KC_THREAD && outer == KC_TASK) {
				cur = n < max ? n++ : max;
				if (cur < max) {
					memset(&tab[cur], 0, sizeof(tab[cur]));
				}
			}
		} else if (type == KC_CONTAINER_END) {
			uint32_t was = depth > 0 ? containers[--depth] : 0;
			if (was == KC_THREAD) {
				cur = max;
			} else if (was == KC_TASK) {
				for (uint32_t i = t0; i < n; i++) {
					struct cnode *c = &tab[i];
					if (task != NULL) {
						c->pid = (int)u32(task, 84);
						copy_str(c->proc, sizeof(c->proc), task + 88, 32);
					}
					for (uint32_t k = 0; k < waits.n; k++) {
						const uint8_t *w = waits.p + k * (size_t)waits.elem;
						if (u64(w, 8) == c->tid) {
							c->wvalid = 1, c->wowner = u64(w, 0), c->wctx = u64(w, 16), c->wtype = w[24];
						}
					}
					for (uint32_t k = 0; k < turnstiles.n; k++) {
						const uint8_t *t = turnstiles.p + k * (size_t)turnstiles.elem;
						if (u64(t, 0) == c->tid) {
							uint64_t f = u64(t, 18);
							c->tctx = u64(t, 8);
							c->tkind = f & 0x10 ? 2 : f & 0x4 ? 3 : f & 0x8 ? 1 : 4;
						}
					}
				}
			}
		} else if (type == KC_TASK_SNAPSHOT && outer == KC_TASK) {
			task = elem >= 120 ? d : NULL;
		} else if ((type == KC_THREAD_WAITINFO || type == KC_TURNSTILEINFO) && outer == KC_TASK) {
			*(type == KC_THREAD_WAITINFO ? &waits : &turnstiles) = (struct waits){ d, count, elem };
		} else if (cur < max && outer == KC_THREAD) {
			struct cnode *c = &tab[cur];
			if (type == KC_THREAD_SNAPSHOT && elem >= 0x68) {
				c->tid = u64(d, 0), c->sflags = u64(d, 64), c->state = u32(d, 88);
			} else if (type == KC_THREAD_NAME) {
				copy_str(c->name, sizeof(c->name), d, it.size);
			} else if (type == KC_DISPATCH_QUEUE_LABEL) {
				copy_str(c->queue, sizeof(c->queue), d, it.size);
			}
		}
	}
	if (n == max) {
		fprintf(out, "chain: more than %u threads, the rest left out\n", max);
	}
	return (int)n;
}

/* The next hop of a thread: 0 none, 1 a thread, 2 a pid (in *id). */
static int
chain_hop(const struct cnode *c, uint64_t *id)
{
	if (c->tkind == 1 || c->tkind == 2) {
		*id = c->tctx;
		return c->tkind;
	}
	if (c->wvalid && c->wowner != 0 && c->wowner < UINT64_MAX - 7 && c->wtype != 2 && c->wtype != 5) {
		*id = c->wowner;
		return c->wtype == 4 || c->wtype == 6 || c->wtype == 17 ? 2 : 1;
	}
	return 0;
}

static void
chain_label(char *b, size_t n, const struct cnode *c)
{
	char q[64] = "";
	if (c->queue[0]) {
		snprintf(q, sizeof(q), " [%s]", c->queue);
	} else if (c->name[0]) {
		snprintf(q, sizeof(q), " \"%s\"", c->name);
	}
	snprintf(b, n, "pid %d %s thread 0x%llx%s", c->pid, c->proc, (unsigned long long)c->tid, q);
}

static void
chain_why(char *b, size_t n, const struct cnode *c)
{
	char d[96];
	if (c->wvalid) {
		wait_desc(d, sizeof(d), c->wtype, c->wowner, c->wctx);
	} else if (c->tkind) {
		turnstile_desc(d, sizeof(d), c->tctx, c->tkind == 2 ? 0x10 : c->tkind == 3 ? 0x4 : c->tkind == 1 ? 0x8 : 0);
	} else {
		snprintf(d, sizeof(d), "no wait info");
	}
	snprintf(b, n, "%s", d);
}

/* Why a thread that waits on no other thread or pid is where the chain stops. */
static void
chain_end_why(char *b, size_t n, const struct cnode *c)
{
	if ((c->sflags & 0x800) || (c->state & 4)) {
		snprintf(b, n, "running");
	} else if (c->wvalid && (c->wtype == 2 || c->wtype == 3)) {      /* ponytail: a mach_msg receive is taken as an idle run loop */
		char d[96];
		wait_desc(d, sizeof(d), c->wtype, c->wowner, c->wctx);
		snprintf(b, n, "idle in its run loop (%s)", d);
	} else if (c->wvalid || c->tkind) {
		chain_why(b, n, c);
	} else {
		snprintf(b, n, "state 0x%x", c->state);
	}
}

static void
chain_print(FILE *out, const struct cnode *tab, uint32_t n, int pid)
{
	uint32_t starts = 0;
	for (uint32_t s = 0; s < n; s++) {
		uint64_t id;
		if (tab[s].pid != pid || chain_hop(&tab[s], &id) == 0) {
			continue;
		}
		uint32_t path[MAX_HOPS], len = 0, cur = s;
		char a[128], b[128], why[160], end[200];
		starts++;
		chain_label(a, sizeof(a), &tab[s]);
		fprintf(out, "chain from %s\n", a);
		for (;;) {
			path[len++] = cur;
			int kind = chain_hop(&tab[cur], &id);
			if (kind == 0) {
				chain_label(a, sizeof(a), &tab[cur]);
				chain_end_why(why, sizeof(why), &tab[cur]);
				fprintf(out, "  end: %s: %s\n", a, why);
				snprintf(end, sizeof(end), "pid %d %s: %s", tab[cur].pid, tab[cur].proc, why);
				len--;      /* the end thread is not a hop */
				break;
			}
			uint32_t next = n;
			for (uint32_t k = 0; k < n && next == n; k++) {
				if (kind == 1 ? tab[k].tid == id : tab[k].pid == (int)id && (tab[k].sflags & 0x2000)) {
					next = k;
				}
			}
			for (uint32_t k = 0; k < n && next == n && kind == 2; k++) {
				next = tab[k].pid == (int)id ? k : n;       /* no main thread flagged: any thread of it */
			}
			chain_label(a, sizeof(a), &tab[cur]);
			chain_why(why, sizeof(why), &tab[cur]);
			if (next == n) {
				if (kind == 1) {
					snprintf(b, sizeof(b), "thread 0x%llx not in the snapshot", (unsigned long long)id);
				} else {
					snprintf(b, sizeof(b), "pid %llu not in the snapshot", (unsigned long long)id);
				}
				fprintf(out, "  %s waits on -> %s: %s\n", a, b, why);
				snprintf(end, sizeof(end), "%s", b);
				break;
			}
			chain_label(b, sizeof(b), &tab[next]);
			fprintf(out, "  %s waits on -> %s: %s\n", a, b, why);
			uint32_t seen = 0;
			for (uint32_t k = 0; k < len; k++) {
				seen |= path[k] == next;
			}
			if (seen) {
				fprintf(out, "  loop back to %s\n", b);
				snprintf(end, sizeof(end), "pid %d %s: loop back to thread 0x%llx", tab[next].pid, tab[next].proc,
				    (unsigned long long)tab[next].tid);
				break;
			}
			if (kind == 2) {
				chain_end_why(why, sizeof(why), &tab[next]);
				fprintf(out, "  end: %s: %s\n", b, why);
				snprintf(end, sizeof(end), "pid %d %s: %s", tab[next].pid, tab[next].proc, why);
				break;
			}
			if (len == MAX_HOPS) {
				fprintf(out, "  stopped after %d hops\n", MAX_HOPS);
				snprintf(end, sizeof(end), "pid %d %s: chain longer than %d hops", tab[next].pid, tab[next].proc, MAX_HOPS);
				break;
			}
			cur = next;
		}
		chain_label(a, sizeof(a), &tab[s]);
		fprintf(out, "  summary: %s -> %u hops -> %s\n", a, len, end);
	}
	if (starts == 0) {
		fprintf(out, "chain: no thread of pid %d waits on another thread or pid\n", pid);
	}
}

/* One stackshot buffer, as the kernel wrote it (KCDATA_BUFFER_BEGIN_STACKSHOT, not compressed). */
int
stack_print(FILE *out, const void *buffer, uint32_t size)
{
	static struct thread th[MAX_THREADS];
	const uint8_t *p = buffer, *end = p + size;
	const uint8_t *task = NULL, *images = NULL, *cache = NULL, *task_cache = NULL;
	uint32_t n_th = 0, n_images = 0, cache_size = 0, task_cache_size = 0, depth = 0, cur = MAX_THREADS;
	uint32_t containers[8];
	struct waits waits = { 0 }, turnstiles = { 0 };
	struct item it;

	if (size < sizeof(it) || (memcpy(&it, p, sizeof(it)), it.type != KC_BEGIN_STACKSHOT)) {
		fprintf(out, "stack: not a stackshot (begins 0x%x)\n", size >= 4 ? u32(p, 0) : 0);
		return 1;
	}
	for (p += sizeof(it) + it.size; p + sizeof(it) <= end; p += sizeof(it) + it.size) {
		memcpy(&it, p, sizeof(it));
		const uint8_t *d = p + sizeof(it);
		if (it.size > (size_t)(end - d)) {
			fprintf(out, "stack: item 0x%x runs past the end\n", it.type);
			return 1;
		}
		if (it.type == KC_BUFFER_END) {
			break;
		}
		uint32_t type = it.type, count = 1, elem = it.size, outer = depth ? containers[depth - 1] : 0;
		if (type == KC_ARRAY || (type & ~0xfu) == KC_ARRAY_PAD0) {
			type = (uint32_t)(it.flags >> 32);
			count = (uint32_t)it.flags;
			elem = count ? (it.size - (it.type == KC_ARRAY ? 0 : (it.type & 0xf))) / count : 0;
		}
		switch (type) {
		case KC_CONTAINER_BEGIN:
			if (depth == sizeof(containers) / sizeof(*containers)) {
				fprintf(out, "stack: containers nested too deep\n");
				return 1;
			}
			containers[depth++] = u32(d, 0);
			if (containers[depth - 1] == KC_THREAD && outer == KC_TASK) {
				cur = n_th < MAX_THREADS ? n_th++ : MAX_THREADS;
				if (cur < MAX_THREADS) {
					memset(&th[cur], 0, sizeof(th[cur]));
				}
			}
			break;
		case KC_CONTAINER_END:
			if (depth > 0 && containers[--depth] == KC_THREAD) {
				cur = MAX_THREADS;
			}
			break;
		case KC_TASK_SNAPSHOT:
			task = elem >= 120 ? d : NULL;
			break;
		case KC_LOADINFO64:
			if (outer == KC_TASK && elem == 24) {
				images = d;
				n_images = count;
			}
			break;
		case KC_SHAREDCACHE_LOADINFO:
			*(outer == KC_TASK ? &task_cache : &cache) = d;
			*(outer == KC_TASK ? &task_cache_size : &cache_size) = it.size;
			break;
		case KC_THREAD_WAITINFO:
		case KC_TURNSTILEINFO:
			if (outer == KC_TASK) {
				*(type == KC_THREAD_WAITINFO ? &waits : &turnstiles) = (struct waits){ d, count, elem };
			}
			break;
		default:
			if (cur == MAX_THREADS || outer != KC_THREAD) {
				break;
			}
			if (type == KC_THREAD_SNAPSHOT && elem >= 0x68) {
				th[cur].snap = d;
			} else if (type == KC_THREAD_NAME) {
				th[cur].name = (const char *)d;
				th[cur].name_len = (int)strnlen((const char *)d, it.size);
			} else if (type == KC_DISPATCH_QUEUE_LABEL) {
				th[cur].queue = (const char *)d;
				th[cur].queue_len = (int)strnlen((const char *)d, it.size);
			} else if (type == KC_USER_STACKLR64 && elem == 8) {
				th[cur].user = d;
				th[cur].n_user = count;
			} else if (type == KC_KERN_STACKLR64 && elem == 8) {
				th[cur].kern = d;
				th[cur].n_kern = count;
			}
			break;
		}
	}
	if (task == NULL) {
		fprintf(out, "stack: no task in the stackshot (gone?)\n");
		return 1;
	}

	uint64_t tflags = u64(task, 8), cache_base = 0;
	const uint8_t *c = task_cache != NULL ? task_cache : cache;
	fprintf(out, "pid %d %.32s: %u threads, suspend count %u%s%s%s\n", (int)u32(task, 84), (const char *)task + 88,
	    n_th, u32(task, 56), tflags & 0x10 ? ", pid suspended" : "", tflags & 0x400 ? ", foreground" : "",
	    tflags & 0x200000 ? ", load info paged out" : "");
	if (c != NULL && !(tflags & 0x20000000)) {
		char u[37];
		uint32_t cs = c == task_cache ? task_cache_size : cache_size;
		cache_base = cache_first_mapping(c, cs);
		uuid_text(u, c + 8);
		fprintf(out, "cache %s at 0x%llx, slide 0x%llx\n", u, (unsigned long long)cache_base,
		    (unsigned long long)u64(c, 0));
	}
	for (uint32_t k = 0; k < n_images; k++) {
		char u[37];
		uuid_text(u, images + k * 24ull + 8);
		fprintf(out, "image %s at 0x%llx\n", u, (unsigned long long)u64(images, k * 24ull));
	}

	static const char *const states[] = { "wait", "suspended", "run", "uninterruptible", "terminating", "terminated",
		                              "", "idle" };
	for (uint32_t i = 0; i < n_th; i++) {
		struct thread *t = &th[i];
		if (t->snap == NULL) {
			continue;
		}
		uint64_t tid = u64(t->snap, 0), event = u64(t->snap, 8), cont = u64(t->snap, 16), sf = u64(t->snap, 64);
		uint32_t state = u32(t->snap, 88);
		fprintf(out, "thread 0x%llx", (unsigned long long)tid);
		if (t->name_len) {
			fprintf(out, " \"%.*s\"", t->name_len, t->name);
		}
		if (t->queue_len) {
			fprintf(out, " queue \"%.*s\"", t->queue_len, t->queue);
		}
		fprintf(out, ":");
		for (int b = 0; b < 8; b++) {
			if ((state & (1u << b)) && states[b][0]) {
				fprintf(out, " %s", states[b]);
			}
		}
		fprintf(out, ", priority %d (base %d)%s%s%s%s", i16(t->snap, 98), i16(t->snap, 96), sf & 0x2000 ? ", main" : "",
		    sf & 0x800 ? ", on core" : "", sf & 0x1000 ? ", idle worker" : "", sf & 0x80 ? ", truncated" : "");
		if (event) {
			fprintf(out, ", event 0x%llx", (unsigned long long)event);
		}
		if (cont) {
			fprintf(out, ", continuation 0x%llx", (unsigned long long)cont);
		}
		fprintf(out, "\n");
		for (uint32_t k = 0; k < waits.n; k++) {
			if (u64(waits.p, k * (size_t)waits.elem + 8) == tid) {
				print_wait(out, waits.p + k * (size_t)waits.elem, waits.elem);
			}
		}
		for (uint32_t k = 0; k < turnstiles.n; k++) {
			if (u64(turnstiles.p, k * (size_t)turnstiles.elem) == tid) {
				print_turnstile(out, turnstiles.p + k * (size_t)turnstiles.elem);
			}
		}
		print_frames(out, 1, t->user, t->n_user, images, n_images, cache_base);
		print_frames(out, 0, t->kern, t->n_kern, NULL, 0, 0);
	}
	if (n_th == MAX_THREADS) {
		fprintf(out, "stack: more than %d threads, the rest left out\n", MAX_THREADS);
	}
	return 0;
}

int
mstat_chain(int pid)
{
	static struct cnode tab[MAX_NODES];
	stackshot_config_t *c = stackshot_config_create();
	if (c == NULL) {
		return 1;
	}
	stackshot_config_set_flags(c, SS_KCDATA_FORMAT | SS_GET_DQ | SS_THREAD_WAITINFO | SS_NO_IO_STATS);
	stackshot_config_set_size_hint(c, 4u << 20);
	int err = stackshot_capture_with_config(c), bad = 0;
	if (err != 0) {
		printf("chain: stackshot: %s%s\n", strerror(err), err == 1 ? " (root needed)" : "");
		bad = 1;
	} else {
		int n = chain_parse(stdout, stackshot_config_get_stackshot_buffer(c), stackshot_config_get_stackshot_size(c), tab,
		    MAX_NODES);
		if (n < 0) {
			bad = 1;
		} else {
			int have = 0;
			for (int i = 0; i < n; i++) {
				have |= tab[i].pid == pid;
			}
			if (have) {
				chain_print(stdout, tab, (uint32_t)n, pid);
			} else {
				printf("chain: pid %d not in the snapshot\n", pid);
				bad = 1;
			}
		}
	}
	fflush(stdout);
	stackshot_config_dealloc(c);
	return bad;
}

int
mstat_stack(int pid, unsigned count)
{
	int bad = 0;
	for (unsigned i = 0; i < count; i++) {
		if (i > 0) {
			sleep(1);
		}
		stackshot_config_t *c = stackshot_config_create();
		if (c == NULL) {
			return 1;
		}
		stackshot_config_set_pid(c, pid);
		stackshot_config_set_flags(c, SS_KCDATA_FORMAT | SS_GET_DQ | SS_SAVE_LOADINFO | SS_THREAD_WAITINFO | SS_ENABLE_BT_FAULTING |
		    SS_COLLECT_SHAREDCACHE_LAYOUT | SS_NO_IO_STATS);
		int err = stackshot_capture_with_config(c);
		printf("stack %u of %u\n", i + 1, count);
		if (err != 0) {
			printf("stack: stackshot of %d: %s%s\n", pid, strerror(err), err == 1 ? " (root needed)" : "");
			bad = 1;
		} else {
			bad |= stack_print(stdout, stackshot_config_get_stackshot_buffer(c), stackshot_config_get_stackshot_size(c));
		}
		fflush(stdout);
		stackshot_config_dealloc(c);
	}
	return bad;
}

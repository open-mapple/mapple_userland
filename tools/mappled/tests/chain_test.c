/*
 * mstat chain's hop-following over a fake thread table.
 *   clang -Wall -o /tmp/chain_test tools/mappled/tests/chain_test.c && /tmp/chain_test
 */
#include "../mstat_stack.c"
#include <assert.h>

static struct cnode tab[16];
static uint32_t n;

static struct cnode *
add(int pid, const char *proc, uint64_t tid, uint64_t sflags)
{
	struct cnode *c = &tab[n++];
	c->pid = pid, c->tid = tid, c->sflags = sflags;
	snprintf(c->proc, sizeof(c->proc), "%s", proc);
	return c;
}

static void
wait_on(struct cnode *c, uint8_t type, uint64_t owner)
{
	c->wvalid = 1, c->wtype = type, c->wowner = owner, c->wctx = 0x1000;
}

static char *
run(int pid)
{
	static char text[4096];
	FILE *f = fmemopen(text, sizeof(text), "w");
	memset(text, 0, sizeof(text));
	chain_print(f, tab, n, pid);
	fclose(f);
	return text;
}

int
main(void)
{
	/* 3 hops ending idle: A -> B (turnstile) -> C (waitinfo owner) -> D idle in mach_msg receive */
	struct cnode *a = add(10, "A", 0xa, 0x2000), *b = add(20, "B", 0xb, 0), *c = add(30, "C", 0xc, 0), *d = add(40, "D", 0xd, 0);
	a->tkind = 1, a->tctx = 0xb;
	b->tkind = 1, b->tctx = 0xc;
	wait_on(c, 10, 0xd);
	wait_on(d, 2, 0xffff0000);
	char *t = run(10);
	assert(strstr(t, "pid 10 A thread 0xa waits on -> pid 20 B thread 0xb"));
	assert(strstr(t, "pid 30 C thread 0xc waits on -> pid 40 D thread 0xd: ulock"));
	assert(strstr(t, "end: pid 40 D thread 0xd: idle in its run loop"));
	assert(strstr(t, "summary: pid 10 A thread 0xa -> 3 hops -> pid 40 D: idle in its run loop"));

	/* self-loop */
	n = 0;
	memset(tab, 0, sizeof(tab));
	a = add(10, "A", 0xa, 0);
	a->tkind = 1, a->tctx = 0xa;
	t = run(10);
	assert(strstr(t, "loop back to pid 10 A thread 0xa"));
	assert(strstr(t, "-> 1 hops -> pid 10 A: loop back"));

	/* missing thread */
	n = 0;
	memset(tab, 0, sizeof(tab));
	a = add(10, "A", 0xa, 0);
	wait_on(a, 1, 0xdead);
	t = run(10);
	assert(strstr(t, "thread 0xdead not in the snapshot"));
	assert(strstr(t, "kernel mutex 0x1000, owner thread 0xdead"));

	/* blocked on pid: ends at its main thread, running */
	n = 0;
	memset(tab, 0, sizeof(tab));
	a = add(10, "A", 0xa, 0);
	a->tkind = 2, a->tctx = 77;
	add(77, "svc", 0x1, 0);
	add(77, "svc", 0x2, 0x2000 | 0x800);
	t = run(10);
	assert(strstr(t, "waits on -> pid 77 svc thread 0x2"));
	assert(strstr(t, "end: pid 77 svc thread 0x2: running"));
	t = run(99);
	assert(strstr(t, "no thread of pid 99"));
	puts("chain_test ok");
	return 0;
}

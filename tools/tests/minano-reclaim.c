/* Static or dynamic native test, built with the staged mi-nano libc. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <malloc.h>
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { N = 2048 };
static unsigned char *objects[N];

static void exercise(void)
{
	for (unsigned i = 0; i < N; i++) {
		size_t n = 8192 + (i * 31u % 53248);
		objects[i] = malloc(n);
		assert(objects[i]);
		memset(objects[i], (unsigned char)(i + 1), n);
	}
	for (unsigned pass = 0; pass < 2; pass++)
		for (unsigned i = pass; i < N; i += 2) {
			size_t n = 8192 + (i * 31u % 53248);
			assert(objects[i][0] == (unsigned char)(i + 1));
			assert(objects[i][n - 1] == (unsigned char)(i + 1));
			errno = EDOM;
			free(objects[i]);
			assert(errno == EDOM);
		}
	for (unsigned i = 0; i < N; i++) {
		size_t n = 8192 + (i * 31u % 53248);
		objects[i] = calloc(n, 1);
		assert(objects[i]);
		for (size_t j = 0; j < n; j++)
			assert(objects[i][j] == 0);
		memset(objects[i], 0x93, n);
	}
	for (unsigned i = 0; i < N; i++)
		free(objects[i]);
}

static void parked_below(size_t limit)
{
	/* The caller has freed every object. No owner-side trim or allocation
	 * is needed for the worker to make progress. */
	struct timespec delay = {0, 100000000};
	for (unsigned i = 0; i < 100; i++) {
		if (mallinfo2().arena <= limit)
			return;
		nanosleep(&delay, 0);
	}
	assert(!"worker did not reclaim the idle heap");
}

static void parked_reclaim(void) { parked_below(16 * 1024 * 1024); }

static void check_fork(void)
{
	unsigned char *p = malloc(65536);
	assert(p);
	memset(p, 0x71, 65536);
	pid_t pid = fork();
	assert(pid >= 0);
	if (!pid) {
		for (size_t i = 0; i < 65536; i++)
			assert(p[i] == 0x71);
		free(p);
		/* Re-entering the opt-in profile starts a new child worker. */
		assert(mallopt(M_MINANO_RECLAIM_BUDGET, 0));
		exercise();
		parked_reclaim();
		_exit(0);
	}
	int status = 0;
	assert(waitpid(pid, &status, 0) == pid);
	assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	assert(p[0] == 0x71 && p[65535] == 0x71);
	free(p);
}

static void large_burst(void)
{
	void *p[1024];
	for (unsigned i = 0; i < 1024; i++) {
		p[i] = malloc(128 * 1024);
		assert(p[i]);
		memset(p[i], 0x45, 128 * 1024);
	}
	for (unsigned i = 0; i < 1024; i++) free(p[i]);
}

static void fork_after_burst(void)
{
	malloc_trim(0);
	assert(mallopt(M_MINANO_RECLAIM_PROFILE, MI_NANO_RECLAIM_AGGRESSIVE));
	large_burst();
	pid_t pid = fork();
	assert(pid >= 0);
	if (!pid) {
		/* All the large spans were freed before fork; no per-bin
		 * magazine can hide them from empty-segment accounting. */
		assert(mallinfo2().arena <= 40 * 1024 * 1024);
		_exit(0);
	}
	int status;
	assert(waitpid(pid, &status, 0) == pid);
	assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	parked_reclaim();
}

enum { THREADS = 48, BURST = 32 };
static pthread_barrier_t barrier;

static void *churn(void *unused)
{
	(void)unused;
	unsigned char *ptrs[BURST];
	for (unsigned round = 0; round < 3; round++) {
		for (unsigned i = 0; i < BURST; i++) {
			ptrs[i] = malloc(128 * 1024);
			assert(ptrs[i]);
			memset(ptrs[i], (unsigned char)i, 128 * 1024);
		}
		for (unsigned i = 0; i < BURST; i++) {
			assert(ptrs[i][0] == i && ptrs[i][128 * 1024 - 1] == i);
			free(ptrs[i]);
		}
	}
	pthread_barrier_wait(&barrier);
	pthread_barrier_wait(&barrier);
	return 0;
}

static void balanced_warm_budget(void)
{
	assert(mallopt(M_MINANO_RECLAIM_PROFILE, MI_NANO_RECLAIM_BALANCED));
	pthread_t t[THREADS];
	assert(!pthread_barrier_init(&barrier, 0, THREADS + 1));
	for (unsigned i = 0; i < THREADS; i++)
		assert(!pthread_create(&t[i], 0, churn, 0));
	pthread_barrier_wait(&barrier);
	/* The normal global dirty-empty cap is 32 MiB. Allow extra small
	 * allocations belonging to libc, but not two dirty segments/thread. */
	parked_below(48 * 1024 * 1024);
	pthread_barrier_wait(&barrier);
	for (unsigned i = 0; i < THREADS; i++)
		assert(!pthread_join(t[i], 0));
	assert(!pthread_barrier_destroy(&barrier));
}

enum { ABANDONED = 512, STRIDE = 16 };
static unsigned char *survivors[ABANDONED / STRIDE];
static void *abandon(void *unused)
{
	(void)unused;
	unsigned char *p[ABANDONED];
	for (unsigned i = 0; i < ABANDONED; i++) {
		p[i] = malloc(60000);
		assert(p[i]);
		memset(p[i], 0x54, 60000);
	}
	for (unsigned i = 0; i < ABANDONED; i++)
		if (i % STRIDE) free(p[i]);
		else survivors[i / STRIDE] = p[i];
	return 0;
}

static void abandoned_reclaim(void)
{
	assert(mallopt(M_MINANO_RECLAIM_PROFILE, MI_NANO_RECLAIM_AGGRESSIVE));
	pthread_t t;
	assert(!pthread_create(&t, 0, abandon, 0));
	assert(!pthread_join(t, 0));
	parked_below(12 * 1024 * 1024);
	for (unsigned i = 0; i < ABANDONED / STRIDE; i++) {
		assert(survivors[i][0] == 0x54 && survivors[i][59999] == 0x54);
		free(survivors[i]);
	}
}

static void *choose_profile(void *arg)
{
	int base = (int)(uintptr_t)arg;
	for (int i = 0; i < 100; i++)
		assert(mallopt(M_MINANO_RECLAIM_PROFILE, (base + i) % 3));
	return 0;
}

static void concurrent_profiles(void)
{
	pthread_t t[8];
	for (unsigned i = 0; i < 8; i++)
		assert(!pthread_create(&t[i], 0, choose_profile, (void *)(uintptr_t)i));
	for (unsigned i = 0; i < 8; i++)
		assert(!pthread_join(t[i], 0));
}

static int exit_fd;
static void exit_marker(void)
{
	assert(write(exit_fd, "x", 1) == 1);
}

static void last_application_thread(int switch_to_stock)
{
	int fds[2];
	assert(!pipe(fds));
	pid_t pid = fork();
	assert(pid >= 0);
	if (!pid) {
		close(fds[0]);
		exit_fd = fds[1];
		assert(!atexit(exit_marker));
		assert(mallopt(M_MINANO_RECLAIM_PROFILE, MI_NANO_RECLAIM_AGGRESSIVE));
		if (switch_to_stock)
			assert(mallopt(M_MINANO_RECLAIM_PROFILE, MI_NANO_RECLAIM_STOCK));
		pthread_exit(0);
	}
	close(fds[1]);
	int status;
	assert(waitpid(pid, &status, 0) == pid);
	assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	char marker;
	assert(read(fds[0], &marker, 1) == 1 && marker == 'x');
	close(fds[0]);
}

int main(void)
{
	assert(!mallopt(M_MINANO_RECLAIM_BUDGET, -2));
	assert(!mallopt(M_MINANO_RECLAIM_PROFILE, -1));
	assert(!mallopt(M_MINANO_RECLAIM_PROFILE, 3));
	assert(mallopt(M_MINANO_RECLAIM_PROFILE, MI_NANO_RECLAIM_STOCK));
	exercise();
	/* First opt-in calls race with each other at worker startup. */
	concurrent_profiles();
	assert(mallopt(M_MINANO_RECLAIM_PROFILE, MI_NANO_RECLAIM_BALANCED));
	exercise();
	assert(mallopt(M_MINANO_RECLAIM_BUDGET, 8 * 1024 * 1024));
	exercise();
	assert(mallopt(M_MINANO_RECLAIM_PROFILE, MI_NANO_RECLAIM_AGGRESSIVE));
	exercise();
	parked_reclaim();
	check_fork();
	fork_after_burst();
	balanced_warm_budget();
	abandoned_reclaim();
	concurrent_profiles();
	last_application_thread(0);
	last_application_thread(1);
	assert(mallopt(M_MINANO_RECLAIM_PROFILE, MI_NANO_RECLAIM_AGGRESSIVE));
	malloc_trim(0);
	large_burst();
	assert(mallopt(M_MINANO_RECLAIM_PROFILE, MI_NANO_RECLAIM_STOCK));
	parked_below(40 * 1024 * 1024);
	assert(mallopt(M_MINANO_RECLAIM_BUDGET, -1));
	exercise();
	malloc_trim(0);
	puts("mi-nano reclamation: PASS");
	return 0;
}

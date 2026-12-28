/* Static or dynamic native test, built with the staged mi-nano libc. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <malloc.h>
#include <stdint.h>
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

static void parked_reclaim(void)
{
	/* The caller has freed every object. No owner-side trim or allocation
	 * is needed for the worker to make progress. */
	struct timespec delay = {0, 100000000};
	for (unsigned i = 0; i < 100; i++) {
		if (mallinfo2().arena <= 16 * 1024 * 1024)
			return;
		nanosleep(&delay, 0);
	}
	assert(!"worker did not reclaim the idle heap");
}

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

int main(void)
{
	assert(!mallopt(M_MINANO_RECLAIM_BUDGET, -2));
	assert(!mallopt(M_MINANO_RECLAIM_PROFILE, -1));
	assert(!mallopt(M_MINANO_RECLAIM_PROFILE, 3));
	assert(mallopt(M_MINANO_RECLAIM_PROFILE, MI_NANO_RECLAIM_STOCK));
	exercise();
	assert(mallopt(M_MINANO_RECLAIM_PROFILE, MI_NANO_RECLAIM_BALANCED));
	exercise();
	assert(mallopt(M_MINANO_RECLAIM_BUDGET, 8 * 1024 * 1024));
	exercise();
	assert(mallopt(M_MINANO_RECLAIM_PROFILE, MI_NANO_RECLAIM_AGGRESSIVE));
	exercise();
	parked_reclaim();
	check_fork();
	assert(mallopt(M_MINANO_RECLAIM_BUDGET, -1));
	exercise();
	malloc_trim(0);
	puts("mi-nano reclamation: PASS");
	return 0;
}

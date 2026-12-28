/* Static or dynamic native test, built with the staged mi-nano libc. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

int main(void)
{
	assert(!mallopt(M_MINANO_RECLAIM_BUDGET, -2));
	assert(mallopt(M_MINANO_RECLAIM_BUDGET, -1));
	exercise();
	assert(mallopt(M_MINANO_RECLAIM_BUDGET, 8 * 1024 * 1024));
	exercise();
	assert(mallopt(M_MINANO_RECLAIM_BUDGET, 0));
	exercise();
	assert(mallopt(M_MINANO_RECLAIM_BUDGET, -1));
	exercise();
	malloc_trim(0);
	puts("mi-nano reclamation: PASS");
	return 0;
}

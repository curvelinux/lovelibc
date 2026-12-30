/* ISO C namespace: a program which does not use these POSIX interfaces
 * can define its own objects with these names. */
#include <assert.h>
#include <malloc.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>

volatile int clock_gettime = 11;
volatile int nanosleep = 22;
volatile int pthread_attr_init = 33;

int main(void)
{
	assert(mallopt(M_MINANO_RECLAIM_PROFILE, MI_NANO_RECLAIM_BALANCED));
	void *p[256];
	for (unsigned i = 0; i < 256; i++) {
		p[i] = malloc(128 * 1024);
		assert(p[i]);
		memset(p[i], 1, 128 * 1024);
	}
	for (unsigned i = 0; i < 256; i++) free(p[i]);
	/* Let the worker finish actual maintenance, not just start. */
	for (unsigned i = 0; i < 100 && mallinfo2().arena > 16 * 1024 * 1024; i++)
		poll(0, 0, 100);
	assert(mallinfo2().arena <= 16 * 1024 * 1024);
	assert(mallopt(M_MINANO_RECLAIM_PROFILE, MI_NANO_RECLAIM_STOCK));
	assert(clock_gettime == 11 && nanosleep == 22 && pthread_attr_init == 33);
	return 0;
}

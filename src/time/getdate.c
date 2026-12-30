#define _POSIX_C_SOURCE 200809L
#include "time_impl.h"
#include <pthread.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <limits.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

int getdate_err;

/* strptime leaves unspecified fields alone. Complete the date only
 * after a template matches, so failed templates cannot supply defaults. */
static int complete_date(struct tm *out, const struct tm *parsed,
	const struct tm *now)
{
	struct tm date = *now;
	int year = parsed->tm_year != INT_MIN;
	int month = parsed->tm_mon >= 0;
	int day = parsed->tm_mday > 0;
	int weekday = parsed->tm_wday >= 0;
	int yearday = parsed->tm_yday >= 0;
	int have_date = year || month || day || weekday || yearday;
	int have_time = parsed->tm_hour >= 0 || parsed->tm_min >= 0 || parsed->tm_sec >= 0;

	if (year) date.tm_year = parsed->tm_year;
	else if (month && parsed->tm_mon < now->tm_mon) {
		if (date.tm_year == INT_MAX) return -1;
		date.tm_year++;
	}
	if (month) date.tm_mon = parsed->tm_mon;
	if (day) date.tm_mday = parsed->tm_mday;
	else if (month) date.tm_mday = 1;

	/* Use calendar arithmetic before applying the local timezone. */
	date.tm_hour = date.tm_min = date.tm_sec = 0;
	if (yearday && !month && !day) {
		date.tm_mon = 0;
		date.tm_mday = 1;
		if (__secs_to_tm(__tm_to_secs(&date) + 86400LL*parsed->tm_yday, &date) < 0
		    || date.tm_yday != parsed->tm_yday) return -1;
	} else {
		struct tm normalized = {0};
		if (__secs_to_tm(__tm_to_secs(&date), &normalized) < 0
		    || normalized.tm_year != date.tm_year || normalized.tm_mon != date.tm_mon
		    || normalized.tm_mday != date.tm_mday) return -1;
		date = normalized;
		if (yearday && date.tm_yday != parsed->tm_yday) return -1;
	}

	if (weekday) {
		if (day || yearday) {
			if (date.tm_wday != parsed->tm_wday) return -1;
		} else {
			int days = (parsed->tm_wday - date.tm_wday + 7)%7;
			if (__secs_to_tm(__tm_to_secs(&date) + 86400LL*days, &date) < 0)
				return -1;
		}
	}

	if (!have_date && have_time && parsed->tm_hour >= 0 && parsed->tm_hour < now->tm_hour) {
		if (__secs_to_tm(__tm_to_secs(&date) + 86400, &date) < 0) return -1;
	}
	date.tm_hour = have_time ? (parsed->tm_hour < 0 ? 0 : parsed->tm_hour) : now->tm_hour;
	date.tm_min = have_time ? (parsed->tm_min < 0 ? 0 : parsed->tm_min) : now->tm_min;
	date.tm_sec = have_time ? (parsed->tm_sec < 0 ? 0 : parsed->tm_sec) : now->tm_sec;
	date.tm_isdst = parsed->tm_isdst;

	errno = 0;
	if (mktime(&date) == (time_t)-1 && errno == EOVERFLOW) return -1;
	if (parsed->tm_isdst >= 0 && parsed->tm_isdst != date.tm_isdst) return -1;
	*out = date;
	return 0;
}

struct tm *getdate(const char *s)
{
	static struct tm tmbuf;
	struct tm *ret = 0;
	char *datemsk = getenv("DATEMSK");
	FILE *f = 0;
	char *fmt = 0, *p;
	size_t cap = 0;
	int cs, fd = -1;
	struct stat st;
	struct tm now;
	time_t t;

	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cs);

	if (!datemsk || !*datemsk) {
		getdate_err = 1;
		goto out;
	}

	fd = open(datemsk, O_RDONLY|O_NONBLOCK|O_CLOEXEC);
	if (fd < 0) {
		getdate_err = errno == ENOMEM ? 6 : 2;
		goto out;
	}
	if (fstat(fd, &st) < 0) {
		getdate_err = 3;
		goto out;
	}
	if (!S_ISREG(st.st_mode)) {
		getdate_err = 4;
		goto out;
	}
	f = fdopen(fd, "r");
	if (!f) {
		getdate_err = errno == ENOMEM ? 6 : 2;
		goto out;
	}
	fd = -1;

	t = time(0);
	if (!__localtime_r(&t, &now)) {
		getdate_err = 8;
		goto out;
	}
	while (isspace((unsigned char)*s)) s++;
	for (;;) {
		errno = 0;
		if (getline(&fmt, &cap, f) < 0) {
			getdate_err = errno == ENOMEM ? 6 : ferror(f) ? 5 : 7;
			break;
		}
		struct tm parsed = {
			.tm_year = INT_MIN, .tm_mon = -1, .tm_mday = -1,
			.tm_wday = -1, .tm_yday = -1, .tm_hour = -1,
			.tm_min = -1, .tm_sec = -1, .tm_isdst = -1
		};
		p = strptime(s, fmt, &parsed);
		if (!p) continue;
		while (isspace((unsigned char)*p)) p++;
		if (*p) continue;
		if (complete_date(&tmbuf, &parsed, &now) < 0) {
			getdate_err = 8;
			break;
		}
		ret = &tmbuf;
		break;
	}
out:
	free(fmt);
	if (f) fclose(f);
	if (fd >= 0) close(fd);
	pthread_setcancelstate(cs, 0);
	return ret;
}

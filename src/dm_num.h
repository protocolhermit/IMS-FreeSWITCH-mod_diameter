#ifndef DM_NUM_H
#define DM_NUM_H
/* Strict decimal parsers for AVP values. Plain libc only so tests/test_num.c can
 * build without FreeSWITCH. Return 0 on success, -1 on empty input, junk,
 * overflow of the target width, or (unsigned) a minus sign. */
#include <stdint.h>
#include <stdlib.h>
#include <errno.h>
#include <ctype.h>

static inline int dm_parse_i64(const char *s, int64_t *out, int64_t min, int64_t max)
{
	char *end = NULL;
	long long v;
	errno = 0;
	v = strtoll(s, &end, 10);
	if (end == s || *end != '\0' || errno == ERANGE || v < min || v > max) return -1;
	*out = v;
	return 0;
}

static inline int dm_parse_u64(const char *s, uint64_t *out, uint64_t max)
{
	char *end = NULL;
	unsigned long long v;
	const char *p = s;
	while (isspace((unsigned char)*p)) p++;
	if (*p == '-') return -1;        /* strtoull would silently wrap negatives */
	errno = 0;
	v = strtoull(s, &end, 10);
	if (end == s || *end != '\0' || errno == ERANGE || v > max) return -1;
	*out = v;
	return 0;
}

#endif

/*
 * mod_diameter - Diameter interface module for FreeSWITCH
 *
 * Copyright (C) 2026 Protocol Hermit protocolhermit@gmail.com
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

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

/* RFC 6733 section 7.1 result-code class, for diameter_result_class */
static inline const char *dm_rc_class(uint64_t rc)
{
	switch (rc / 1000) {
	case 1: return "INFORMATIONAL";
	case 2: return "SUCCESS";
	case 3: return "PROTOCOL_ERROR";
	case 4: return "TRANSIENT_FAILURE";
	case 5: return "PERMANENT_FAILURE";
	default: return "UNKNOWN";
	}
}

#endif

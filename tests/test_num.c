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

/* Unit test for src/dm_num.h. Build+run: make test */
#include <stdio.h>
#include <string.h>
#include "../src/dm_num.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static int i32(const char *s) { int64_t v; return dm_parse_i64(s, &v, INT32_MIN, INT32_MAX); }
static int u32(const char *s) { uint64_t v; return dm_parse_u64(s, &v, UINT32_MAX); }
static int u64(const char *s) { uint64_t v; return dm_parse_u64(s, &v, UINT64_MAX); }

int main(void)
{
	int64_t sv; uint64_t uv;

	/* int32 */
	CHECK(i32("0") == 0 && i32("-1") == 0 && i32("2147483647") == 0 && i32("-2147483648") == 0);
	CHECK(i32("2147483648") != 0);          /* used to wrap to INT32_MIN */
	CHECK(i32("-2147483649") != 0);
	CHECK(i32("") != 0 && i32("abc") != 0 && i32("12x") != 0 && i32("1.5") != 0);
	/* uint32 */
	CHECK(u32("0") == 0 && u32("4294967295") == 0);
	CHECK(u32("4294967296") != 0);          /* used to encode as 0 */
	CHECK(u32("-1") != 0 && u32(" -1") != 0);   /* used to wrap to 0xFFFFFFFF */
	CHECK(u32("") != 0 && u32("7z") != 0);
	/* uint64 */
	CHECK(u64("18446744073709551615") == 0);
	CHECK(u64("18446744073709551616") != 0);
	CHECK(u64("-1") != 0);
	/* values come through intact */
	CHECK(dm_parse_u64("4294967295", &uv, UINT32_MAX) == 0 && uv == 4294967295ULL);
	CHECK(dm_parse_i64("-42", &sv, INT32_MIN, INT32_MAX) == 0 && sv == -42);

	CHECK(!strcmp(dm_rc_class(2001), "SUCCESS") && !strcmp(dm_rc_class(3002), "PROTOCOL_ERROR"));
	CHECK(!strcmp(dm_rc_class(4012), "TRANSIENT_FAILURE") && !strcmp(dm_rc_class(5012), "PERMANENT_FAILURE"));
	CHECK(!strcmp(dm_rc_class(1001), "INFORMATIONAL") && !strcmp(dm_rc_class(0), "UNKNOWN") && !strcmp(dm_rc_class(9999), "UNKNOWN"));

	puts(fails ? "FAILED" : "test_num: all passed");
	return fails != 0;
}

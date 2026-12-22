/* Compile with common/sqlite_lines.c and the SQLite amalgamation. */
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <io.h>
#define O_BINARY_FLAG O_BINARY
#define close _close
#define open _open
#define write _write
#else
#include <unistd.h>
#define O_BINARY_FLAG 0
#endif

#include <sqlite3.h>
#include "../common/sqlite_lines.h"

#define CAP 8192

static uint32_t values[CAP], rng = 1;

static uint32_t
random_number(void)
{
	rng = rng * UINT32_C(1664525) + UINT32_C(1013904223);
	return rng >> 8;
}

static void
check(int rc)
{
	if (rc != SQLITE_OK) {
		fprintf(stderr, "unexpected SQLite status %d: %s\n", rc,
		    sqlite3_errstr(rc));
		exit(EXIT_FAILURE);
	}
}

static void
verify(NVI_LINES *s, uint32_t n)
{
	uint32_t i, value;
	size_t len;

	assert(nvi_lines_count(s) == n);
	assert(nvi_lines_get(s, 0, &value, sizeof(value), &len)
	    == SQLITE_NOTFOUND);
	assert(nvi_lines_get(s, n + 1, &value, sizeof(value), &len)
	    == SQLITE_NOTFOUND);
	for (i = 0; i < n; ++i) {
		check(nvi_lines_get(s, i + 1, &value, sizeof(value), &len));
		assert(len == sizeof(value) && value == values[i]);
	}
}

static void
property_test(const char *path, const char *snapshot)
{
	unsigned char bytes[65536], got[65536];
	NVI_LINES *s, *copy;
	uint32_t n = 0, i, k, value;
	size_t len;
	int fd;

	check(nvi_lines_open(&s, path, 1));
	memset(bytes, 0x9d, sizeof(bytes));
	bytes[2] = 0;
	check(nvi_lines_insert(s, 1, bytes, sizeof(bytes)));
	check(nvi_lines_insert(s, 1, NULL, 0));
	check(nvi_lines_get(s, 1, NULL, 0, &len));
	assert(len == 0);
	assert(nvi_lines_get(s, 2, got, 1, &len) == SQLITE_TOOBIG);
	assert(len == sizeof(bytes));
	check(nvi_lines_get(s, 2, got, sizeof(got), &len));
	assert(len == sizeof(bytes) && memcmp(got, bytes, len) == 0);
	check(nvi_lines_delete(s, 2));
	check(nvi_lines_delete(s, 1));

	/* Force many block splits, then compare mixed edits to a flat array. */
	for (i = 0; i < 2048; ++i) {
		check(nvi_lines_insert(s, i + 1, &i, sizeof(i)));
		values[n++] = i;
	}
	for (i = 0; i < 8000; ++i) {
		value = random_number();
		switch (random_number() % 3) {
		case 0:
			k = random_number() % (n + 1);
			assert(n < CAP);
			memmove(values + k + 1, values + k,
			    (n - k) * sizeof(*values));
			values[k] = value;
			++n;
			check(nvi_lines_insert(s, k + 1, &value, sizeof(value)));
			break;
		case 1:
			k = random_number() % n;
			check(nvi_lines_delete(s, k + 1));
			--n;
			memmove(values + k, values + k + 1,
			    (n - k) * sizeof(*values));
			break;
		case 2:
			k = random_number() % n;
			values[k] = value;
			check(nvi_lines_replace(s, k + 1, &value, sizeof(value)));
			break;
		}
		if (i % 1000 == 0)
			verify(s, n);
	}
	nvi_lines_close(s);
	check(nvi_lines_open(&s, path, 0));
	verify(s, n);
	fd = open(snapshot, O_CREAT | O_EXCL | O_WRONLY, 0600);
	assert(fd >= 0);
	assert(close(fd) == 0);
	check(nvi_lines_snapshot(s, snapshot));
	/* Delete enough lines to remove entire blocks, including the head. */
	while (nvi_lines_count(s) != 0)
		check(nvi_lines_delete(s, 1));
	nvi_lines_close(s);
	check(nvi_lines_open(&s, path, 0));
	verify(s, 0);
	nvi_lines_close(s);
	check(nvi_lines_open(&copy, snapshot, 0));
	verify(copy, n);
	nvi_lines_close(copy);
	puts("mixed edits, binary lines, reopen, and snapshot passed");
}

static void
import_test(const char *path)
{
	static unsigned char input[70004], output[70000];
	NVI_LINES *s;
	size_t len;
	int fd;

	memset(input, 'a', 70000);
	input[20] = 0;
	memcpy(input + 70000, "\n\nx\n", 4);
	fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_BINARY_FLAG, 0600);
	assert(fd >= 0);
	assert(close(fd) == 0);
	check(nvi_lines_open(&s, NULL, 1));
	check(nvi_lines_load(s, path));
	assert(nvi_lines_count(s) == 0);
	nvi_lines_close(s);

	fd = open(path, O_WRONLY | O_BINARY_FLAG, 0600);
	assert(fd >= 0);
	assert(write(fd, input, sizeof(input) - 1) == sizeof(input) - 1);
	assert(close(fd) == 0);
	check(nvi_lines_open(&s, NULL, 1));
	check(nvi_lines_load(s, path));
	assert(nvi_lines_count(s) == 3);
	check(nvi_lines_get(s, 1, output, sizeof(output), &len));
	assert(len == sizeof(output) && memcmp(input, output, len) == 0);
	check(nvi_lines_get(s, 2, NULL, 0, &len));
	assert(len == 0);
	check(nvi_lines_get(s, 3, output, sizeof(output), &len));
	assert(len == 1 && output[0] == 'x');
	nvi_lines_close(s);

	fd = open(path, O_WRONLY | O_BINARY_FLAG | O_TRUNC, 0600);
	assert(fd >= 0);
	assert(write(fd, "a\n", 2) == 2);
	assert(close(fd) == 0);
	check(nvi_lines_open(&s, NULL, 1));
	check(nvi_lines_load(s, path));
	assert(nvi_lines_count(s) == 1);
	nvi_lines_close(s);
	assert(remove(path) == 0);
	puts("empty, binary, long, and unterminated file imports passed");
}

static void
scale_test(uint32_t n)
{
	static const char line[] = "A realistic length for a line in a text file.";
	NVI_LINES *s;
	uint32_t i;
	clock_t start;

	check(nvi_lines_open(&s, NULL, 1));
	start = clock();
	for (i = 0; i < n; ++i)
		check(nvi_lines_insert(s, i + 1, line, sizeof(line) - 1));
	printf("%lu lines: %.3fs to populate; ", (unsigned long)n,
	    (double)(clock() - start) / CLOCKS_PER_SEC);
	start = clock();
	for (i = 0; i < 10000; ++i) {
		check(nvi_lines_insert(s, 10, line, sizeof(line) - 1));
		check(nvi_lines_delete(s, 10));
	}
	printf("%.3fs for 10,000 insert/delete pairs at line 10\n",
	    (double)(clock() - start) / CLOCKS_PER_SEC);
	assert(nvi_lines_count(s) == n);
	nvi_lines_close(s);
}

int
main(int argc, char **argv)
{
	if (argc != 4) {
		fprintf(stderr, "usage: %s new-db-path new-snapshot-path new-input-path\n",
		    argv[0]);
		return 2;
	}
	import_test(argv[3]);
	property_test(argv[1], argv[2]);
	scale_test(100000);
	scale_test(1000000);
	return 0;
}

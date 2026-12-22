/*
 * Ordered SQLite line store. The persistent linked list contains blocks
 * with stable IDs, not absolute line numbers. A treap kept in memory
 * counts lines and blocks in its subtrees, so finding a block by line
 * number does not require a database scan or rewriting its successors.
 */
#include "sqlite_lines.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sqlite3.h>

enum { BLOCK_LINES = 128, FORMAT = 1314277633 };
typedef sqlite3_int64 ID;

typedef struct block {
	struct block *left, *right;
	ID id;
	uint32_t priority, count, lines, blocks;
} BLOCK;

enum { READ, ADD, WRITE, LINK, HEAD, REMOVE, N_STMTS };

struct nvi_lines {
	sqlite3 *db;
	sqlite3_stmt *stmt[N_STMTS];
	BLOCK *root;
	ID cached;
	unsigned char *body;
	size_t size;
	size_t off[BLOCK_LINES + 1];
};

static const char *const sql[N_STMTS] = {
	"SELECT next,n,body FROM nvi_blocks WHERE id=?",
	"INSERT INTO nvi_blocks(next,n,body) VALUES(?,?,?)",
	"UPDATE nvi_blocks SET next=?,n=?,body=? WHERE id=?",
	"UPDATE nvi_blocks SET next=? WHERE id=?",
	"UPDATE nvi_head SET first=?",
	"DELETE FROM nvi_blocks WHERE id=?"
};

static uint32_t
lines(const BLOCK *b)
{
	return b == NULL ? 0 : b->lines;
}

static uint32_t
blocks(const BLOCK *b)
{
	return b == NULL ? 0 : b->blocks;
}

static void
recount(BLOCK *b)
{
	b->blocks = blocks(b->left) + 1 + blocks(b->right);
	b->lines = lines(b->left) + b->count + lines(b->right);
}

static BLOCK *
merge(BLOCK *a, BLOCK *b)
{
	if (a == NULL)
		return b;
	if (b == NULL)
		return a;
	if (a->priority <= b->priority) {
		a->right = merge(a->right, b);
		recount(a);
		return a;
	}
	b->left = merge(a, b->left);
	recount(b);
	return b;
}

/* Split off the first n blocks. */
static void
split(BLOCK *b, uint32_t n, BLOCK **a, BLOCK **c)
{
	if (b == NULL) {
		*a = *c = NULL;
	} else if (n <= blocks(b->left)) {
		split(b->left, n, a, &b->left);
		recount(b);
		*c = b;
	} else {
		split(b->right, n - blocks(b->left) - 1, &b->right, c);
		recount(b);
		*a = b;
	}
}

static BLOCK *
node(ID id, uint32_t count)
{
	BLOCK *b = calloc(1, sizeof(*b));

	if (b != NULL) {
		b->id = id;
		b->count = count;
		sqlite3_randomness(sizeof(b->priority), &b->priority);
		recount(b);
	}
	return b;
}

static BLOCK *
find(BLOCK *b, uint32_t line, uint32_t *index, uint32_t *slot)
{
	*index = 0;
	while (b != NULL) {
		uint32_t before = lines(b->left);
		if (line <= before)
			b = b->left;
		else if (line - before <= b->count) {
			*index += blocks(b->left);
			*slot = line - before - 1;
			return b;
		} else {
			line -= before + b->count;
			*index += blocks(b->left) + 1;
			b = b->right;
		}
	}
	return NULL;
}

/* Index is zero based. Zero is the on-disk end-of-list sentinel, not an ID. */
static ID
block_id(const BLOCK *b, uint32_t index)
{
	while (b != NULL) {
		uint32_t before = blocks(b->left);
		if (index == before)
			return b->id;
		if (index < before)
			b = b->left;
		else {
			index -= before + 1;
			b = b->right;
		}
	}
	return 0;
}

static void
free_tree(BLOCK *b)
{
	if (b != NULL) {
		free_tree(b->left);
		free_tree(b->right);
		free(b);
	}
}

static int
exec_sql(NVI_LINES *s, const char *query)
{
	return sqlite3_exec(s->db, query, NULL, NULL, NULL);
}

static int
scalar(NVI_LINES *s, const char *query, ID *value)
{
	sqlite3_stmt *q = NULL;
	int rc = sqlite3_prepare_v2(s->db, query, -1, &q, NULL);

	if (rc == SQLITE_OK) {
		rc = sqlite3_step(q);
		if (rc == SQLITE_ROW) {
			*value = sqlite3_column_int64(q, 0);
			rc = SQLITE_OK;
		} else if (rc == SQLITE_DONE)
			rc = SQLITE_CORRUPT;
	}
	sqlite3_finalize(q);
	return rc;
}

/* Clear bindings as well as resetting: some statements borrow a BLOB. */
static int
finish(sqlite3_stmt *q, int rc)
{
	sqlite3_reset(q);
	sqlite3_clear_bindings(q);
	return rc;
}

static int
bind_id(sqlite3_stmt *q, int param, ID id, int rc)
{
	return rc == SQLITE_OK ? sqlite3_bind_int64(q, param, id) : rc;
}

static int
store_block(NVI_LINES *s, ID id, ID next, uint32_t n,
    const unsigned char *body, size_t size)
{
	sqlite3_stmt *q = s->stmt[id == 0 ? ADD : WRITE];
	int rc = bind_id(q, 1, next, SQLITE_OK);

	rc = bind_id(q, 2, n, rc);
	if (rc == SQLITE_OK)
		rc = sqlite3_bind_blob64(q, 3, body, size, SQLITE_STATIC);
	if (id != 0)
		rc = bind_id(q, 4, id, rc);
	if (rc == SQLITE_OK)
		rc = sqlite3_step(q);
	return finish(q, rc == SQLITE_DONE ? SQLITE_OK : rc);
}

static int
set_link(NVI_LINES *s, ID prev, ID next)
{
	sqlite3_stmt *q = s->stmt[prev == 0 ? HEAD : LINK];
	int rc = bind_id(q, 1, next, SQLITE_OK);

	if (prev != 0)
		rc = bind_id(q, 2, prev, rc);
	if (rc == SQLITE_OK)
		rc = sqlite3_step(q);
	return finish(q, rc == SQLITE_DONE ? SQLITE_OK : rc);
}

/*
 * Each block is packed as repeated (4-byte little-endian length, bytes).
 * Empty lines and embedded NULs are valid. Decode bytewise for alignment
 * and endian independence, and check lengths before accessing the BLOB.
 */
static uint32_t
get_length(const unsigned char *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
	    (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void
put_length(unsigned char *p, uint32_t len)
{
	unsigned k;
	for (k = 0; k < 4; ++k, len >>= 8)
		p[k] = (unsigned char)len;
}

static int
offsets(const unsigned char *p, size_t size, uint32_t count, size_t *out)
{
	uint32_t i, len;
	size_t at = 0;

	for (i = 0; i < count; ++i) {
		out[i] = at;
		if (size - at < 4)
			return SQLITE_CORRUPT;
		len = get_length(p + at);
		at += 4;
		if (len > size - at)
			return SQLITE_CORRUPT;
		at += len;
	}
	out[count] = at;
	return at == size ? SQLITE_OK : SQLITE_CORRUPT;
}

static int
load_block(NVI_LINES *s, BLOCK *b)
{
	sqlite3_stmt *q = s->stmt[READ];
	unsigned char *p;
	int rc, len;

	if (s->cached == b->id)
		return SQLITE_OK;
	rc = bind_id(q, 1, b->id, SQLITE_OK);
	if (rc == SQLITE_OK)
		rc = sqlite3_step(q);
	if (rc != SQLITE_ROW)
		return finish(q, rc == SQLITE_DONE ? SQLITE_CORRUPT : rc);
	len = sqlite3_column_bytes(q, 2);
	if (len < 4 || sqlite3_column_int64(q, 1) != b->count ||
	    sqlite3_column_type(q, 2) != SQLITE_BLOB)
		return finish(q, SQLITE_CORRUPT);
	p = realloc(s->body, (size_t)len);
	if (p == NULL)
		return finish(q, SQLITE_NOMEM);
	s->body = p;
	s->cached = 0;
	memcpy(p, sqlite3_column_blob(q, 2), (size_t)len);
	s->size = (size_t)len;
	rc = offsets(p, s->size, b->count, s->off);
	if (rc != SQLITE_OK)
		return finish(q, rc);
	s->cached = b->id;
	return finish(q, SQLITE_OK);
}

int
nvi_lines_open(NVI_LINES **out, const char *path, int create)
{
	NVI_LINES *s;
	sqlite3_stmt *q;
	ID version, id, next, n, remaining;
	int i, rc;

	*out = NULL;
	s = calloc(1, sizeof(*s));
	if (s == NULL)
		return SQLITE_NOMEM;
	rc = sqlite3_open_v2(path == NULL ? ":memory:" : path, &s->db,
	    SQLITE_OPEN_READWRITE | (create ? SQLITE_OPEN_CREATE : 0), NULL);
	if (rc != SQLITE_OK)
		goto err;
	rc = scalar(s, "PRAGMA user_version", &version);
	if (rc != SQLITE_OK)
		goto err;
	if (version == 0 && create) {
		rc = exec_sql(s,
		    "BEGIN;"
		    "CREATE TABLE nvi_head(first INTEGER NOT NULL);"
		    "INSERT INTO nvi_head VALUES(0);"
		    "CREATE TABLE nvi_blocks(id INTEGER PRIMARY KEY,"
		    "next INTEGER NOT NULL,n INTEGER NOT NULL,body BLOB NOT NULL);"
		    "PRAGMA user_version=1314277633;"
		    "COMMIT;");
		if (rc != SQLITE_OK)
			goto err;
	} else if (version != FORMAT || create) {
		rc = SQLITE_NOTADB;
		goto err;
	}
	for (i = 0; i < N_STMTS; ++i) {
		rc = sqlite3_prepare_v2(s->db, sql[i], -1, &s->stmt[i], NULL);
		if (rc != SQLITE_OK)
			goto err;
	}
	rc = scalar(s, "SELECT first FROM nvi_head", &id);
	if (rc == SQLITE_OK)
		rc = scalar(s, "SELECT count(*) FROM nvi_blocks", &remaining);
	if (rc != SQLITE_OK)
		goto err;
	q = s->stmt[READ];
	while (id != 0 && remaining > 0) {
		BLOCK *b;
		rc = bind_id(q, 1, id, SQLITE_OK);
		if (rc == SQLITE_OK)
			rc = sqlite3_step(q);
		if (rc != SQLITE_ROW) {
			rc = rc == SQLITE_DONE ? SQLITE_CORRUPT : rc;
			goto err;
		}
		next = sqlite3_column_int64(q, 0);
		n = sqlite3_column_int64(q, 1);
		finish(q, SQLITE_OK);
		if (id < 0 || n <= 0 || n > BLOCK_LINES ||
		    n > UINT32_MAX - lines(s->root)) {
			rc = SQLITE_CORRUPT;
			goto err;
		}
		b = node(id, (uint32_t)n);
		if (b == NULL) {
			rc = SQLITE_NOMEM;
			goto err;
		}
		s->root = merge(s->root, b);
		id = next;
		--remaining;
	}
	if (id != 0 || remaining != 0) {
		rc = SQLITE_CORRUPT;
		goto err;
	}
	*out = s;
	return SQLITE_OK;

err:
	nvi_lines_close(s);
	return rc;
}

void
nvi_lines_close(NVI_LINES *s)
{
	int i;

	if (s != NULL) {
		for (i = 0; i < N_STMTS; ++i)
			sqlite3_finalize(s->stmt[i]);
		sqlite3_close(s->db);
		free_tree(s->root);
		free(s->body);
		free(s);
	}
}

uint32_t
nvi_lines_count(const NVI_LINES *s)
{
	return lines(s->root);
}

static int
import_block(NVI_LINES *s, ID *prev, const unsigned char *body,
    size_t size, uint32_t count)
{
	BLOCK *b = node(0, count);
	int rc;

	if (b == NULL)
		return SQLITE_NOMEM;
	rc = store_block(s, 0, 0, count, body, size);
	if (rc == SQLITE_OK) {
		b->id = sqlite3_last_insert_rowid(s->db);
		rc = set_link(s, *prev, b->id);
	}
	if (rc != SQLITE_OK)
		free(b);
	else {
		*prev = b->id;
		s->root = merge(s->root, b);
	}
	return rc;
}

int
nvi_lines_load(NVI_LINES *s, const char *source)
{
	unsigned char input[32768], *body = NULL, *p, *nl, *tmp;
	size_t got, to_copy, cap = 0, size = 0, start = 0, wanted, alloc;
	uint32_t count = 0;
	uint64_t total = 0;
	ID prev = 0;
	FILE *fp;
	int rc;

	if (s->root != NULL)
		return SQLITE_MISUSE;
	if ((fp = fopen(source, "rb")) == NULL)
		return SQLITE_CANTOPEN;
	rc = exec_sql(s, "BEGIN");
	if (rc != SQLITE_OK)
		goto close_input;
	while ((got = fread(input, 1, sizeof(input), fp)) != 0) {
		for (p = input; p < input + got; ) {
			nl = memchr(p, '\n', (size_t)(input + got - p));
			to_copy = (size_t)((nl == NULL ? input + got : nl) - p);
			if (to_copy > INT_MAX - size - 4 ||
			    (wanted = size + to_copy + (size == start ? 4 : 0))
			    > INT_MAX - 4) {
				rc = SQLITE_TOOBIG;
				goto rollback;
			}
			if (wanted > cap) {
				alloc = cap < sizeof(input) ? sizeof(input) : cap;
				while (alloc < wanted)
					alloc *= 2;
				tmp = realloc(body, alloc);
				if (tmp == NULL) {
					rc = SQLITE_NOMEM;
					goto rollback;
				}
				body = tmp;
				cap = alloc;
			}
			if (size == start)
				size += 4;
			memcpy(body + size, p, to_copy);
			size += to_copy;
			p += to_copy;
			if (nl == NULL)
				continue;
			++p;
			if (++total > UINT32_MAX) {
				rc = SQLITE_FULL;
				goto rollback;
			}
			put_length(body + start, (uint32_t)(size - start - 4));
			start = size;
			if (++count == BLOCK_LINES || size >= sizeof(input)) {
				rc = import_block(s, &prev, body, size, count);
				if (rc != SQLITE_OK)
					goto rollback;
				start = size = count = 0;
			}
		}
	}
	if (ferror(fp)) {
		rc = SQLITE_IOERR_READ;
		goto rollback;
	}
	if (start != size) {
		if (++total > UINT32_MAX) {
			rc = SQLITE_FULL;
			goto rollback;
		}
		put_length(body + start, (uint32_t)(size - start - 4));
		++count;
	}
	if (count != 0)
		rc = import_block(s, &prev, body, size, count);
	if (rc == SQLITE_OK)
		rc = exec_sql(s, "COMMIT");
rollback:
	if (rc != SQLITE_OK) {
		exec_sql(s, "ROLLBACK");
		free_tree(s->root);
		s->root = NULL;
	}
	free(body);
close_input:
	fclose(fp);
	return rc;
}

int
nvi_lines_get(NVI_LINES *s, uint32_t line, void *dst, size_t cap, size_t *len)
{
	uint32_t index, slot;
	BLOCK *b;
	int rc;

	if (line == 0 || (b = find(s->root, line, &index, &slot)) == NULL)
		return SQLITE_NOTFOUND;
	rc = load_block(s, b);
	if (rc != SQLITE_OK)
		return rc;
	*len = s->off[slot + 1] - s->off[slot] - 4;
	if (*len > cap)
		return SQLITE_TOOBIG;
	if (*len != 0)
		memcpy(dst, s->body + s->off[slot] + 4, *len);
	return SQLITE_OK;
}

enum edit { INSERT, REPLACE, DELETE };

static int
edit(NVI_LINES *s, enum edit op, uint32_t line, const void *data, size_t len)
{
	BLOCK *b = NULL, *extra = NULL, *a, *c, *mid;
	ID next, id;
	uint32_t index = 0, slot = 0, total = lines(s->root), n;
	size_t oldsize = 0, at = 0, end = 0, size;
	size_t add = 0, cut = 0;
	unsigned char *p = NULL;
	int rc;

	if (line == 0 || (line > total &&
	    !(op == INSERT && line - 1 == total)))
		return SQLITE_NOTFOUND;
	if (op == INSERT && total == UINT32_MAX)
		return SQLITE_FULL;
	if (op != DELETE) {
		if (len > INT_MAX - 4)
			return SQLITE_TOOBIG;
		add = len + 4;
	}
	if (total != 0) {
		b = find(s->root, line > total ? total : line, &index, &slot);
		if (line > total)
			++slot;
		rc = load_block(s, b);
		if (rc != SQLITE_OK)
			return rc;
		oldsize = s->size;
		at = s->off[slot];
		end = s->off[slot + (op != INSERT)];
	}
	n = b == NULL ? 0 : b->count;
	if (op == INSERT)
		++n;
	else if (op == DELETE)
		--n;
	if (oldsize - (end - at) > INT_MAX - add)
		return SQLITE_TOOBIG;
	size = oldsize - (end - at) + add;
	if (n != 0) {
		p = malloc(size);
		if (p == NULL)
			return SQLITE_NOMEM;
		if (at != 0)
			memcpy(p, s->body, at);
		if (add != 0) {
			put_length(p + at, (uint32_t)len);
			if (len != 0)
				memcpy(p + at + 4, data, len);
		}
		if (oldsize != end)
			memcpy(p + at + add, s->body + end, oldsize - end);
	}
	if (b == NULL || n > BLOCK_LINES) {
		extra = node(0, 1);
		if (extra == NULL) {
			free(p);
			return SQLITE_NOMEM;
		}
	}
	rc = exec_sql(s, "SAVEPOINT nvi_edit");
	if (rc != SQLITE_OK)
		goto done;
	next = block_id(s->root, index + 1);
	if (n == 0) {
		sqlite3_stmt *q = s->stmt[REMOVE];
		rc = set_link(s, index ? block_id(s->root, index - 1) : 0, next);
		if (rc == SQLITE_OK)
			rc = bind_id(q, 1, b->id, SQLITE_OK);
		if (rc == SQLITE_OK)
			rc = sqlite3_step(q);
		rc = finish(q, rc == SQLITE_DONE ? SQLITE_OK : rc);
	} else if (b == NULL) {
		rc = store_block(s, 0, 0, 1, p, size);
		if (rc == SQLITE_OK) {
			extra->id = sqlite3_last_insert_rowid(s->db);
			rc = set_link(s, 0, extra->id);
		}
	} else if (n > BLOCK_LINES) {
		uint32_t keep = n / 2;
		uint32_t i;
		/* For append-heavy loads leave the preceding block full. */
		if (slot == b->count && next == 0)
			keep = BLOCK_LINES;
		for (i = 0; i < keep; ++i)
			cut += 4 + get_length(p + cut);
		rc = store_block(s, 0, next, n - keep, p + cut, size - cut);
		if (rc == SQLITE_OK) {
			id = sqlite3_last_insert_rowid(s->db);
			extra->id = id;
			extra->count = n - keep;
			recount(extra);
			rc = store_block(s, b->id, id, keep, p, cut);
			n = keep;
		}
	} else
		rc = store_block(s, b->id, next, n, p, size);
	if (rc == SQLITE_OK)
		rc = exec_sql(s, "RELEASE nvi_edit");
	if (rc != SQLITE_OK) {
		exec_sql(s, "ROLLBACK TO nvi_edit");
		exec_sql(s, "RELEASE nvi_edit");
		goto done;
	}

	/* The fallible SQL changes succeeded; now update the in-memory rank. */
	s->cached = 0;
	if (b == NULL) {
		s->root = extra;
		extra = NULL;
	} else if (n != b->count || extra != NULL) {
		split(s->root, index, &a, &c);
		split(c, 1, &mid, &c);
		if (n == 0) {
			free(mid);
			mid = NULL;
		} else {
			mid->count = n;
			recount(mid);
		}
		s->root = merge(merge(a, merge(mid, extra)), c);
		extra = NULL;
	}
done:
	free(extra);
	free(p);
	return rc;
}

int
nvi_lines_insert(NVI_LINES *s, uint32_t line, const void *data, size_t len)
{
	return edit(s, INSERT, line, data, len);
}

int
nvi_lines_replace(NVI_LINES *s, uint32_t line, const void *data, size_t len)
{
	return edit(s, REPLACE, line, data, len);
}

int
nvi_lines_delete(NVI_LINES *s, uint32_t line)
{
	return edit(s, DELETE, line, NULL, 0);
}

int
nvi_lines_snapshot(NVI_LINES *s, const char *path)
{
	sqlite3 *dest = NULL;
	sqlite3_backup *backup;
	int rc, tail;

	rc = sqlite3_open_v2(path, &dest, SQLITE_OPEN_READWRITE, NULL);
	if (rc == SQLITE_OK) {
		backup = sqlite3_backup_init(dest, "main", s->db, "main");
		if (backup == NULL)
			rc = sqlite3_errcode(dest);
		else {
			rc = sqlite3_backup_step(backup, -1);
			tail = sqlite3_backup_finish(backup);
			if (rc == SQLITE_DONE)
				rc = tail;
		}
	}
	sqlite3_close(dest);
	return rc;
}

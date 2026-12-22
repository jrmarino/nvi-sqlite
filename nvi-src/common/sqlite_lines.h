/* SQLite-backed ordered, one-based sequence of binary lines. */
#ifndef NVI_SQLITE_LINES_H
#define NVI_SQLITE_LINES_H

#include <stddef.h>
#include <stdint.h>

typedef struct nvi_lines NVI_LINES;

/* An existing, empty file is allowed when create is set. NULL means memory. */
int nvi_lines_open(NVI_LINES **, const char *path, int create);
void nvi_lines_close(NVI_LINES *);
/* Import a newline-delimited text file into a new, empty store. */
int nvi_lines_load(NVI_LINES *, const char *);
uint32_t nvi_lines_count(const NVI_LINES *);
/* get reports SQLITE_TOOBIG and the required size when space is short. */
int nvi_lines_get(NVI_LINES *, uint32_t, void *, size_t, size_t *);
int nvi_lines_insert(NVI_LINES *, uint32_t, const void *, size_t);
int nvi_lines_replace(NVI_LINES *, uint32_t, const void *, size_t);
int nvi_lines_delete(NVI_LINES *, uint32_t);
int nvi_lines_snapshot(NVI_LINES *, const char *);

#endif

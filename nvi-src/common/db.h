/* nvi line numbers are one-based 32-bit record positions. */
#ifndef NVI_DB_H
#define NVI_DB_H
#include <sqlite3.h>
#include "sqlite_lines.h"
typedef uint32_t db_recno_t;
#define DB_MAX_RECORDS UINT32_MAX
#endif

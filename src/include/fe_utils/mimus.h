/* Copyright (c) 2026, PGSTY PTE. LTD. */
#ifndef FE_UTILS_MIMUS_H
#define FE_UTILS_MIMUS_H

#include "libpq-fe.h"

extern bool mimus_tde_required(const char *argv0, const char *dir);
extern bool mimus_wal_requires_tde(PGconn *conn, bool encrypting);
extern bool mimus_rewind_source_requires_tde(PGconn *conn, bool target_tde);
extern pg_noreturn void mimus_exec_tde(const char *tool, int argc, char **argv,
									   const char *extra);
extern bool mimus_tde_guard(const char *argv0, const char *dir,
							bool writing, const char *alternative);

#endif

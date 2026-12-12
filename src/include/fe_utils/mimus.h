/* Copyright (c) 2026, PGSTY PTE. LTD. */
#ifndef FE_UTILS_MIMUS_H
#define FE_UTILS_MIMUS_H

/* Offline tools include this header without libpq's include directory. */
struct pg_conn;

extern bool mimus_tde_required(const char *argv0, const char *dir);
extern bool mimus_wal_requires_tde(struct pg_conn *conn, bool encrypting);
extern bool mimus_rewind_source_requires_tde(struct pg_conn *conn, bool target_tde);
extern pg_noreturn void mimus_exec_tde(const char *tool, int argc, char **argv,
									   const char *extra);
extern bool mimus_tde_guard(const char *argv0, const char *dir,
							bool writing, const char *alternative);

#endif

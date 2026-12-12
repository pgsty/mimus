/* Check the cluster's declared requirements before an offline operation.
 * Copyright (c) 2026, PGSTY PTE. LTD.
 */
#include "postgres_fe.h"

#include <unistd.h>

#include "common/logging.h"
#include "common/string.h"
#include "fe_utils/mimus.h"
#include "fe_utils/string_utils.h"
#include "libpq-fe.h"
#include "utils/mimus.h"

/*
 * The generated auto.conf has one assignment per line. Ordinary tools can
 * work on ordinary clusters without a server binary. If a declaration or a
 * configuration include is present, let the matching server's config lexer
 * interpret quoting, comments and includes exactly as it does at startup.
 */
static bool
has_feature_directive(const char *dir)
{
	char	   *path = psprintf("%s/postgresql.auto.conf", dir);
	FILE	   *file = fopen(path, "r");
	bool		found;

	if (!file)
	{
		if (errno != ENOENT)
			pg_fatal("could not open file \"%s\": %m", path);
		pfree(path);
		return false;
	}
	found = MimusConfigHasDirective(file);
	if (ferror(file))
		pg_fatal("could not read file \"%s\": %m", path);
	fclose(file);
	pfree(path);
	return found;
}

bool
mimus_tde_required(const char *argv0, const char *dir)
{
	char		postgres[MAXPGPATH];
	PQExpBufferData cmd;
	FILE	   *pipe;
	char	   *line;
	char	   *token;
	char	   *saveptr;
	int			files = mimus_tde_key_files(dir);
	bool		tde = files > 0;

	if (files < 0)
		pg_fatal("could not inspect TDE metadata in directory \"%s/pg_tde\": %m", dir);
	if (!tde && !has_feature_directive(dir))
		return false;
	if (find_other_exec(argv0, "postgres", PG_BACKEND_VERSIONSTR, postgres) != 0)
		pg_fatal("could not find the matching postgres to read the cluster requirements in \"%s\"", dir);
	initPQExpBuffer(&cmd);
	appendShellString(&cmd, postgres);
	appendPQExpBufferStr(&cmd, " --describe-mimus-features ");
	appendShellString(&cmd, dir);
	if (PQExpBufferDataBroken(cmd))
		pg_fatal("out of memory");
	pipe = popen(cmd.data, "r");
	if (!pipe)
		pg_fatal("could not run postgres to read cluster requirements: %m");
	line = pg_get_line(pipe, NULL);
	if (pclose_check(pipe) != 0 || !line)
		pg_fatal("could not read cluster requirements in \"%s\"", dir);
	termPQExpBuffer(&cmd);
	for (token = strtok_r(line, ",\r\n", &saveptr); token;
		 token = strtok_r(NULL, ",\r\n", &saveptr))
		if (strcmp(token, "tde") == 0)
			tde = true;
	pfree(line);
	return tde;
}

bool
mimus_tde_guard(const char *argv0, const char *dir, bool writing,
				const char *alternative)
{
	bool		tde = mimus_tde_required(argv0, dir);

	if (tde)
	{
		if (writing)
		{
			pg_log_error("refusing to modify a cluster requiring TDE in \"%s\"", dir);
			pg_log_error_hint("%s", alternative);
			exit(1);
		}
		pg_log_warning("cluster in \"%s\" requires TDE; encrypted contents need TDE-aware verification", dir);
	}
	return tde;
}

/* Undefined configuration parameter on a replication connection. */
static bool
unknown_parameter(PGresult *res)
{
	const char *code = PQresultErrorField(res, PG_DIAG_SQLSTATE);

	return PQresultStatus(res) == PGRES_FATAL_ERROR && code &&
		strcmp(code, "42704") == 0;
}

/* Keep ordinary PostgreSQL sources working. An older TDE server cannot
 * prove that an earlier range of WAL was unencrypted. */
bool
mimus_wal_requires_tde(PGconn *conn, bool encrypting)
{
	PGresult   *res;
	bool		required;

	if (PQserverVersion(conn) < 100000)	/* replication SHOW since PG10 */
		return false;
	res = PQexec(conn, "SHOW mimus_wal_requires_tde");
	if (unknown_parameter(res))
	{
		PQclear(res);
		res = PQexec(conn, "SHOW pg_tde.wal_encrypt");
		if (unknown_parameter(res))
		{
			PQclear(res);
			return false;
		}
		if (PQresultStatus(res) == PGRES_TUPLES_OK)
		{
			PQclear(res);
			if (encrypting)
				return true;	/* The caller has already committed to -E. */
			pg_fatal("cannot determine WAL encryption history; use pg_tde_basebackup -E with the appropriate keys");
		}
	}
	if (PQresultStatus(res) != PGRES_TUPLES_OK || PQntuples(res) != 1 ||
		PQnfields(res) != 1 || PQgetisnull(res, 0, 0))
		pg_fatal("could not determine source WAL encryption: %s", PQerrorMessage(conn));
	required = strcmp(PQgetvalue(res, 0, 0), "on") == 0;
	if (!required && strcmp(PQgetvalue(res, 0, 0), "off") != 0)
		pg_fatal("invalid source WAL encryption state");
	PQclear(res);
	return required;
}

/* Call only after securing search_path, on the connection used for rewind.
 * A live preloaded source can begin using TDE after this check. */
bool
mimus_rewind_source_requires_tde(PGconn *conn, bool target_tde)
{
	PGresult   *res;
	bool		required;
	bool		loaded;
	bool		files;

	res = PQexec(conn,
				 "SELECT COALESCE('tde' = ANY (string_to_array("
				 "current_setting('mimus_required_features', true), ',')), false) "
				 "OR COALESCE(current_setting('mimus_wal_requires_tde', true) = 'on', false), "
				 "EXISTS (SELECT FROM pg_settings WHERE name = 'pg_tde.wal_encrypt' AND vartype = 'bool'), "
				 "EXISTS (SELECT FROM pg_ls_dir('pg_tde', true, false) AS f(name) "
				 "WHERE name ~ '^(wal_keys|-?[0-9]+_(keys|providers))$')");
	if (PQresultStatus(res) != PGRES_TUPLES_OK || PQntuples(res) != 1 ||
		PQnfields(res) != 3)
		pg_fatal("could not inspect TDE on rewind source: %s", PQerrorMessage(conn));
	required = strcmp(PQgetvalue(res, 0, 0), "t") == 0;
	loaded = strcmp(PQgetvalue(res, 0, 1), "t") == 0;
	files = strcmp(PQgetvalue(res, 0, 2), "t") == 0;
	PQclear(res);

	if (!target_tde && (required || files))
		pg_fatal("cannot rewind from a live source with TDE metadata into an ordinary target");
	if (target_tde && (!files || !loaded))
		pg_fatal("incompatible or incomplete TDE metadata on rewind source and target");

	/* Even without keys yet, a preloaded source can activate TDE online. */
	return loaded;
}

/* Match the companion's own version banner. In particular a symlink back to
 * the standard binary must never recurse. Do not retry or search PATH for another companion. */
void
mimus_exec_tde(const char *tool, int argc, char **argv, const char *extra)
{
	char		path[MAXPGPATH];
	char	   *banner = psprintf("%s (PostgreSQL) " PG_VERSION "\n", tool);
	char	  **args = pg_malloc0_array(char *, argc + 2);
	int			i = 0;

	if (find_other_exec(argv[0], tool, banner, path) != 0)
	{
		pg_log_error("could not find matching %s", tool);
		pg_log_error_hint("Install the matching Mimus pg_tde package for TDE operations.");
		exit(1);
	}
	args[i++] = path;
	if (extra)
		args[i++] = unconstify(char *, extra);
	memcpy(args + i, argv + 1, sizeof(char *) * (argc - 1));
	pg_log_info("using %s%s%s", tool, extra ? " " : "", extra ? extra : "");
	execv(path, args);
	pg_fatal("could not run %s: %m", path);
}

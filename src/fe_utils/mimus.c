/* Check the cluster's declared requirements before an offline operation.
 * Copyright (c) 2026, PGSTY PTE. LTD.
 */
#include "postgres_fe.h"

#include "common/logging.h"
#include "common/string.h"
#include "fe_utils/mimus.h"
#include "fe_utils/string_utils.h"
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
mimus_tde_guard(const char *argv0, const char *dir, bool writing,
				const char *alternative)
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

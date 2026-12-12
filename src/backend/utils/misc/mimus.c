/* Mimus feature checks. Copyright (c) 2026, PGSTY PTE. LTD. */
#include "postgres.h"

#include "guc_internal.h"
#include "miscadmin.h"
#include "storage/fd.h"
#include "utils/conffiles.h"
#include "utils/mimus.h"
#include "utils/varlena.h"

unsigned
MimusExtensionFeature(const char *name)
{
	if (strcmp(name, "pg_tde") == 0)
		return MIMUS_TDE;
	if (strcmp(name, "pg_mysql") == 0)
		return MIMUS_MYSQL;
	if (strcmp(name, "babelfishpg_money") == 0 ||
		strcmp(name, "babelfishpg_common") == 0 ||
		strcmp(name, "babelfishpg_tsql") == 0 ||
		strcmp(name, "babelfishpg_tds") == 0)
		return MIMUS_BABELFISH;
	return 0;
}

static unsigned
MimusStartupDependencies(void)
{
	return 0;
}

static unsigned
MimusAvailableFeatures(bool ready)
{
	return 0;
}

/* Read the same syntax that the server uses, including PostgreSQL quoting. */
static void
parse_auto_conf(ConfigVariable **head, ConfigVariable **tail, bool resetall)
{
	char		path[MAXPGPATH];
	FILE	   *file;

	snprintf(path, sizeof(path), "%s/%s", DataDir, PG_AUTOCONF_FILENAME);
	file = AllocateFile(path, "r");
	if (file == NULL)
	{
		if (errno == ENOENT)
			return;
		ereport(ERROR, (errcode_for_file_access(),
						errmsg("could not open file \"%s\": %m", path)));
	}
	if (!resetall || MimusConfigHasDirective(file))
	{
		if (resetall && fseek(file, 0, SEEK_SET) != 0)
			ereport(ERROR, (errcode_for_file_access(),
							errmsg("could not seek file \"%s\": %m", path)));
		if (!ParseConfigFp(file, path, CONF_FILE_START_DEPTH, LOG, head, tail))
			ereport(ERROR, (errcode(ERRCODE_CONFIG_FILE_ERROR),
							errmsg("could not parse contents of file \"%s\"", path)));
	}
	if (ferror(file))
		ereport(ERROR, (errcode_for_file_access(),
						errmsg("could not read file \"%s\": %m", path)));
	FreeFile(file);
}

static const char *
feature_list(unsigned mask)
{
	/* These strings are also returned by the GUC show hook. */
	static const char *const values[] = {
		"", "tde", "mysql", "tde,mysql",
		"babelfish", "tde,babelfish", "mysql,babelfish", "tde,mysql,babelfish"
	};

	Assert(mask < lengthof(values));
	return values[mask];
}

static unsigned
parse_features(const char *setting)
{
	unsigned	mask = 0;
	char	   *value = pstrdup(setting);
	List	   *names;

	if (!SplitGUCList(value, ',', &names) || names == NIL)
		ereport(ERROR, (errcode(ERRCODE_CONFIG_FILE_ERROR),
						errmsg("invalid %s in %s", MIMUS_FEATURE_GUC, PG_AUTOCONF_FILENAME)));
	foreach_ptr(char, name, names)
	{
		if (strcmp(name, "tde") == 0)
			mask |= MIMUS_TDE;
		else if (strcmp(name, "mysql") == 0)
			mask |= MIMUS_MYSQL;
		else if (strcmp(name, "babelfish") == 0)
			mask |= MIMUS_BABELFISH;
		else
			ereport(ERROR, (errcode(ERRCODE_CONFIG_FILE_ERROR),
							errmsg("cluster requires unknown feature \"%s\"", name)));
	}
	list_free(names);
	pfree(value);
	return mask;
}

/*
 * Read the on-disk overrides. For a named ALTER SYSTEM, return the existing
 * marker verbatim. Other callers collect the feature bits in *features and
 * receive their canonical value. Writers serialize access to auto.conf.
 */
const char *
MimusReadAutoConf(ConfigVariable **head, ConfigVariable **tail,
				  bool resetall, unsigned *features)
{
	parse_auto_conf(head, tail, resetall);
	for (ConfigVariable *item = *head; item; item = item->next)
	{
		if (guc_name_compare(item->name, MIMUS_FEATURE_GUC) != 0)
			continue;
		if (features == NULL)
			return item->value;
		*features |= parse_features(item->value);
	}
	if (resetall)
	{
		FreeConfigVariables(*head);
		*head = *tail = NULL;
	}
	return features && *features ? feature_list(*features) : NULL;
}

unsigned
MimusRequiredFeatures(void)
{
	ConfigVariable *head = NULL;
	ConfigVariable *tail = NULL;
	unsigned	mask = 0;

	if (DataDir == NULL)
		return 0;
	MimusReadAutoConf(&head, &tail, false, &mask);
	FreeConfigVariables(head);
	return mask;
}

const char *
show_mimus_required_features(void)
{
	return feature_list(MimusRequiredFeatures());
}

void
MimusCheckFeatures(unsigned required, bool ready)
{
	unsigned	missing;

	if (!required)
		return;
	missing = required & ~MimusAvailableFeatures(ready);
	if (missing)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("cluster requires unavailable feature(s): %s", feature_list(missing)),
				 errdetail("Data directory: %s", DataDir)));
}

/* No backends can change the file between the two startup checks. */
unsigned
MimusPrepareStartup(void)
{
	unsigned	activate = MimusStartupDependencies();
	unsigned	required = MimusRequiredFeatures() | activate;

	MimusCheckFeatures(required, false);
	if (activate)
		MimusRequireFeatures(activate, true);
	return required;
}

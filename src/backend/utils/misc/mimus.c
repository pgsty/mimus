/* Mimus feature checks. Copyright (c) 2026, PGSTY PTE. LTD. */
#include "postgres.h"

#include <sys/stat.h>

#include "access/xlog_internal.h"
#include "access/xlog_smgr.h"
#include "fmgr.h"
#include "guc_internal.h"
#include "miscadmin.h"
#include "postmaster/bbf_protocol.h"
#include "postmaster/protocol_extension.h"
#include "storage/fd.h"
#include "storage/smgr.h"
#include "tcop/utility.h"
#include "utils/conffiles.h"
#include "utils/guc_tables.h"
#include "utils/mimus.h"
#include "utils/pg_locale.h"
#include "utils/varlena.h"

unsigned
MimusExtensionFeature(const char *name)
{
	if (strcmp(name, "spock") == 0)
		return MIMUS_SPOCK;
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
	struct config_generic *guc = find_option("pg_tde.wal_encrypt", false, true, DEBUG5);

	if (guc && guc->vartype == PGC_BOOL && *guc->_bool.variable)
		return MIMUS_TDE;
	return 0;
}

/* Percona creates wal_keys when the first encrypted WAL range starts.
 * After encryption is turned off, a backup can still span that range. */
const char *
show_mimus_wal_requires_tde(void)
{
	struct stat st;
	char		path[MAXPGPATH];

	if (DataDir == NULL)
		return "off";
	if (MimusStartupDependencies() & MIMUS_TDE)
		return "on";
	snprintf(path, sizeof(path), "%s/pg_tde/wal_keys", DataDir);
	if (stat(path, &st) == 0)
		return "on";
	if (errno != ENOENT)
		ereport(ERROR, (errcode_for_file_access(),
						errmsg("could not stat file \"%s\": %m", path)));
	return "off";
}

static unsigned
MimusAvailableFeatures(bool ready)
{
	/* Spock CommitTs redo is built in, including during archive recovery. */
	unsigned	features = MIMUS_SPOCK;

	/* Percona installs relation and redo methods at preload, WAL at shmem startup. */
	if (RmgrIdExists(MIMUS_TDE_RMGR_ID) &&
		strcmp(RmgrTable[MIMUS_TDE_RMGR_ID].rm_name, "pg_tde") == 0 &&
		SmgrIsSelected("tde") && (!ready || XLogHasCustomSmgr()))
		features |= MIMUS_TDE;

	for (int i = 1; i <= NumProtocolExtensions(); i++)
	{
		const ProtocolExtensionConfig *protocol = GetProtocolExtension(i);

		if (protocol && strcmp(protocol->name, "mysql") == 0 &&
			protocol->foreign_key_checks && pg_locale_create_hook && mysql_collation_version_hook)
			features |= MIMUS_MYSQL;
	}

	/* The TDS library uses PG_MODULE_MAGIC without a module name. */
	if (listen_init_hook)
	{
		for (DynamicFileList *lib = get_first_loaded_module(); lib; lib = get_next_loaded_module(lib))
		{
			const char *path;
			const char *name;
			const char *version;
			const char *sep;

			get_loaded_module_details(lib, &path, &name, &version);
			sep = last_dir_separator(path);
			if (strcmp(sep ? sep + 1 : path, "babelfishpg_tds" DLSUFFIX) == 0)
				features |= MIMUS_BABELFISH;
		}
	}
	return features;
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

const char *
MimusFeatureList(unsigned mask)
{
	/* These strings are also returned by the GUC show hook. */
	static const char *const values[] = {
		"", "tde", "mysql", "tde,mysql",
		"babelfish", "tde,babelfish", "mysql,babelfish", "tde,mysql,babelfish",
		"spock", "tde,spock", "mysql,spock", "tde,mysql,spock",
		"babelfish,spock", "tde,babelfish,spock", "mysql,babelfish,spock",
		"tde,mysql,babelfish,spock"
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
		else if (strcmp(name, "spock") == 0)
			mask |= MIMUS_SPOCK;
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
	return features && *features ? MimusFeatureList(*features) : NULL;
}

static unsigned
read_declared_features(void)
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

/* Older standby and backup directories may predate marker propagation. */
static unsigned
physical_dependencies(void)
{
	int			found;

	if (!DataDir)
		return 0;
	found = mimus_tde_key_files(DataDir);
	if (found < 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not inspect TDE metadata in directory \"%s/pg_tde\": %m", DataDir)));
	return found ? MIMUS_TDE : 0;
}

unsigned
MimusRequiredFeatures(void)
{
	return read_declared_features() | physical_dependencies();
}

const char *
show_mimus_required_features(void)
{
	return MimusFeatureList(MimusRequiredFeatures());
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
				 errmsg("cluster requires unavailable feature(s): %s", MimusFeatureList(missing)),
				 errdetail("Data directory: %s", DataDir)));
}

/* No backends can change the file between the two startup checks. */
unsigned
MimusPrepareStartup(void)
{
	unsigned	activate = MimusStartupDependencies() | physical_dependencies();
	unsigned	declared = read_declared_features();
	unsigned	required = declared | activate;

	/* A pre-audit pg_tde installs its resource manager but relies on SQL
	 * event triggers for storage policy. Reject the pair before shmem init. */
	if (RmgrIdExists(MIMUS_TDE_RMGR_ID) &&
		strcmp(RmgrTable[MIMUS_TDE_RMGR_ID].rm_name, "pg_tde") == 0 &&
		tde_storage_ddl_hook == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("pg_tde does not provide the required storage DDL hook"),
				 errhint("Install pg_tde built for this Mimus kernel.")));

	MimusCheckFeatures(required, false);
	if (activate & ~declared)
		MimusRequireFeatures(activate, true);
	return required;
}

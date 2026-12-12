/* Mimus physical feature detection. Copyright (c) 2026, PGSTY PTE. LTD. */
#ifdef FRONTEND
#include "postgres_fe.h"
#else
#include "postgres.h"
#endif

#include <dirent.h>
#include <sys/stat.h>

#include "utils/mimus.h"

/* pg_tde formats its database OID with %d. Preload alone creates only a
 * version file. A key map or provider file also protects unmarked old data. */
bool
mimus_tde_metadata_name(const char *name)
{
	const char *p = name;

	if (strcmp(name, "wal_keys") == 0)
		return true;
	if (*p == '-')
		p++;
	if (*p < '0' || *p > '9')
		return false;
	do
		p++;
	while (*p >= '0' && *p <= '9');
	return strcmp(p, "_keys") == 0 || strcmp(p, "_providers") == 0;
}

int
mimus_tde_key_files(const char *pgdata)
{
	char		path[MAXPGPATH];
	DIR		   *dir;
	struct dirent *entry;
	int			result = 0;
	int			save_errno;

	if (snprintf(path, sizeof(path), "%s/pg_tde", pgdata) >= sizeof(path))
	{
		errno = ENAMETOOLONG;
		return -1;
	}
	dir = opendir(path);
	if (!dir)
	{
		struct stat st;

		if (errno != ENOENT)
			return -1;
		/* A dangling link is inaccessible metadata, not an empty cluster. */
		if (lstat(path, &st) == 0)
		{
			errno = ENOENT;
			return -1;
		}
		return errno == ENOENT ? 0 : -1;
	}
	while (errno = 0, (entry = readdir(dir)) != NULL)
	{
		if (mimus_tde_metadata_name(entry->d_name))
		{
			result = 1;
			break;
		}
	}
	save_errno = errno;
	if (closedir(dir) != 0)
		return -1;
	if (save_errno)
	{
		errno = save_errno;
		return -1;
	}
	return result;
}

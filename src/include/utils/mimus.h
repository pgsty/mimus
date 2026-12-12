/* Mimus cluster startup requirements. Copyright (c) 2026, PGSTY PTE. LTD. */
#ifndef MIMUS_H
#define MIMUS_H

#include <ctype.h>

#define MIMUS_FEATURE_GUC "mimus_required_features"
#define MIMUS_TDE       (1U << 0)
#define MIMUS_TDE_RMGR_ID 140
#define MIMUS_TDE_DELETE_RELATION_KEY 0x50
#define MIMUS_MYSQL     (1U << 1)
#define MIMUS_BABELFISH (1U << 2)
#define MIMUS_SPOCK     (1U << 3)

/*
 * Unrelated entries can be discarded by RESET ALL, even on a syntax error.
 * Read the first bytes of each physical line. A possible declaration or
 * include must go through the full config parser before we can discard it.
 * The caller checks ferror() to distinguish EOF from a read failure.
 */
static inline bool
MimusConfigHasDirective(FILE *file)
{
	int			ch;

	while ((ch = getc(file)) != EOF)
	{
		char		prefix[sizeof(MIMUS_FEATURE_GUC)] = "";
		size_t		len = 0;

		if (isspace((unsigned char) ch))
			continue;
		do
		{
			if (ch == '\0')
				return true;
			if (len < sizeof(prefix) - 1)
				prefix[len++] = ch;
			ch = getc(file);
		} while (ch != '\n' && ch != EOF);

		if (pg_strcasecmp(prefix, MIMUS_FEATURE_GUC) == 0 ||
			pg_strncasecmp(prefix, "include", 7) == 0)
			return true;
	}
	return false;
}

/* Return -1 on I/O error, 0 if absent, 1 if key material is present. */
extern int mimus_tde_key_files(const char *pgdata);
extern bool mimus_tde_metadata_name(const char *name);

struct ConfigVariable;

extern const char *MimusReadAutoConf(struct ConfigVariable **head,
									 struct ConfigVariable **tail,
									 bool resetall, unsigned *features);
extern const char *MimusFeatureList(unsigned mask);
extern unsigned MimusExtensionFeature(const char *name);
extern void MimusRequireFeatures(unsigned features, bool startup);
extern void MimusCheckFeatures(unsigned required, bool ready);
extern unsigned MimusPrepareStartup(void);
extern unsigned MimusRequiredFeatures(void);
extern const char *show_mimus_required_features(void);
extern const char *show_mimus_wal_requires_tde(void);

#endif

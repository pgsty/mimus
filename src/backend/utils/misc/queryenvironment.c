/*-------------------------------------------------------------------------
 *
 * queryenvironment.c
 *	  Query environment, to store context-specific values like ephemeral named
 *	  relations.  Initial use is for named tuplestores for delta information
 *	  from "normal" relations.
 *
 * The initial implementation uses a list because the number of such relations
 * in any one context is expected to be very small.  If that becomes a
 * performance problem, the implementation can be changed with no other impact
 * on callers, since this is an opaque structure.  This is the reason to
 * require a create function.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *
 * IDENTIFICATION
 *	  src/backend/utils/misc/queryenvironment.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/htup.h"
#include "access/stratnum.h"
#include "access/table.h"
#include "access/tupdesc.h"
#include "access/htup_details.h"
#include "access/relation.h"
#include "access/relscan.h"        /* SysScan related */
#include "access/xact.h"           /* GetCurrentCommandId */
#include "catalog/catalog.h"
#include "catalog/dependency.h"
#include "catalog/indexing.h"
#include "catalog/namespace.h"
#include "catalog/pg_authid.h"
#include "catalog/pg_collation.h"
#include "catalog/pg_opclass.h"
#include "catalog/pg_constraint.h"
#include "catalog/pg_statistic.h"
#include "catalog/pg_statistic_ext.h"
#include "catalog/pg_type.h"
#include "catalog/pg_depend.h"
#include "catalog/pg_sequence.h"
#include "catalog/pg_attrdef.h"
#include "catalog/pg_shdepend.h"
#include "catalog/pg_index_d.h"
#include "parser/parser.h"      /* only needed for GUC variables */
#include "storage/ipc.h"
#include "storage/proc.h"
#include "utils/catcache.h"
#include "utils/plancache.h"
#include "utils/snapmgr.h"
#include "utils/fmgroids.h"
#include "utils/inval.h"
#include "utils/guc.h"
#include "utils/syscache.h"
#include "utils/queryenvironment.h"
#include "utils/rel.h"

#define NUM_ENR_CATALOGS 11
#define BBF_TEMP_TOAST_PREFIX "#pg_toast_"
#define BBF_TABLEVAR_TOAST_PREFIX "@pg_toast_"
#define BBF_TOAST_PREFIX_LEN 10
#define BASE_10 10

find_object_in_enr_hook_type find_object_in_enr_hook = NULL;
is_enr_to_sys_object_dependency_hook_type is_enr_to_sys_object_dependency_hook = NULL;

/*
 * This list must match ENRCatalogTupleType in queryenvironment.h.
 *
 * These are the pg catalogs which we are placing in
 * ENR. We cannot mix any entries in non-ENR (ie on disk) catalogs.
 */
static Oid ENRCatalogOids[NUM_ENR_CATALOGS] =
{
	RelationRelationId,			/* pg_class */
	TypeRelationId, 			/* pg_type */
	AttributeRelationId,		/* pg_attribute */
	ConstraintRelationId,		/* pg_constraint */
	StatisticRelationId,		/* pg_statistic */
	StatisticExtRelationId,		/* pg_statistic_ext */
	DependRelationId,			/* pg_depend */
	SharedDependRelationId,		/* pg_shdepend */
	IndexRelationId,			/* pg_index */
	SequenceRelationId,			/* pg_sequence */
	AttrDefaultRelationId		/* pg_attrdef */
};

static struct QueryEnvironment topLevelQueryEnvData;
struct QueryEnvironment *topLevelQueryEnv = &topLevelQueryEnvData;
struct QueryEnvironment *currentQueryEnv = NULL;

/* Retired scopes stay addressable by catalog OID until their last drop commits. */
static QueryEnvironment *retiredEnvs;
static bool drainingEnvs;
static QueryEnvironment *scopeDropEnv;
/* Conservative through the top-level xact, including released savepoints. */
static bool haveRestorableDrops;
static bool exitCallbackRegistered;
static void ENRCleanupAtExit(int code, Datum arg);

/* OID lookup visits the active stack, then the disjoint retired scopes. */
QueryEnvironment *
ENRNextCatalogEnv(QueryEnvironment *env)
{
	if (env == NULL)
		return currentQueryEnv ? currentQueryEnv : retiredEnvs;
	if (env->retired)
		return env->retiredNext;
	return env->parentEnv ? env->parentEnv : retiredEnvs;
}

static void
invalidate_scope_names(void)
{
	/* Flush both positive and negative entries when switching namespaces. */
	CatalogCacheFlushCatalog(RelationRelationId);
	CatalogCacheFlushCatalog(TypeRelationId);
	CatalogCacheFlushCatalog(StatisticExtRelationId);
	ResetPlanCache();
}

static void free_ENR(EphemeralNamedRelation enr);
static bool _ENR_tuple_operation(Relation catalog_rel, HeapTuple tup, ENRTupleOperationType op, bool skip_cache_inval, bool in_enr_rollback);
static void ENRAddUncommittedTupleData(EphemeralNamedRelation enr, Oid catoid, ENRTupleOperationType op, HeapTuple tup, bool in_enr_rollback);
static void ENRDeleteUncommittedTupleData(SubTransactionId subid, EphemeralNamedRelation enr);
static void ENRRollbackUncommittedTuple(QueryEnvironment *queryEnv, ENRUncommittedTuple uncommitted_tup);
static bool IsCatalogOidENR(Oid reloid, bool extended);
static EphemeralNamedRelation find_associated_enr(QueryEnvironment *queryEnv, Form_pg_depend entry);
static EphemeralNamedRelation find_pg_depend_tuple(QueryEnvironment *qe, HeapTuple tosearch, ListCell **lc);

QueryEnvironment *
create_queryEnv(void)
{
	return palloc0_object(QueryEnvironment);
}

/*
 * Same as create_queryEnv but takes 2 additional arguments for the caller to
 * indicate the desired memory context to use, and if this is the top level
 * query environment it wants to create.
 */
QueryEnvironment *
create_queryEnv2(MemoryContext cxt, bool top_level)
{
	MemoryContext			oldcxt;
	QueryEnvironment		*queryEnv;

	if (top_level) {
		queryEnv = topLevelQueryEnv;
		Assert(queryEnv->namedRelList == NIL && queryEnv->dropped_namedRelList == NIL);
		queryEnv->parentEnv = NULL;
		queryEnv->memctx = cxt;
	} else {
		oldcxt = MemoryContextSwitchTo(cxt);
		queryEnv = (QueryEnvironment *) palloc0(sizeof(QueryEnvironment));
		queryEnv->parentEnv = currentQueryEnv;
		queryEnv->memctx = cxt;
		MemoryContextSwitchTo(oldcxt);
	}

	currentQueryEnv = queryEnv;
	return queryEnv;
}

/*
 * Called in FINALLY, including after a failed drop.  First transfer ownership
 * of the lists, then invalidate cached name lookups.  Never publish the
 * inner names in the parent's scope.  No pointers into the parent are kept.
 */
void
remove_queryEnv(void)
{
	QueryEnvironment *env = currentQueryEnv;

	if (!env)
		return;

	/* Only the list cells belong to this scope. SPI owns the entries and data. */
	list_free(env->borrowedTuplestores);
	env->borrowedTuplestores = NIL;

	if (env == topLevelQueryEnv)
	{
		/* Connection reset must preserve the identity of the static root. */
		if (env->namedRelList == NIL && env->dropped_namedRelList == NIL)
			return;
		env = MemoryContextAlloc(topLevelQueryEnv->memctx, sizeof(*env));
		*env = *topLevelQueryEnv;
		topLevelQueryEnv->namedRelList = NIL;
		topLevelQueryEnv->dropped_namedRelList = NIL;
	}
	else
		currentQueryEnv = env->parentEnv;

	if (env->namedRelList == NIL && env->dropped_namedRelList == NIL)
	{
		pfree(env);
		return;
	}

	env->parentEnv = NULL;
	env->retired = true;
	env->retiredNext = retiredEnvs;
	retiredEnvs = env;

	if (env->namedRelList != NIL)
		invalidate_scope_names();
}

EphemeralNamedRelationMetadata
get_visible_ENR_metadata(QueryEnvironment *queryEnv, const char *refname)
{
	EphemeralNamedRelation enr;

	Assert(refname != NULL);

	if (queryEnv == NULL)
		return NULL;

	enr = get_ENR(queryEnv, refname, false);
	if (enr)
		return &(enr->md);

	return NULL;
}

/*
 * Register a named relation for use in the given environment.
 *
 * If this is intended exclusively for planning purposes, the tstate field can
 * be left NULL;
 */
void
register_ENR(QueryEnvironment *queryEnv, EphemeralNamedRelation enr)
{
	Assert(enr != NULL);
	Assert(get_ENR(queryEnv, enr->md.name, false) == NULL);

	if (enr->md.enrtype != ENR_TSQL_TEMP)
	{
		if (queryEnv->memctx)
		{
			MemoryContext old = MemoryContextSwitchTo(queryEnv->memctx);

			queryEnv->borrowedTuplestores = lappend(queryEnv->borrowedTuplestores, enr);
			MemoryContextSwitchTo(old);
		}
		else
			queryEnv->namedRelList = lappend(queryEnv->namedRelList, enr);
		return;
	}

	if (!exitCallbackRegistered)
	{
		before_shmem_exit(ENRCleanupAtExit, 0);
		exitCallbackRegistered = true;
	}

	if (enr->md.parent_oid != InvalidOid)
	{
		/*
		 * This is an index on a ENR temp object. We mark the flag by checking 
		 * the parent relations flag.
		 * If it is an implicit index over tsql table variable, it gets marked 
		 * as false, same as parent since table variable don't follow transactional
		 * semantics.
		 */
		EphemeralNamedRelation parent_enr = GetENRTempTableWithOid(enr->md.parent_oid, true);
		if(parent_enr)
			enr->md.is_bbf_temp_table = parent_enr->md.is_bbf_temp_table;
		else
			enr->md.is_bbf_temp_table = false;
	} else {
		/*
		 * This is a table or some parent entity. If the name of this table
		 * starts with '#', this is a tsql temp table.
		 */
		if (enr->md.name[0] == '#')
			enr->md.is_bbf_temp_table = true;
		else
			enr->md.is_bbf_temp_table = false;
	}

	if (enr->md.is_bbf_temp_table)
	{
		enr->createdLxid = MyProc->vxid.lxid;
		enr->md.created_subid = GetCurrentSubTransactionId();
	}

	queryEnv->namedRelList = lappend(queryEnv->namedRelList, enr);
}

/*
 * Unregister an ephemeral relation by name.  This will probably be a rarely
 * used function, but seems like it should be provided "just in case".
 */
void
unregister_ENR(QueryEnvironment *queryEnv, const char *name)
{
	EphemeralNamedRelation match;

	match = get_ENR(queryEnv, name, false);
	if (match)
	{
		if (queryEnv->memctx && match->md.enrtype != ENR_TSQL_TEMP)
			queryEnv->borrowedTuplestores = list_delete_ptr(queryEnv->borrowedTuplestores, match);
		else
			queryEnv->namedRelList = list_delete_ptr(queryEnv->namedRelList, match);
	}
}

/*
 * Return the list of ENRs registered in the current query environment.
 */
List *get_namedRelList(void)
{
	List *relList = NIL;
	QueryEnvironment *qe = (scopeDropEnv && scopeDropEnv->retired) ?
		scopeDropEnv : currentQueryEnv;

	while (qe)
	{
		/* SPI registers trigger transition tables before the trigger body runs. */
		relList = list_concat(relList, qe->borrowedTuplestores);
		relList = list_concat(relList, qe->namedRelList);
		qe = qe->parentEnv;
	}
	return relList;
}

/*
 * This returns an ENR if there is a name match in the given collection.  It
 * must quietly return NULL if no match is found.
 * 
 * search - true if we want to include parent queryEnvs (such as in 
 * 			babelfish_get_enr_list, object_id).
 * 
 * 			Other such places (like in HeapCreateWithCatalog, SPI)
 * 			allow duplicate ENR names in the top level queryEnv, so 
 * 			it must be false there.
 */
EphemeralNamedRelation
get_ENR(QueryEnvironment *queryEnv, const char *name, bool search)
{
	ListCell   *lc;
	QueryEnvironment *qe = queryEnv;

	Assert(name != NULL);

	/* A private name is visible only during its own internal DROP. */
	if (scopeDropEnv && scopeDropEnv->retired && qe == currentQueryEnv)
		qe = scopeDropEnv;
	if (qe == NULL || (qe->retired && qe != scopeDropEnv))
		return NULL;

	while (qe)
	{
		List *lists[] = {qe->namedRelList, qe->borrowedTuplestores};

		for (int i = 0; i < lengthof(lists); i++)
		{
			foreach(lc, lists[i])
			{
				EphemeralNamedRelation enr = lfirst(lc);

				if (strcmp(enr->md.name, name) == 0)
					return enr;
			}
		}
		if (!search)
			break;
		qe = qe->parentEnv;
	}

	return NULL;
}

/*
 * Same as get_ENR() but just search for relation oid
 */
EphemeralNamedRelation
get_ENR_withoid(QueryEnvironment *queryEnv, Oid id, EphemeralNameRelationType type, bool recurse)
{
	ListCell   *lc;
	QueryEnvironment *qe = queryEnv;

	if (queryEnv == NULL || !OidIsValid(id))
		return NULL;

	while (qe)
	{
		List *entries = (type == ENR_NAMED_TUPLESTORE && qe->memctx) ?
			qe->borrowedTuplestores : qe->namedRelList;

		foreach(lc, entries)
		{
			EphemeralNamedRelation enr = (EphemeralNamedRelation) lfirst(lc);

			if (enr->md.reliddesc == id && enr->md.enrtype == type)
				return enr;
		}
		if (!recurse)
			break;
		qe = type == ENR_TSQL_TEMP ? ENRNextCatalogEnv(qe) : qe->parentEnv;
	}

	return NULL;
}

/*
 * This is a wrapper function to get_ENR_withoid with the commonly 
 * provided arguments of currentQueryEnv and ENR_TSQL_TEMP.
 */
EphemeralNamedRelation
GetENRTempTableWithOid(Oid id, bool recurse)
{
	return get_ENR_withoid(currentQueryEnv, id, ENR_TSQL_TEMP, recurse);
}

/*
 * Gets the TupleDesc for a Ephemeral Named Relation, based on which field was
 * filled.
 *
 * When the TupleDesc is based on a relation from the catalogs, we count on
 * that relation being used at the same time, so that appropriate locks will
 * already be held.  Locking here would be too late anyway.
 */
TupleDesc
ENRMetadataGetTupDesc(EphemeralNamedRelationMetadata enrmd)
{
	TupleDesc	tupdesc;

	/* One, and only one, of these fields must be filled. */
	Assert((enrmd->reliddesc == InvalidOid) != (enrmd->tupdesc == NULL));

	if (enrmd->tupdesc != NULL)
		tupdesc = enrmd->tupdesc;
	else
	{
		Relation	relation;

		relation = table_open(enrmd->reliddesc, NoLock);
		tupdesc = relation->rd_att;
		table_close(relation, NoLock);
	}

	return tupdesc;
}

/* Simple check to see if the provided OID is the OID of an ENR'd catalog. */
static bool IsCatalogOidENR(Oid reloid, bool extended)
{
	/* This should always be a catalog relation we're checking. */
	if (!IsCatalogRelationOid(reloid))
		return false;

	for (int i = 0; i < NUM_ENR_CATALOGS; i++)
	{
		if (reloid == ENRCatalogOids[i])
			return true;
	}

	/* 
	 * These are catalogs that aren't in ENR but can be dependencies of 
	 * temp tables.
	 * 
	 * There could be some potential for misuse here, involving creating
	 * and dropping collations or roles in while having temp tables
	 * that depend on them on a different session.
	 */
	if (extended)
	{
		if (reloid == CollationRelationId
		 || reloid == AuthIdRelationId
		 || reloid == OperatorClassRelationId)
			return true;
	}
	return false;
}

/*
 * A PostgreSQL portal can still need a retired object's catalog tuples by
 * OID.  Only an equality key on the object or its owning relation can select
 * a private tuple list in place of the disk scan.  In particular, dependency
 * scans by referenced role or object can also match permanent objects.
 */
static bool
is_enr_oid_scan(Oid indexId, int nkeys, ScanKey key)
{
	if (nkeys < 1 || key[0].sk_flags != 0 ||
		key[0].sk_strategy != BTEqualStrategyNumber ||
		key[0].sk_func.fn_oid != F_OIDEQ)
		return false;

	switch (indexId)
	{
		case ClassOidIndexId:
			return key[0].sk_attno == Anum_pg_class_oid;
		case TypeOidIndexId:
			return key[0].sk_attno == Anum_pg_type_oid;
		case AttributeRelidNumIndexId:
		case AttributeRelidNameIndexId:
			return key[0].sk_attno == Anum_pg_attribute_attrelid;
		case IndexIndrelidIndexId:
			return key[0].sk_attno == Anum_pg_index_indrelid;
		case IndexRelidIndexId:
			return key[0].sk_attno == Anum_pg_index_indexrelid;
		case ConstraintOidIndexId:
			return key[0].sk_attno == Anum_pg_constraint_oid;
		case ConstraintRelidTypidNameIndexId:
			return key[0].sk_attno == Anum_pg_constraint_conrelid;
		case StatisticRelidAttnumInhIndexId:
			return key[0].sk_attno == Anum_pg_statistic_starelid;
		case StatisticExtOidIndexId:
			return key[0].sk_attno == Anum_pg_statistic_ext_oid;
		case StatisticExtRelidIndexId:
			return key[0].sk_attno == Anum_pg_statistic_ext_stxrelid;
		case SequenceRelidIndexId:
			return key[0].sk_attno == Anum_pg_sequence_seqrelid;
		case AttrDefaultIndexId:
			return key[0].sk_attno == Anum_pg_attrdef_adrelid;
		case AttrDefaultOidIndexId:
			return key[0].sk_attno == Anum_pg_attrdef_oid;
		default:
			return false;
	}
}

/*
 * Get the starting tuple (or more precisely, a ListCell that contains the tuple)
 * for systable scan functions based on the given keys.
 *
 * Returns true if we have found a qualified tuple and stored in *tuplist and *tuplist_i.
 */
bool ENRGetSystableScan(Relation rel, Oid indexId, int nkeys, ScanKey key, List **tuplist, int *tuplist_i, int *tuplist_flags)
{
	QueryEnvironment *queryEnv = currentQueryEnv;
	bool found = false;
	bool nameScan = indexId == ClassNameNspIndexId || indexId == TypeNameNspIndexId ||
		indexId == ConstraintNameNspIndexId || indexId == StatisticExtNameIndexId;
	int index = 0;
	Datum v1 = 0, v2 = 0, v3 = 0, v4 = 0;

	Oid reloid = RelationGetRelid(rel);

	/* Shared-object dependency enumeration needs the disk catalog on every endpoint. */
	if (indexId == SharedDependReferenceIndexId)
		return false;

	/*
	 * We should allow ENR scans for T_SQL dialect as well as 
	 * PG dialect from TDS endpoint. 
	 * Because there are cases where dialect is set to temporarily to 
	 * PG when executing PG functions and it tries to scan ENRs.
	 *
	 * A PG-dialect holder may also need a retired tuple by OID.
	 */
	if (sql_dialect != SQL_DIALECT_TSQL && !(is_bbf_tds_connection_hook && is_bbf_tds_connection_hook()))
	{
		/*
		 * There are cases when sql_dialect is temporarily set to PG when
		 * executing PG functions such as nextval_internal() in the case of
		 * identity sequence.
		 */
		bool activeSequence = false;

		if ((!retiredEnvs && reloid != SequenceRelationId) ||
			!is_enr_oid_scan(indexId, nkeys, key))
			return false;

		if (reloid == SequenceRelationId && get_func_language_oids_hook)
		{
			Oid lang = InvalidOid;
			Oid validator = InvalidOid;

			get_func_language_oids_hook(&lang, &validator);
			activeSequence = OidIsValid(lang);
		}
		if (!activeSequence)
			queryEnv = retiredEnvs;
	}

	if (!IsCatalogOidENR(reloid, false))
		return false;

	switch (nkeys) {
		case 4:
			v4 = key[3].sk_argument;
			v3 = key[2].sk_argument;
			v2 = key[1].sk_argument;
			v1 = key[0].sk_argument;
			break;
		case 3:
			v3 = key[2].sk_argument;
			v2 = key[1].sk_argument;
			v1 = key[0].sk_argument;
			break;
		case 2:
			v2 = key[1].sk_argument;
			v1 = key[0].sk_argument;
			break;
		case 1:
			v1 = key[0].sk_argument;
			break;
		default:
			break;
	}
	if (!v1 && !v2 && !v3 && !v4)
		return false;

	/* Name resolution during deferred DROP is confined to that scope. */
	if (nameScan && scopeDropEnv && scopeDropEnv->retired)
		queryEnv = scopeDropEnv;

	for (; queryEnv; queryEnv = nameScan ? queryEnv->parentEnv : ENRNextCatalogEnv(queryEnv))
	{
		ListCell   *outerlc;

		foreach(outerlc, queryEnv->namedRelList)
		{
			EphemeralNamedRelation enr = (EphemeralNamedRelation) lfirst(outerlc);
			if (enr->md.enrtype != ENR_TSQL_TEMP)
				continue;

			if (reloid == RelationRelationId) {
				if (indexId == ClassOidIndexId) {
					if (enr->md.reliddesc == (Oid)v1) {
						*tuplist = enr->md.cattups[ENR_CATTUP_CLASS];
						*tuplist_i = 0;
						return true;
					}
				}
				else if (indexId == ClassNameNspIndexId) {
					if (enr->md.name && strcmp(enr->md.name, (char*)v1) == 0) {
						*tuplist = enr->md.cattups[ENR_CATTUP_CLASS];
						*tuplist_i = 0;
						return true;
					}
				}
			}
			else if (reloid == DependRelationId)
			{
				/*
				* Search through the entire ENR relation list for everything
				* that has a relation (non-recursive) to this object.
				* If indexId is DependDependerIndexId, we try to mimic
				* SELECT * FROM pg_depend WHERE classid=v1 AND objid=v2 (AND objsubid = v3 if applicable)
				* Otherwise if it is DependReferenceIndexId we try to mimic
				* SELECT * FROM pg_depend WHERE refclassid=v1 AND refobjid=v2 (AND refobjsubid = v3 if applicable)
				* So we cannot return right away if there is a match.
				*/
				ListCell   *lc;
				foreach(lc, enr->md.cattups[ENR_CATTUP_DEPEND]) {
					Form_pg_depend tup = (Form_pg_depend) GETSTRUCT((HeapTuple) lfirst(lc));
					if (indexId == DependDependerIndexId &&
						tup->classid == (Oid)v1 &&
						tup->objid == (Oid)v2 &&
						(nkeys == 2 || tup->objsubid == (int32)v3))
					{
						*tuplist = list_insert_nth(*tuplist, index++, lfirst(lc));
						*tuplist_flags |= SYSSCAN_ENR_NEEDFREE;
						found = true;
					}
					else if (indexId == DependReferenceIndexId &&
						tup->refclassid == (Oid)v1 &&
						tup->refobjid == (Oid)v2 &&
						(nkeys == 2 || tup->refobjsubid == (int32)v3))
					{
						*tuplist = list_insert_nth(*tuplist, index++, lfirst(lc));
						*tuplist_flags |= SYSSCAN_ENR_NEEDFREE;
						found = true;
					}
				}
				*tuplist_i = 0;
			}
			else if (reloid == SharedDependRelationId)
			{
				ListCell   *lc;
				foreach(lc, enr->md.cattups[ENR_CATTUP_SHDEPEND]) {
					Form_pg_shdepend tup = (Form_pg_shdepend) GETSTRUCT((HeapTuple) lfirst(lc));
					if (indexId == SharedDependDependerIndexId &&
						tup->classid == (Oid)v1 &&
						tup->objid == (Oid)v2) {
						*tuplist = enr->md.cattups[ENR_CATTUP_SHDEPEND];
						*tuplist_i = foreach_current_index(lc);
						return true;
					}
				}
			}
			else if (reloid == IndexRelationId)
			{
				ListCell   *lc;
				foreach(lc, enr->md.cattups[ENR_CATTUP_INDEX]) {
					Form_pg_index tup = (Form_pg_index) GETSTRUCT((HeapTuple) lfirst(lc));
					if (indexId == IndexIndrelidIndexId &&
						tup->indrelid == (Oid)v1)
					{
						*tuplist = list_insert_nth(*tuplist, index++, lfirst(lc));
						*tuplist_flags |= SYSSCAN_ENR_NEEDFREE;
						found = true;
					}
					else if (indexId == IndexRelidIndexId &&
							tup->indexrelid == (Oid)v1)
					{
						*tuplist = list_insert_nth(*tuplist, index++, lfirst(lc));
						*tuplist_flags |= SYSSCAN_ENR_NEEDFREE;
						found = true;
					}
				}
				*tuplist_i = 0;
			}
			else if (reloid == TypeRelationId)
			{
				ListCell *type_lc = list_head(enr->md.cattups[ENR_CATTUP_TYPE]);
				ListCell *arraytype_lc = list_head(enr->md.cattups[ENR_CATTUP_ARRAYTYPE]);
				if (indexId == TypeOidIndexId) {
					/* Composite type */
					if (type_lc && ((Form_pg_type) GETSTRUCT((HeapTuple)lfirst(type_lc)))->oid == (Oid)v1) {
						*tuplist = enr->md.cattups[ENR_CATTUP_TYPE];
						*tuplist_i = 0;
						return true;
					}
					/* Array type */
					else if (arraytype_lc && ((Form_pg_type) GETSTRUCT((HeapTuple)lfirst(arraytype_lc)))->oid == (Oid)v1) {
						*tuplist = enr->md.cattups[ENR_CATTUP_ARRAYTYPE];
						*tuplist_i = 0;
						return true;
					}
				} else if (indexId == TypeNameNspIndexId) {
					/* Composite type */
					if (type_lc && strcmp(((Form_pg_type) GETSTRUCT((HeapTuple)lfirst(type_lc)))->typname.data, (char*)v1) == 0) {
						*tuplist = enr->md.cattups[ENR_CATTUP_TYPE];
						*tuplist_i = 0;
						return true;
					}
					/* Array type */
					else if (arraytype_lc && strcmp(((Form_pg_type) GETSTRUCT((HeapTuple)lfirst(arraytype_lc)))->typname.data, (char*)v1) == 0) {
						*tuplist = enr->md.cattups[ENR_CATTUP_ARRAYTYPE];
						*tuplist_i = 0;
						return true;
					}
				}
			}
			else if (reloid == AttributeRelationId)
			{
				ListCell   *lc2;
				if (enr->md.reliddesc == (Oid)v1)
				{
					if (nkeys == 1) {
						*tuplist = enr->md.cattups[ENR_CATTUP_ATTRIBUTE];
						*tuplist_i = 0;
						return true;
					}
					foreach(lc2, enr->md.cattups[ENR_CATTUP_ATTRIBUTE]) {
						Form_pg_attribute tupform = (Form_pg_attribute) GETSTRUCT((HeapTuple) lfirst(lc2));
						if (indexId == AttributeRelidNumIndexId && (int)v2 <= tupform->attnum) {
							*tuplist = enr->md.cattups[ENR_CATTUP_ATTRIBUTE];
							*tuplist_i = foreach_current_index(lc2);
							return true;
						} else if (indexId == AttributeRelidNameIndexId && strcmp((char*)v2, tupform->attname.data) == 0) {
							*tuplist = enr->md.cattups[ENR_CATTUP_ATTRIBUTE];
							*tuplist_i = foreach_current_index(lc2);
							return true;
						}
					}
				}
			}
			else if (reloid == ConstraintRelationId)
			{
				/*
				 * XXX: There are multiple combinations of search keys for ConstraintRelidTypidNameIndexId
				 * but we seem to only need one. Ideally we should support all.
				 */
				if (nkeys == 1 && indexId == ConstraintRelidTypidNameIndexId)
				{
					if (enr->md.reliddesc == (Oid)v1) {
						*tuplist = enr->md.cattups[ENR_CATTUP_CONSTRAINT];
						*tuplist_i = 0;
						return true;
					}
				}
				else if (indexId == ConstraintOidIndexId) {
					ListCell   *lc2;
					foreach(lc2, enr->md.cattups[ENR_CATTUP_CONSTRAINT]) {
						Form_pg_constraint tupform = (Form_pg_constraint) GETSTRUCT((HeapTuple) lfirst(lc2));
						if (indexId == ConstraintOidIndexId && tupform->oid == (Oid)v1) {
							*tuplist = enr->md.cattups[ENR_CATTUP_CONSTRAINT];
							*tuplist_i = foreach_current_index(lc2);
							return true;
						} else if (indexId == ConstraintTypidIndexId && tupform->contypid == (Oid)v1) {
							*tuplist = enr->md.cattups[ENR_CATTUP_CONSTRAINT];
							*tuplist_i = foreach_current_index(lc2);
							return true;
						} else if (indexId == ConstraintParentIndexId && tupform->conparentid == (Oid)v1) {
							*tuplist = enr->md.cattups[ENR_CATTUP_CONSTRAINT];
							*tuplist_i = foreach_current_index(lc2);
							return true;
						} else if (indexId == ConstraintNameNspIndexId && strcmp(tupform->conname.data, (char*)v1) == 0) {
							*tuplist = enr->md.cattups[ENR_CATTUP_CONSTRAINT];
							*tuplist_i = foreach_current_index(lc2);
							return true;
						}
					}
				}
			}
			else if (reloid == StatisticRelationId)
			{
				/*
				 * pg_statistic has only one index StatisticRelidAttnumInhIndexId
				 * which always has the relation id (starelid) as the first key.
				 */
				if (enr->md.reliddesc != (Oid)v1)
					continue;

				if (nkeys == 1) {
					*tuplist = enr->md.cattups[ENR_CATTUP_STATISTIC];
					*tuplist_i = 0;
					return true;
				} else {
					ListCell   *lc2;
					foreach(lc2, enr->md.cattups[ENR_CATTUP_STATISTIC]) {
						Form_pg_statistic tupform = (Form_pg_statistic) GETSTRUCT((HeapTuple) lfirst(lc2));
						if (tupform->staattnum == (int16)v2) {
							*tuplist = enr->md.cattups[ENR_CATTUP_STATISTIC];
							*tuplist_i = foreach_current_index(lc2);
							return true;
						}
					}
				}
			}
			else if (reloid == StatisticExtRelationId)
			{
				ListCell   *lc2;
				if (indexId == StatisticExtRelidIndexId && enr->md.reliddesc == (Oid)v1) {
					*tuplist = enr->md.cattups[ENR_CATTUP_STATISTIC_EXT];
					*tuplist_i = 0;
					return true;
				}

				foreach(lc2, enr->md.cattups[ENR_CATTUP_STATISTIC_EXT]) {
					Form_pg_statistic_ext tupform = (Form_pg_statistic_ext) GETSTRUCT((HeapTuple) lfirst(lc2));
					if (indexId == StatisticExtOidIndexId && tupform->oid == (Oid)v1) {
						*tuplist = enr->md.cattups[ENR_CATTUP_STATISTIC_EXT];
						*tuplist_i = 0;
						return true;
					}
					else if (indexId == StatisticExtNameIndexId && strcmp(tupform->stxname.data, (char*)v1) == 0) {
						*tuplist = enr->md.cattups[ENR_CATTUP_STATISTIC_EXT];
						*tuplist_i = 0;
						return true;
					}
				}
			}
			else if (reloid == SequenceRelationId) {
				if (indexId == SequenceRelidIndexId) {
					if (enr->md.reliddesc == (Oid)v1) {
						*tuplist = enr->md.cattups[ENR_CATTUP_SEQUENCE];
						*tuplist_i = 0;
						return true;
					}
				}
			}
			else if (reloid == AttrDefaultRelationId) {
				ListCell *lc;
				foreach(lc, enr->md.cattups[ENR_CATTUP_ATTR_DEF_REL]) {
					Form_pg_attrdef tup = (Form_pg_attrdef) GETSTRUCT((HeapTuple) lfirst(lc));
					if(indexId == AttrDefaultIndexId) {
						/* Callers could pass in nkeys=1 or nkeys=2 */
						if ((nkeys == 1 && tup->adrelid == (Oid)v1) ||
							(nkeys == 2 && tup->adrelid == (Oid)v1 && tup->adnum == (Oid)v2))
						{
							*tuplist = list_insert_nth(*tuplist, index++, lfirst(lc));
							*tuplist_flags |= SYSSCAN_ENR_NEEDFREE;
							found = true;
						}
					}
					else if(indexId == AttrDefaultOidIndexId &&
							tup->oid == (Oid)v1)
					{
						*tuplist = list_insert_nth(*tuplist, index++, lfirst(lc));
						*tuplist_flags |= SYSSCAN_ENR_NEEDFREE;
						found = true;
					}
				}
				*tuplist_i = 0;
			}
		}
	}
	return found;
}


/*
 * Add tuple to an ENR. It assumes that an ENR entry has been created with
 * the relation name and relation oid.
 */
bool ENRAddTuple(Relation rel, HeapTuple tup)
{
	return _ENR_tuple_operation(rel, tup, ENR_OP_ADD, false, false);
}

/*
 * Drop tuple of an ENR.
 * We shouldn't assume the origin of the input tuples (i.e. whether it comes
 * from the ENR itself) so we need to search in ENR based on the given tuple.
 */
bool ENRDropTuple(Relation rel, HeapTuple tup)
{
	bool		ret = _ENR_tuple_operation(rel, tup, ENR_OP_DROP, false, false);

	/* Never fall back to a physical catalog delete for an in-memory tuple. */
	if (!ret && HeapTupleIsValid(tup) && !ItemPointerIsValid(&tup->t_self))
		elog(ERROR, "cannot drop ENR tuple in relation %u without a heap TID",
			 RelationGetRelid(rel));
	return ret;
}

/*
 * Update tuple of an ENR.
 */
bool ENRUpdateTuple(Relation rel, HeapTuple tup)
{
	return _ENR_tuple_operation(rel, tup, ENR_OP_UPDATE, false, false);
}

/*
 * Find matching tuple in ENR catalog list for DROP/UPDATE operations.
 * Returns the ListCell containing the matching tuple, or NULL if not found.
 */
static ListCell*
find_tuple_in_enr_catalog(List *cattups, HeapTuple search_tup, Oid catalog_oid)
{
	ListCell *lc = NULL;

	foreach(lc, cattups)
	{
		HeapTuple enr_tup = (HeapTuple) lfirst(lc);
		
		switch (catalog_oid)
		{
			case IndexRelationId:
			{
				Form_pg_index tofind = (Form_pg_index) GETSTRUCT(search_tup);
				Form_pg_index with = (Form_pg_index) GETSTRUCT(enr_tup);
				if (tofind->indexrelid == with->indexrelid)
					return lc;
				break;
			}
			case AttrDefaultRelationId:
			{
				Form_pg_attrdef tofind = (Form_pg_attrdef) GETSTRUCT(search_tup);
				Form_pg_attrdef with = (Form_pg_attrdef) GETSTRUCT(enr_tup);
				if (tofind->oid == with->oid)
					return lc;
				break;
			}
			case ConstraintRelationId:
			{
				Form_pg_constraint tofind = (Form_pg_constraint) GETSTRUCT(search_tup);
				Form_pg_constraint with = (Form_pg_constraint) GETSTRUCT(enr_tup);
				if (tofind->oid == with->oid)
					return lc;
				break;
			}
			case DependRelationId:
			{
				Form_pg_depend tofind = (Form_pg_depend) GETSTRUCT(search_tup);
				Form_pg_depend with = (Form_pg_depend) GETSTRUCT(enr_tup);
				if (tofind->classid == with->classid &&
					tofind->objid == with->objid && 
					tofind->objsubid == with->objsubid && 
					tofind->refclassid == with->refclassid &&
					tofind->refobjid == with->refobjid && 
					tofind->refobjsubid == with->refobjsubid)
					return lc;
				break;
			}
			default:
				elog(ERROR, "Unsupported catalog OID %u for tuple matching", catalog_oid);
		}
	}
	
	return NULL;
}

static bool
track_enr_changes(QueryEnvironment *env, EphemeralNamedRelation enr)
{
	return enr->md.is_bbf_temp_table && (temp_table_xact_support || env->retired);
}

static void
free_replaced_tuple(void *arg)
{
	heap_freetuple((HeapTuple) arg);
}

/*
 * Workhorse for add/update/drop tuples in the ENR.
 *
 * Return true if the asked operation is done.
 * Return false if the asked operation is not possible.
 */
static bool _ENR_tuple_operation(Relation catalog_rel, HeapTuple tup, ENRTupleOperationType op, bool skip_cache_inval, bool in_enr_rollback)
{
	EphemeralNamedRelation	enr = NULL;
	HeapTuple				oldtup, newtup;
	MemoryContext			oldcxt;
	Oid						catalog_oid, rel_oid;
	HeapTuple				tmp;
	bool					ret = false;
	List					**list_ptr = NULL;
	ListCell				*lc = NULL;
	QueryEnvironment		*queryEnv = currentQueryEnv;
	int                      insert_at = 0;

	/* Match ENRGetSystableScan even on FATAL inside a PG function on TDS. */
	if (sql_dialect != SQL_DIALECT_TSQL &&
		!(is_bbf_tds_connection_hook && is_bbf_tds_connection_hook()))
		return false;

	catalog_oid = RelationGetRelid(catalog_rel);

	while (queryEnv && !ret)
	{
		switch (catalog_oid) {
			case RelationRelationId:
				rel_oid = ((Form_pg_class) GETSTRUCT(tup))->oid;
				if ((enr = get_ENR_withoid(queryEnv, rel_oid, ENR_TSQL_TEMP, false))) {
					list_ptr = &enr->md.cattups[ENR_CATTUP_CLASS];
					lc = list_head(enr->md.cattups[ENR_CATTUP_CLASS]);
					ret = true;

					/*
					 * All of the below asserts should hold true for TSQL temp tables.
					 *
					 * This helps ensure that we don't have any dependencies pointing to
					 * non-ENR catalogs.
					 */
					if ((op == ENR_OP_ADD || op == ENR_OP_UPDATE) && HeapTupleIsValid(tup))
					{
						Form_pg_class classForm = (Form_pg_class) GETSTRUCT(tup);

						if ((classForm->relisshared) ||
							(classForm->relpersistence != RELPERSISTENCE_TEMP) ||
							(classForm->relhastriggers) ||
							(classForm->relrowsecurity) ||
							(classForm->relispartition))
							elog(ERROR, "Invalid pg_class ENR entry.");
					}
				}
				break;
			case DependRelationId:
				{
					Form_pg_depend tf1 = (Form_pg_depend) GETSTRUCT((HeapTuple)tup);
					if ((enr = find_associated_enr(queryEnv, tf1))) {
						ListCell *curlc;
						Form_pg_depend tf2; /* tuple forms*/

						list_ptr = &enr->md.cattups[ENR_CATTUP_DEPEND];
						foreach(curlc, enr->md.cattups[ENR_CATTUP_DEPEND]) {
							tf2 = (Form_pg_depend) GETSTRUCT((HeapTuple)lfirst(curlc));
							if (tf1->classid == tf2->classid &&
								tf1->objid == tf2->objid &&
								tf1->objsubid == tf2->objsubid) {
								lc = curlc;

								/*
								 * When adding entries to pg_depend, do an additional sanity check
								 * to verify we aren't creating links to non-ENR catalogs.
								 */
								if (op == ENR_OP_ADD)
								{
									if (!IsCatalogOidENR(tf1->classid, true))
										elog(ERROR, "Unexpected catalog OID %d referenced in ENR.", tf1->classid);
									else if (!IsCatalogOidENR(tf1->refclassid, true))
										elog(ERROR, "Unexpected catalog OID %d referenced in ENR.", tf1->refclassid);
								}

								break;
							}
						}
						ret = true;
					}
					else if (op == ENR_OP_DROP)
					{
						/*
						 * While deletion, we first drop the object and then delete all its outgoing edges.
						 * See: deleteOneObject in dependency.c
						 * 
						 * In which case, we can run into a situation where the associated ENR cannot be 
						 * identified because pg_depend tuple does not contain enough information; for example 
						 * a arraytype to ENR temp table pg_depend tuple - in this case, the arraytype is removed
						 * from ENR, hence find_associated_enr will return NULL; but in that case, we can simply directly 
						 * look for the pg_depend entry by matching the exact tuple (classid, objid, refclassid, refobjid).
						 */
						ListCell *tmplc = NULL;
						if ((enr = find_pg_depend_tuple(queryEnv, tup, &tmplc)))
						{
							list_ptr = &enr->md.cattups[ENR_CATTUP_DEPEND];
							lc = tmplc;
							ret = true;
						}
					}
					break;
				}
			case SharedDependRelationId:
				{
					Form_pg_shdepend tf1 = (Form_pg_shdepend) GETSTRUCT((HeapTuple)tup);
					rel_oid = ((Form_pg_shdepend) GETSTRUCT(tup))->objid;
					if ((enr = get_ENR_withoid(queryEnv, rel_oid, ENR_TSQL_TEMP, false))) {
						ListCell *curlc;
						Form_pg_shdepend tf2; /* tuple forms*/

						list_ptr = &enr->md.cattups[ENR_CATTUP_SHDEPEND];
						foreach(curlc, enr->md.cattups[ENR_CATTUP_SHDEPEND]) {
							tf2 = (Form_pg_shdepend) GETSTRUCT((HeapTuple)lfirst(curlc));
							if (tf1->dbid == tf2->dbid &&
								tf1->classid == tf2->classid &&
								tf1->objid == tf2->objid &&
								tf1->objsubid == tf2->objsubid) {
								lc = curlc;

								/*
								 * When adding entries to pg_shdepend, do an additional check
								 * to verify we aren't creating links to non-ENR catalogs.
								 */
								if (op == ENR_OP_ADD)
								{
									if (!IsCatalogOidENR(tf1->classid, true))
										elog(ERROR, "Unexpected catalog OID %d referenced in ENR.", tf1->classid);
									else if (!IsCatalogOidENR(tf1->refclassid, true))
										elog(ERROR, "Unexpected catalog OID %d referenced in ENR.", tf1->refclassid);
								}
								break;
							}
						}
						ret = true;
					}
					break;
				}
			case IndexRelationId:
				rel_oid = ((Form_pg_index) GETSTRUCT(tup))->indrelid;
				if ((enr = get_ENR_withoid(queryEnv, rel_oid, ENR_TSQL_TEMP, false))) {
					list_ptr = &enr->md.cattups[ENR_CATTUP_INDEX];
					ret = true;
					
					if (op == ENR_OP_DROP || op == ENR_OP_UPDATE)
						lc = find_tuple_in_enr_catalog(*list_ptr, tup, catalog_oid);

					if ((op == ENR_OP_ADD || op == ENR_OP_UPDATE) && HeapTupleIsValid(tup))
					{
						Form_pg_index indexForm = (Form_pg_index) GETSTRUCT(tup);

						if(indexForm->indisreplident)
							elog(ERROR, "Invalid pg_index ENR entry.");
					}
				}
				break;
			case TypeRelationId:
				/* Composite type */
				if (((Form_pg_type) GETSTRUCT(tup))->typelem == InvalidOid) {
					rel_oid = ((Form_pg_type) GETSTRUCT(tup))->typrelid;
					if ((enr = get_ENR_withoid(queryEnv, rel_oid, ENR_TSQL_TEMP, false))) {
						list_ptr = &enr->md.cattups[ENR_CATTUP_TYPE];
						lc = list_head(enr->md.cattups[ENR_CATTUP_TYPE]);
						ret = true;
					}
				/* Array type */
				} else {
					/*
					 * Arraytype tuple is a bit special since it doesn't carry the
					 * relation OID but it carries the relation's composite type OID.
					 */
					ListCell   *curlc;
					foreach(curlc, queryEnv->namedRelList) {
						EphemeralNamedRelation tmp_enr;
						ListCell *type_lc;

						tmp_enr = (EphemeralNamedRelation) lfirst(curlc);
						if (tmp_enr->md.enrtype == ENR_TSQL_TEMP){
							// inserted & delted are special tmp enr
							type_lc = list_head(tmp_enr->md.cattups[ENR_CATTUP_TYPE]);
							if (type_lc && ((Form_pg_type) GETSTRUCT((HeapTuple)lfirst(type_lc)))->oid
											== ((Form_pg_type) GETSTRUCT(tup))->typelem) {
								enr = tmp_enr;
								break;
							}
						}
					}
					if (enr) {
						list_ptr = &enr->md.cattups[ENR_CATTUP_ARRAYTYPE];
						lc = list_head(enr->md.cattups[ENR_CATTUP_ARRAYTYPE]);
						ret = true;
					}
				}
				break;
			case AttributeRelationId:
				rel_oid = ((Form_pg_attribute) GETSTRUCT(tup))->attrelid;
				if ((enr = get_ENR_withoid(queryEnv, rel_oid, ENR_TSQL_TEMP, false))) {
					ListCell *curlc;
					Form_pg_attribute tf1, tf2; /* tuple forms*/

					list_ptr = &enr->md.cattups[ENR_CATTUP_ATTRIBUTE];
					tf1 = (Form_pg_attribute) GETSTRUCT((HeapTuple)tup);
					foreach(curlc, enr->md.cattups[ENR_CATTUP_ATTRIBUTE]) {
						tf2 = (Form_pg_attribute) GETSTRUCT((HeapTuple)lfirst(curlc));
						/*
						 * The attributes tuples are sorted increasingly based
						 * on the attribute number. However, we should keep
						 * user attributes(attnum>0) in front of system
						 * attributes just like how they appear in pg_attributes.
						 */
						if ((tf1->attnum > 0 && (tf2->attnum >= tf1->attnum || tf2->attnum <= 0)) ||
								(tf1->attnum <= 0 && tf2->attnum <= tf1->attnum)) {
							lc = curlc;
							insert_at = foreach_current_index(curlc);
							break;
						}
						insert_at = foreach_current_index(curlc) + 1;
					}
					ret = true;
				}
				break;
			case ConstraintRelationId:
				rel_oid = ((Form_pg_constraint) GETSTRUCT(tup))->conrelid;
				if ((enr = get_ENR_withoid(queryEnv, rel_oid, ENR_TSQL_TEMP, false))) {
					list_ptr = &enr->md.cattups[ENR_CATTUP_CONSTRAINT];
					ret = true;
					
					switch (op)
					{
						case ENR_OP_ADD:
							insert_at = list_length(enr->md.cattups[ENR_CATTUP_CONSTRAINT]);
							break;
						case ENR_OP_DROP:
						case ENR_OP_UPDATE:
							lc = find_tuple_in_enr_catalog(*list_ptr, tup, catalog_oid);
							break;
					}
				}
				break;
			case StatisticRelationId:
				rel_oid = ((Form_pg_statistic) GETSTRUCT(tup))->starelid;
				if ((enr = get_ENR_withoid(queryEnv, rel_oid, ENR_TSQL_TEMP, false))) {
					Form_pg_statistic tf1, tf2; /* tuple forms*/
					ListCell *curlc;

					list_ptr = &enr->md.cattups[ENR_CATTUP_STATISTIC];
					tf1 = (Form_pg_statistic) GETSTRUCT(tup);
					foreach(curlc, enr->md.cattups[ENR_CATTUP_STATISTIC]) {
						tf2 = (Form_pg_statistic) GETSTRUCT((HeapTuple) lfirst(curlc));
						if (tf2->staattnum >= tf1->staattnum) {
							lc = curlc;
							insert_at = foreach_current_index(curlc) + 1;
							break;
						}
					}
					ret = true;
				}
				break;
			case StatisticExtRelationId:
				rel_oid = ((Form_pg_statistic_ext) GETSTRUCT(tup))->stxrelid;
				if ((enr = get_ENR_withoid(queryEnv, rel_oid, ENR_TSQL_TEMP, false))) {
					Form_pg_statistic_ext tf1, tf2; /* tuple forms*/
					ListCell *curlc;

					list_ptr = &enr->md.cattups[ENR_CATTUP_STATISTIC_EXT];
					tf1 = (Form_pg_statistic_ext) GETSTRUCT(tup);
					foreach(curlc, enr->md.cattups[ENR_CATTUP_STATISTIC_EXT]) {
						tf2 = (Form_pg_statistic_ext) GETSTRUCT((HeapTuple) lfirst(curlc));
						if (tf2->oid >= tf1->oid) {
							lc = curlc;
							insert_at = foreach_current_index(curlc) + 1;
							break;
						}
					}
					ret = true;
				}
				break;
			case SequenceRelationId:
				rel_oid = ((Form_pg_sequence) GETSTRUCT(tup))->seqrelid;
				if ((enr = get_ENR_withoid(queryEnv, rel_oid, ENR_TSQL_TEMP, false))) {
					list_ptr = &enr->md.cattups[ENR_CATTUP_SEQUENCE];
					lc = list_head(enr->md.cattups[ENR_CATTUP_SEQUENCE]);
					ret = true;
				}
				break;
			case AttrDefaultRelationId:
				rel_oid = ((Form_pg_attrdef) GETSTRUCT(tup))->adrelid;
				if ((enr = get_ENR_withoid(queryEnv, rel_oid, ENR_TSQL_TEMP, false))) {
					list_ptr = &enr->md.cattups[ENR_CATTUP_ATTR_DEF_REL];
					ret = true;
					
					if (op == ENR_OP_DROP || op == ENR_OP_UPDATE)
						lc = find_tuple_in_enr_catalog(*list_ptr, tup, catalog_oid);
				}
				break;
			default:
				break;
		}

		/* add/drop/update is possible. Do it now. */
		if (ret)
		{
			/* Tell CommandCounterIncrement() we are about to create some inval messages */
			GetCurrentCommandId(true);

			Assert(queryEnv->memctx);
			oldcxt = MemoryContextSwitchTo(queryEnv->memctx);
			switch (op) {
				case ENR_OP_ADD:
					newtup = heap_copytuple(tup);
					ItemPointerSetInvalid(&newtup->t_self);
					if (track_enr_changes(queryEnv, enr))
						ENRAddUncommittedTupleData(enr, catalog_oid, op, newtup, in_enr_rollback);
					*list_ptr = list_insert_nth(*list_ptr, insert_at, newtup);
					CacheInvalidateENRHeapTuple(catalog_rel, newtup, NULL);
					break;
				case ENR_OP_UPDATE:
					/*
					 * Invalidate the tuple before updating / removing it from the List.
					 * Consider the case when we remove the tuple and cache invalidation
					 * failed, then error handling would try to remove it again but would
					 * crash because entry is gone from the List but we could still find it in the syscache.
					 * If we failed to drop because we failed to invalidate, then subsequent
					 * creation of the same table would fail saying the tuple exists already
					 * which is much better than crashing.
					 */
					oldtup = lfirst(lc);
					if (track_enr_changes(queryEnv, enr))
						ENRAddUncommittedTupleData(enr, catalog_oid, op, oldtup, in_enr_rollback);
					CacheInvalidateENRHeapTuple(catalog_rel, oldtup, tup);
					newtup = heap_copytuple(tup);
					ItemPointerSetInvalid(&newtup->t_self);
					{
						MemoryContextCallback *cb;

						cb = MemoryContextAlloc(TopTransactionContext, sizeof(*cb));
						cb->func = free_replaced_tuple;
						cb->arg = oldtup;
						MemoryContextRegisterResetCallback(TopTransactionContext, cb);
					}
					lfirst(lc) = newtup;
					break;
				case ENR_OP_DROP:
					if (track_enr_changes(queryEnv, enr))
						ENRAddUncommittedTupleData(enr, catalog_oid, op, tup, in_enr_rollback);
					if (!skip_cache_inval)
						CacheInvalidateENRHeapTuple(catalog_rel, tup, NULL);
					tmp = lfirst(lc);
					*list_ptr = list_delete_ptr(*list_ptr, tmp);
					heap_freetuple(tmp);
					break;
				default:
					break;
			}
			MemoryContextSwitchTo(oldcxt);
		}
		queryEnv = ENRNextCatalogEnv(queryEnv);
	}

	return ret;
}

/*
 * Helper for _ENR_tuple_operation
 */
static EphemeralNamedRelation
find_associated_enr(QueryEnvironment *queryEnv, Form_pg_depend entry)
{
	EphemeralNamedRelation depender_object_enr = NULL;
	/*
	 * If the babelfishpg extension is not active, we shouldn't be coming into this
	 * codepath at all. We will silently return NULL and let the caller handle it.
	 */
	if (!find_object_in_enr_hook)
		return NULL;
	
	/*
	 * pg_depend entry depicts a depender object depends on a referenced object.
	 * If the depender object is a non-ENR, we will simply skip adding anything and
	 * return NULL. The caller handles the rest.
	 */
	depender_object_enr = (*find_object_in_enr_hook) (entry->classid, entry->objid, queryEnv);

	if (!depender_object_enr)
		return NULL;

	switch (entry->classid) {
		case RelationRelationId:
		case TypeRelationId:
		{
			return depender_object_enr;
		}
		case ConstraintRelationId:
		case AttrDefaultRelationId:
		{
			EphemeralNamedRelation referenced_object_enr = (*find_object_in_enr_hook) (entry->refclassid, entry->refobjid, queryEnv);

			/*
			 * If both the dependency and dependent objects are in ENR, then we simply return this ENR
			 * so that the caller can add this tuple in ENR's pg_depend catalog.
			 */
			if (referenced_object_enr)
			{
				Assert(referenced_object_enr == depender_object_enr);
				return referenced_object_enr;
			}
			else
			{
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("temporary objects cannot reference permanent non-system objects")));
			}
			break;
		}
		default:
			break;
	}
	return NULL;
}

/*
 * Finds the ENR and the tuple which matches the passed in tuple tosearch by searching
 * the pg_depend catalog by traversing through all the ENRs in the given queryEnvironment.
 */
static EphemeralNamedRelation
find_pg_depend_tuple(QueryEnvironment *qe, HeapTuple tosearch, ListCell** lc)
{
	ListCell *outerlc;
	
	foreach(outerlc, qe->namedRelList)
	{
		EphemeralNamedRelation enr = (EphemeralNamedRelation) lfirst(outerlc);
		if (enr->md.enrtype != ENR_TSQL_TEMP)
			continue;

		*lc = find_tuple_in_enr_catalog(enr->md.cattups[ENR_CATTUP_DEPEND], tosearch, DependRelationId);
		if ((*lc))
			return enr;
	}
	return NULL;
}

/*
 * Drop an ENR entry and delete it from the registered list.
 */
void ENRDropEntry(Oid id)
{
	EphemeralNamedRelation	enr;
	MemoryContext oldcxt;
	QueryEnvironment *queryEnv;

	if ((sql_dialect != SQL_DIALECT_TSQL && !(is_bbf_tds_connection_hook && is_bbf_tds_connection_hook())) || !currentQueryEnv)
		return;

	/* Find the query environment containing the ENR */
	queryEnv = find_ENR_queryEnv(id);
	if (!queryEnv)
		return;

	/* Get the ENR from the found query environment */
	enr = get_ENR_withoid(queryEnv, id, ENR_TSQL_TEMP, false);
	if (!enr)
		return;

	oldcxt = MemoryContextSwitchTo(queryEnv->memctx);
	/* Publish rollback ownership before removing the original list entry. */
	if (track_enr_changes(queryEnv, enr))
	{
		haveRestorableDrops = true;
		enr->md.dropped_subid = GetCurrentSubTransactionId();
		queryEnv->dropped_namedRelList = lappend(queryEnv->dropped_namedRelList, enr);
		queryEnv->namedRelList = list_delete_ptr(queryEnv->namedRelList, enr);
	}
	else
	{
		queryEnv->namedRelList = list_delete_ptr(queryEnv->namedRelList, enr);
		free_ENR(enr);
		pfree(enr);
	}
	MemoryContextSwitchTo(oldcxt);
}

/*
 * Drop all the temp tables registered as ENR in the given query environment.
 */
void
ENRDropTempTables(QueryEnvironment *queryEnv)
{
	ListCell   *lc;
	ObjectAddresses *objects;
	QueryEnvironment *savedScope = scopeDropEnv;

	if (!queryEnv || queryEnv->namedRelList == NIL)
		return;

	/* With transaction support off, start the cleanup after ownership transfers. */
	if (!temp_table_xact_support && !queryEnv->retired)
		return;

	objects = new_object_addresses();
	foreach(lc, queryEnv->namedRelList)
	{
		EphemeralNamedRelation enr = lfirst(lc);
		ObjectAddress object;

		if (enr->md.enrtype != ENR_TSQL_TEMP)
			continue;

		ObjectAddressSet(object, RelationRelationId, enr->md.reliddesc);
		add_exact_object_address(&object, objects);
	}

	PG_TRY();
	{
		scopeDropEnv = queryEnv;
		if (queryEnv->retired)
			invalidate_scope_names();
		performMultipleDeletions(objects, DROP_CASCADE,
								 PERFORM_DELETION_INTERNAL | PERFORM_DELETION_QUIETLY |
								 PERFORM_DELETION_ENR_SCOPE);
	}
	PG_FINALLY();
	{
		scopeDropEnv = savedScope;
		if (queryEnv->retired)
			invalidate_scope_names();
	}
	PG_END_TRY();
	free_object_addresses(objects);
}

/* Called after portals and deferred triggers have finished, before commit. */
void
ENRDrainRetiredScopes(void)
{
	int			savedDialect = sql_dialect;

	if (!retiredEnvs || drainingEnvs)
		return;

	PG_TRY();
	{
		QueryEnvironment *env;

		drainingEnvs = true;
		sql_dialect = SQL_DIALECT_TSQL;
		PushActiveSnapshot(GetCatalogSnapshot(RelationRelationId));
		for (env = retiredEnvs; env; env = env->retiredNext)
			ENRDropTempTables(env);
		PopActiveSnapshot();
	}
	PG_FINALLY();
	{
		sql_dialect = savedDialect;
		drainingEnvs = false;
	}
	PG_END_TRY();
}

/* A normal disconnect need not be followed by another client command. */
static void
ENRCleanupAtExit(int code, Datum arg)
{
	if (code != 0 || retiredEnvs == NULL)
		return;

	/* The regular namespace/extension exit handlers own the active stack. */
	AbortOutOfAnyTransaction();
	if (retiredEnvs == NULL)
		return;
	StartTransactionCommand();
	/* Normal precommit drains just the retired scopes, with a catalog snapshot. */
	CommitTransactionCommand();
	if (retiredEnvs)
		elog(WARNING, "retired temporary relations still in use at session exit");
}

/*
 * Drop all records of the relid from catalog_relation.
 * ie: delete * from catalog_relation where *relid=<relid>
 */
void ENRDropCatalogEntry(Relation catalog_relation, Oid relid)
{
	QueryEnvironment	*queryEnv = currentQueryEnv;
	bool ret = false;
	Oid catalog_oid;
	List	**list_ptr = NULL;
	EphemeralNamedRelation enr;

	catalog_oid = RelationGetRelid(catalog_relation);
	while (queryEnv && !ret)
	{
		switch (catalog_oid) {
			case AttributeRelationId:
				if ((enr = get_ENR_withoid(queryEnv, relid, ENR_TSQL_TEMP, false))) {
					list_ptr = &enr->md.cattups[ENR_CATTUP_ATTRIBUTE];
					ret = true;
				}
				break;
			default:
				ereport(ERROR, (errmsg("Unreachable codepath")));
		}

		if (ret) {
			HeapTuple htup;
			MemoryContext oldcxt;

			Assert(queryEnv->memctx);
			oldcxt = MemoryContextSwitchTo(queryEnv->memctx);

			while (*list_ptr)
			{
				htup = list_nth(*list_ptr, 0);
				*list_ptr = list_delete_ptr(*list_ptr, htup);

				if (track_enr_changes(queryEnv, enr))
					ENRAddUncommittedTupleData(enr, catalog_oid, ENR_OP_DROP, htup, false);

				CacheInvalidateHeapTuple(catalog_relation, htup, NULL);
				heap_freetuple(htup); // heap_copytuple was called during ADD
			}

			MemoryContextSwitchTo(oldcxt);
		}

		queryEnv = ENRNextCatalogEnv(queryEnv);
	}
}

/* Loop through structures in the ENR and make sure to free anything that needs to be freed. */
static void free_ENR(EphemeralNamedRelation enr)
{
	ENRDeleteUncommittedTupleData(InvalidSubTransactionId, enr);
	for (int i = 0; i < ENR_CATTUP_END; i++)
	{
		ListCell   *lc;

		foreach(lc, enr->md.cattups[i])
			heap_freetuple((HeapTuple) lfirst(lc));
		list_free(enr->md.cattups[i]);
	}

	pfree(enr->md.name);
}

/*
 * ENRCommitChanges
 *
 * 1. Free uncommitted tuple data from each ENR, then mark it as committed.
 * 2. Finish freeing ENRs that were dropped in this transaction.
 */
void
ENRCommitChanges(QueryEnvironment *queryEnv)
{
	ListCell 	*lc = NULL;
	MemoryContext oldcxt;

	if (!queryEnv)
		return;

	oldcxt = MemoryContextSwitchTo(queryEnv->memctx);

	foreach(lc, queryEnv->namedRelList)
	{
		EphemeralNamedRelation enr = (EphemeralNamedRelation) lfirst(lc);

		if (enr->md.enrtype != ENR_TSQL_TEMP || !enr->md.is_bbf_temp_table)
			continue;

		ENRDeleteUncommittedTupleData(InvalidSubTransactionId, enr);
		enr->md.is_committed = true;
	}

	lc = NULL;

	foreach(lc, queryEnv->dropped_namedRelList)
	{
		EphemeralNamedRelation enr = (EphemeralNamedRelation) lfirst(lc);

		free_ENR(enr);
		pfree(enr);
	}

	list_free(queryEnv->dropped_namedRelList);
	queryEnv->dropped_namedRelList = NIL;

	MemoryContextSwitchTo(oldcxt);
}


/*
 * An active #table does not receive commit bookkeeping with the GUC off.
 * After retirement the physical creation xact determines delete-on-abort.
 */
static bool
enr_created_in_xact(QueryEnvironment *env, EphemeralNamedRelation enr)
{
	return !enr->md.is_committed &&
		(!env->retired || enr->createdLxid == MyProc->vxid.lxid);
}

/*
 * ENRRollbackChanges
 * 
 * NB: This will also be called when an error occurs for transaction rollback. 
 * 1. Move any ENRs that were dropped back into the main ENR list.
 * 2. Iterate through the ENR list and for each ENR, go through uncommitted tuples
 *    and perform the opposite operation to restore it.
 * 3. Finally, clean up the uncommitted tuple list and perform all the necessary deletions
 *    last to avoid potential for any dependency issues.
 */
void
ENRRollbackChanges(QueryEnvironment *queryEnv)
{
	ListCell 	*lc;
	List *enrs_to_drop = NIL;
	MemoryContext oldcxt;

	if (!queryEnv)
		return;

	oldcxt = MemoryContextSwitchTo(queryEnv->memctx);

	/* Add back any ENRs that must be restored. */
	foreach (lc, queryEnv->dropped_namedRelList)
	{
		EphemeralNamedRelation enr = (EphemeralNamedRelation) lfirst(lc);

		Assert(enr->md.enrtype == ENR_TSQL_TEMP);
		Assert(enr->md.is_bbf_temp_table);

		queryEnv->namedRelList = lappend(queryEnv->namedRelList, enr);
		queryEnv->dropped_namedRelList = foreach_delete_current(queryEnv->dropped_namedRelList, lc);
		enr->md.dropped_subid = InvalidSubTransactionId;
	}

	/*
	 * Loop through the registered ENRs to process each.
	 */
	foreach(lc, queryEnv->namedRelList)
	{
		EphemeralNamedRelation enr = (EphemeralNamedRelation) lfirst(lc);

		if (enr->md.enrtype != ENR_TSQL_TEMP || !enr->md.is_bbf_temp_table)
			continue;

		if (enr_created_in_xact(queryEnv, enr))
		{
			enrs_to_drop = lappend(enrs_to_drop, enr);
			continue;
		}

		for (int i = 0; i < ENR_CATTUP_END; i++)
		{
			List *uncommitted_cattups = enr->md.uncommitted_cattups[i];
			ListCell *lc2;

			foreach(lc2, uncommitted_cattups)
			{
				ENRUncommittedTuple uncommitted_tup = (ENRUncommittedTuple) lfirst(lc2);

				ENRRollbackUncommittedTuple(queryEnv, uncommitted_tup);
			}
		}

		ENRDeleteUncommittedTupleData(InvalidSubTransactionId, enr);
	}

	/* Finally, clean up any ENRs that must be deleted. */
	foreach(lc, enrs_to_drop)
	{
		EphemeralNamedRelation enr = (EphemeralNamedRelation) lfirst(lc);
		queryEnv->namedRelList = list_delete(queryEnv->namedRelList, enr);
		free_ENR(enr);
		pfree(enr);
	}
	list_free(enrs_to_drop);
	MemoryContextSwitchTo(oldcxt);
}

/* This is used when rolling back a subtransaction. */
/* It is similar to ENRRollback */
void ENRRollbackSubtransaction(SubTransactionId subid, QueryEnvironment *queryEnv)
{
	ListCell 	*lc;
	List *enrs_to_drop = NIL;
	MemoryContext oldcxt;

	if (!queryEnv)
		return;

	oldcxt = MemoryContextSwitchTo(queryEnv->memctx);

	/* Add back any ENRs that must be restored. */
	foreach (lc, queryEnv->dropped_namedRelList)
	{
		EphemeralNamedRelation enr = (EphemeralNamedRelation) lfirst(lc);

		Assert(enr->md.enrtype == ENR_TSQL_TEMP);
		Assert(enr->md.is_bbf_temp_table);

		/* If this was dropped in the current subtransaction, then we must restore it. */
		if (enr->md.dropped_subid != InvalidSubTransactionId && enr->md.dropped_subid >= subid) // 4
		{
			queryEnv->namedRelList = lappend(queryEnv->namedRelList, enr);		
			queryEnv->dropped_namedRelList = foreach_delete_current(queryEnv->dropped_namedRelList, lc);
			enr->md.dropped_subid = InvalidSubTransactionId;
		}
	}

	/*
	 * Loop through the registered ENRs to process each.
	 */
	foreach(lc, queryEnv->namedRelList)
	{
		EphemeralNamedRelation enr = (EphemeralNamedRelation) lfirst(lc);

		if (enr->md.enrtype != ENR_TSQL_TEMP || !enr->md.is_bbf_temp_table)
			continue;

		if (enr_created_in_xact(queryEnv, enr) && enr->md.created_subid >= subid)
		{
			enrs_to_drop = lappend(enrs_to_drop, enr);
			continue;
		}

		for (int i = 0; i < ENR_CATTUP_END; i++)
		{
			List *uncommitted_cattups = enr->md.uncommitted_cattups[i];
			ListCell *lc2;

			foreach(lc2, uncommitted_cattups)
			{
				ENRUncommittedTuple uncommitted_tup = (ENRUncommittedTuple) lfirst(lc2);

				if (uncommitted_tup->subid < subid)
					continue;

				ENRRollbackUncommittedTuple(queryEnv, uncommitted_tup);
			}
		}

		ENRDeleteUncommittedTupleData(subid, enr);
	}

	/* Finally, clean up any ENRs that must be deleted. */
	foreach(lc, enrs_to_drop)
	{
		EphemeralNamedRelation enr = (EphemeralNamedRelation) lfirst(lc);

		queryEnv->namedRelList = list_delete(queryEnv->namedRelList, enr);
		free_ENR(enr);
		pfree(enr);
	}
	list_free(enrs_to_drop);
	MemoryContextSwitchTo(oldcxt);
}

/*
 * Rollback may run after the caller has restored the PostgreSQL dialect.
 * Undo targets are identified by OID and can belong to any enclosing or
 * retired scope.  A subcommit preserves the original increasing subids:
 * an outer savepoint rolls back every entry at or above its own subid.
 */
void
ENRFinishTransaction(bool commit, SubTransactionId subid)
{
	QueryEnvironment *env;
	QueryEnvironment **link;
	int			savedDialect = sql_dialect;

	/*
	 * Keep the historical GUC behavior for the active stack.  A detached
	 * scope has no caller left to clean it and follows the storage xact.
	 * If undo was recorded while the GUC was on, keep the conservative
	 * allocation fallback while active scopes skip transaction processing.
	 */
	if (subid == InvalidSubTransactionId &&
		(temp_table_xact_support || !has_existing_enr_relations()))
		haveRestorableDrops = false;

	env = temp_table_xact_support ? currentQueryEnv : retiredEnvs;
	if (!env)
		return;

	PG_TRY();
	{
		sql_dialect = SQL_DIALECT_TSQL;
		for (; env; env = ENRNextCatalogEnv(env))
		{
			if (commit)
				ENRCommitChanges(env);
			else if (subid == InvalidSubTransactionId)
				ENRRollbackChanges(env);
			else
				ENRRollbackSubtransaction(subid, env);
		}
	}
	PG_FINALLY();
	{
		sql_dialect = savedDialect;
	}
	PG_END_TRY();

	link = &retiredEnvs;
	while (*link)
	{
		env = *link;
		if (env->namedRelList == NIL && env->dropped_namedRelList == NIL)
		{
			*link = env->retiredNext;
			pfree(env);
		}
		else
			link = &env->retiredNext;
	}
}

/*
 * Allocation policy only.  The allocator must exclude its current buffer
 * interval explicitly when using the global OID counter (which can wrap).
 * UseTempOidBuffer() also controls pgstat and invalidations and must not
 * change when an environment is retired.
 */
bool
ENRUseRegularOidAllocator(void)
{
	return retiredEnvs != NULL || haveRestorableDrops;
}

/*
 * Store uncommitted tuple metadata in ENR.
 */
static void
ENRAddUncommittedTupleData(EphemeralNamedRelation enr, Oid catoid, ENRTupleOperationType op, HeapTuple tup, bool in_enr_rollback)
{
	ENRUncommittedTuple uncommitted_tup;
	List **list_ptr = NULL;
	
	if (in_enr_rollback)
		return;

	if (op == ENR_OP_DROP)
		haveRestorableDrops = true;
	
	uncommitted_tup = (ENRUncommittedTuple) palloc0(sizeof(ENRUncommittedTupleData));
	uncommitted_tup->catalog_oid = catoid;
	uncommitted_tup->optype = op;
	uncommitted_tup->tup = heap_copytuple(tup);
	uncommitted_tup->subid = GetCurrentSubTransactionId();

	switch (catoid)
	{
		case RelationRelationId:
			list_ptr = &enr->md.uncommitted_cattups[ENR_CATTUP_CLASS];
			break;
		case DependRelationId:
			list_ptr = &enr->md.uncommitted_cattups[ENR_CATTUP_DEPEND];
			break;
		case SharedDependRelationId:
			list_ptr = &enr->md.uncommitted_cattups[ENR_CATTUP_SHDEPEND];
			break;
		case IndexRelationId:
			list_ptr = &enr->md.uncommitted_cattups[ENR_CATTUP_INDEX];
			break;
		case TypeRelationId:
			/* Composite type */
			if (((Form_pg_type) GETSTRUCT(tup))->typelem == InvalidOid) {
				list_ptr = &enr->md.uncommitted_cattups[ENR_CATTUP_TYPE];
				break;
			/* Array type */
			} else {
				list_ptr = &enr->md.uncommitted_cattups[ENR_CATTUP_ARRAYTYPE];
				break;
			}
		case AttributeRelationId:
			list_ptr = &enr->md.uncommitted_cattups[ENR_CATTUP_ATTRIBUTE];
			break;
		case ConstraintRelationId:
			list_ptr = &enr->md.uncommitted_cattups[ENR_CATTUP_CONSTRAINT];
			break;
		case StatisticRelationId:
			list_ptr = &enr->md.uncommitted_cattups[ENR_CATTUP_STATISTIC];
			break;
		case StatisticExtRelationId:
			list_ptr = &enr->md.uncommitted_cattups[ENR_CATTUP_STATISTIC_EXT];
			break;
		case SequenceRelationId:
			list_ptr = &enr->md.uncommitted_cattups[ENR_CATTUP_SEQUENCE];
			break;
		case AttrDefaultRelationId:
			list_ptr = &enr->md.uncommitted_cattups[ENR_CATTUP_ATTR_DEF_REL];
			break;
		default:
			/* Shouldn't reach here */
			elog(ERROR, "Did not find matching ENR catalog entry for catoid %d", catoid);
			break;
	}

	/*
	 * lcons here takes the length of the list, so it is less efficient than lappend. 
	 * However, we want the uncommitted_tup order to behave more like a stack to 
	 * process ROLLBACK in the right order of operations. 
	 */
	*list_ptr = lcons(uncommitted_tup, *list_ptr);
}

/*
 * Clean up all uncommitted tuple data from this ENR.
 * 
 * This is called on COMMIT, to wipe unnecessary uncommitted tuple data away
 * and on ROLLBACK, once the changes have been rolled back. 
 */
static void
ENRDeleteUncommittedTupleData(SubTransactionId subid, EphemeralNamedRelation enr)
{
	for (int i = 0; i < ENR_CATTUP_END; i++)
	{
		ListCell *lc;

		foreach(lc, enr->md.uncommitted_cattups[i])
		{
			ENRUncommittedTuple uncommitted_tup = (ENRUncommittedTuple) lfirst(lc);

			if (subid != InvalidSubTransactionId && uncommitted_tup->subid < subid)
				continue;

			heap_freetuple(uncommitted_tup->tup);
			pfree(uncommitted_tup);

			enr->md.uncommitted_cattups[i] = foreach_delete_current(enr->md.uncommitted_cattups[i], lc);
		}
		if (subid == InvalidSubTransactionId)
		{
			list_free(enr->md.uncommitted_cattups[i]);
			enr->md.uncommitted_cattups[i] = NIL;
		}
	}
}

/*
 * Helper function - finish the ROLLBACK processing for a single uncommitted_tup entry.
 */
static void
ENRRollbackUncommittedTuple(QueryEnvironment *queryEnv, ENRUncommittedTuple uncommitted_tup)
{
	Relation rel;
	bool skip_cache_inval = false;

	if (!OidIsValid(uncommitted_tup->catalog_oid) || !HeapTupleIsValid(uncommitted_tup->tup))
	{
		elog(WARNING, "Invalid temp table entries were found during ROLLBACK");
		return;
	}

	if (uncommitted_tup->catalog_oid == IndexRelationId && uncommitted_tup->optype == ENR_OP_ADD)
	{
		/*
		* We skip invalidating IndexRelationId on drop (ie committed table, index created in transaction) 
		* because it will be taken care of when the index itself is dropped - otherwise we risk
		* throwing an error because the entry is already wiped away.
		*/
		
		Form_pg_index idx_form = (Form_pg_index) GETSTRUCT(uncommitted_tup->tup);
		if (get_ENR_withoid(queryEnv, idx_form->indrelid, ENR_TSQL_TEMP, false))
		{
			skip_cache_inval = true;
		}
	}

	rel = relation_open(uncommitted_tup->catalog_oid, RowExclusiveLock);

	switch(uncommitted_tup->optype)
	{
		/* Peform the opposite operation as the saved optype. */
		case ENR_OP_ADD:
			_ENR_tuple_operation(rel, uncommitted_tup->tup, ENR_OP_DROP, skip_cache_inval, true);
			break;
		case ENR_OP_UPDATE:
			_ENR_tuple_operation(rel, uncommitted_tup->tup, ENR_OP_UPDATE, skip_cache_inval, true);
			break;
		case ENR_OP_DROP:
			_ENR_tuple_operation(rel, uncommitted_tup->tup, ENR_OP_ADD, skip_cache_inval, true);
			break;
	}
	relation_close(rel, RowExclusiveLock);
}

/*
 * Catcache invalidations are classified at their source in inval.c.
 * The existing relcache message carries its own local-only bit.
 */
bool
SIMessageIsForTempTable(const SharedInvalidationMessage *msg)
{
	return sql_dialect == SQL_DIALECT_TSQL && temp_oid_buffer_size != 0 &&
		msg->id == SHAREDINVALRELCACHE_ID && msg->rc.local_only;
}

/* Simple wrapper for Table Variable checks */
bool IsTsqlTableVariable(Relation relation)
{
	return sql_dialect == SQL_DIALECT_TSQL 
		&& relation
		&& relation->rd_rel->relpersistence == RELPERSISTENCE_TEMP 
		&& strlen(relation->rd_rel->relname.data) >= 1 
		&& relation->rd_rel->relname.data[0] == '@';
}

/* Simple wrapper for Temp Table checks */
bool IsTsqlTempTable(char relpersistence)
{
	return sql_dialect == SQL_DIALECT_TSQL 
		&& relpersistence == RELPERSISTENCE_TEMP;
}

/* 
 * Simple check for whether to use temp OID buffer.
 */
bool UseTempOidBuffer(void)
{
	return sql_dialect == SQL_DIALECT_TSQL 
		&& GetNewTempOidWithIndex_hook 
		&& temp_oid_buffer_size > 0;
}

/* Simple check for whether to use temp OID buffer given an existing OID. */
bool UseTempOidBufferForOid(Oid relId)
{
	return UseTempOidBuffer()
		&& GetENRTempTableWithOid(relId, false);
}

bool has_existing_enr_relations(void)
{
	QueryEnvironment *queryEnv = currentQueryEnv;

	while (queryEnv)
	{
		if (queryEnv->namedRelList != NIL || queryEnv->dropped_namedRelList != NIL)
			return true;

		queryEnv = queryEnv->parentEnv;
	}

	return retiredEnvs != NULL;
}

/*
 * get_toast_parent_oid
 *
 * Extract parent table OID from temp toast table name.
 * Toast table names follow the pattern "#pg_toast_<parent_rel_oid>" for temp tables
 * or "@pg_toast_<parent_rel_oid>" for table variables.
 * Returns the parent OID, or InvalidOid if the name doesn't match either pattern.
 */
Oid
get_toast_parent_oid(const char *relname)
{
	if (strncmp(relname, BBF_TEMP_TOAST_PREFIX, BBF_TOAST_PREFIX_LEN) == 0 ||
		strncmp(relname, BBF_TABLEVAR_TOAST_PREFIX, BBF_TOAST_PREFIX_LEN) == 0)
		return (Oid) strtoul(relname + BBF_TOAST_PREFIX_LEN, NULL, BASE_10);
	return InvalidOid;
}

/*
 * find_ENR_queryEnv
 *
 * Find the query environment where an ENR with the given OID is registered.
 * Searches from currentQueryEnv up through parent environments.
 * Returns the queryEnv where the ENR is found, or NULL if not found.
 */
QueryEnvironment *
find_ENR_queryEnv(Oid relid)
{
	QueryEnvironment *qe = currentQueryEnv;

	while (qe)
	{
		if (get_ENR_withoid(qe, relid, ENR_TSQL_TEMP, false))
			return qe;
		qe = ENRNextCatalogEnv(qe);
	}

	return NULL;
}

/*-------------------------------------------------------------------------
 * xact_internal.h
 *    Private commit record interface shared by xact.c and twophase.c.
 *
 * Portions Copyright (c) 2026, PGSTY PTE. LTD.
 * Maintainer: PGSTY
 *-------------------------------------------------------------------------
 */
#ifndef XACT_INTERNAL_H
#define XACT_INTERNAL_H

#include "access/xact.h"

extern XLogRecPtr XactLogCommitRecordInternal(TimestampTz commit_time,
											  int nsubxacts, TransactionId *subxacts,
											  int nrels, RelFileLocator *rels,
											  int ndroppedstats,
											  xl_xact_stats_item *droppedstats,
											  int nmsgs, SharedInvalidationMessage *msgs,
											  bool relcacheInval,
											  int xactflags,
											  TransactionId twophase_xid,
											  const char *twophase_gid,
											  int nsubts, const char *subts,
											  TimestampTz *logged_time);

#endif							/* XACT_INTERNAL_H */

/*-------------------------------------------------------------------------
 *
 * backup_page.h
 *	  Online basebackup page-decoder provider interface for custom storage managers.
 *
 * Portions Copyright (c) 2026, PGSTY PTE. LTD.
 * Maintained by Ruohang Feng @ PGSTY (rh@vonng.com)
 *
 * IDENTIFICATION
 *	  src/include/storage/backup_page.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef BACKUP_PAGE_H
#define BACKUP_PAGE_H

#include "common/relpath.h"
#include "storage/block.h"
#include "storage/relfilelocator.h"

#define BACKUP_PAGE_DECODER_ABI_VERSION 1

/*
 * Decode one BLCKSZ page in-place inside caller-owned scratch memory before
 * online backup checksum verification.  The implementation must not modify
 * blocks outside the BLCKSZ scratch buffer.
 */
typedef void (*backup_page_decode_cb) (void *file_ctx,
									   ForkNumber forknum,
									   BlockNumber blkno,
									   char *page);

/*
 * Storage-manager backup page decoder provider registered during
 * shared_preload_libraries initialization.
 *
 * Lifecycle during an online BASE_BACKUP with VERIFY_CHECKSUMS enabled:
 *   1. Before do_pg_backup_start(), basebackup.c verifies that a compatible
 *      provider is registered for the active custom smgr (checked via
 *      abi_version, struct_size, smgr_name, and non-NULL prepare_file).
 *   2. begin_backup() (optional, nullable) is called once before backup setup
 *      and do_pg_backup_start().
 *   3. For each relation file opened by sendFile(), prepare_file() is called
 *      to obtain a decode_fn callback and optional opaque file_ctx.  When a
 *      relation is unencrypted, prepare_file() sets *decode_fn = NULL and
 *      *file_ctx = NULL.  Any key material or metadata validation must finish
 *      before prepare_file() returns without holding long-lived LWLocks.
 *   4. release_file() (optional, nullable) is invoked in a PG_FINALLY block
 *      when sendFile() finishes or aborts whenever *file_ctx != NULL, and must
 *      wipe/free file_ctx.
 *   5. end_backup() (optional, nullable) is invoked in a PG_FINALLY block at
 *      the end of SendBaseBackup() whenever begin_backup() succeeded (or was
 *      NULL), regardless of whether begin_backup() returned NULL or whether
 *      subsequent setup or perform_base_backup() errors or aborts.
 *
 * Scratch buffers (PGAlignedBlock) used for per-page decoding are owned and
 * explicitly zeroed by basebackup.c so archive tar streams and manifest hashes
 * always see only the original on-disk bytes.
 */
typedef struct BackupPageDecoderProvider
{
	uint32		abi_version;
	Size		struct_size;
	const char *smgr_name;

	void	   *(*begin_backup) (void);
	void		(*end_backup) (void *backup_ctx);
	void		(*prepare_file) (void *backup_ctx,
								 const RelFileLocator *rlocator,
								 ForkNumber forknum,
								 backup_page_decode_cb *decode_fn,
								 void **file_ctx);
	void		(*release_file) (void *backup_ctx, void *file_ctx);
} BackupPageDecoderProvider;

extern PGDLLIMPORT const BackupPageDecoderProvider *backup_page_decoder_provider;

extern void RegisterBackupPageDecoderProvider(const BackupPageDecoderProvider *provider);

#endif							/* BACKUP_PAGE_H */

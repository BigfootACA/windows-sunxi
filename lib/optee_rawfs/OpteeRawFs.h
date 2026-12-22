/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * A small file store for OP-TEE's REE FS on a raw area of the boot medium
 * (right after the FD), shared by every normal-world supplicant: the UEFI
 * DXE driver, the Windows driver and the Linux tee-supplicant backend. All
 * three must see the same bytes, so this file is plain C99 with no
 * environment types; the caller provides block I/O.
 *
 * OP-TEE encrypts and hash-trees its REE FS files itself, and writes new
 * versions of its blocks to alternate slots, so this layer only has to keep
 * its own metadata consistent:
 *   block 0, 1   two copies of the table (A/B), each with a generation and
 *                a CRC32; a change is written to the older copy, so a torn
 *                write leaves the other one valid;
 *   block 2..    data, chained per file through the table's next[] array.
 * Blocks are RAWFS_BLOCK bytes; the area holds 3..RAWFS_MAX_BLOCKS blocks.
 * The table is stored little-endian as laid out below (all users are LE).
 *
 * The operations follow OPTEE_RPC_CMD_FS: open, create, read, write,
 * truncate, remove, rename, readdir. A file handle is the table index.
 */
#ifndef OPTEE_RAW_FS_H_
#define OPTEE_RAW_FS_H_

#include <stddef.h>
#include "OpteeRawFsInt.h"

/* Compile-time check; MSVC in C mode has no _Static_assert. */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define RAWFS_STATIC_ASSERT(c, m) _Static_assert(c, m)
#else
#define RAWFS_CAT2_(a, b) a##b
#define RAWFS_CAT_(a, b)  RAWFS_CAT2_(a, b)
#define RAWFS_STATIC_ASSERT(c, m) \
  typedef char RAWFS_CAT_(rawfs_static_assert_, __LINE__)[(c) ? 1 : -1]
#endif

#define RAWFS_BLOCK        4096u
#define RAWFS_MAX_BLOCKS   512u     /* 2 MiB at most */
#define RAWFS_MAX_FILES    48u
#define RAWFS_NAME_MAX     47u      /* OP-TEE names: "dirf.db", hex numbers */
#define RAWFS_MAGIC        0x53465254u /* "TRFS" */
#define RAWFS_VERSION      1u

#define RAWFS_OK           0
#define RAWFS_ENOENT       (-2)
#define RAWFS_EIO          (-5)
#define RAWFS_EBADF        (-9)
#define RAWFS_EEXIST       (-17)
#define RAWFS_EINVAL       (-22)
#define RAWFS_ENOSPC       (-28)
#define RAWFS_ENAMETOOLONG (-36)

typedef struct {
  void *ctx;
  /* Read / write `count` whole blocks starting at block `lba` of the area. */
  int (*read)(void *ctx, uint32_t lba, uint32_t count, void *buf);
  int (*write)(void *ctx, uint32_t lba, uint32_t count, const void *buf);
} RAWFS_DEV;

#define RAWFS_FREE  0x0000u   /* next[]: block is free */
#define RAWFS_END   0xFFFFu   /* next[]: last block of a file */

typedef struct {
  char     name[RAWFS_NAME_MAX + 1];
  uint32_t size;               /* bytes */
  uint16_t first;              /* first data block, RAWFS_END if empty */
  uint16_t used;               /* 1 = entry in use */
  uint32_t reserved;
} RAWFS_ENTRY;                 /* 60 bytes */

typedef struct {
  uint32_t    magic;
  uint32_t    version;
  uint32_t    generation;
  uint32_t    blocks;          /* blocks in the area, table included */
  RAWFS_ENTRY files[RAWFS_MAX_FILES];
  uint16_t    next[RAWFS_MAX_BLOCKS];
  uint32_t    crc;             /* CRC32 of everything before it */
} RAWFS_TABLE;

typedef struct {
  RAWFS_DEV   dev;
  RAWFS_TABLE t;
  uint32_t    slot;            /* 0 or 1: copy the table was loaded from */
  uint8_t     buf[RAWFS_BLOCK];
} RAWFS;

/* Mount; with `format` != 0 an area without a valid table is formatted. */
int rawfs_mount(RAWFS *fs, const RAWFS_DEV *dev, uint32_t blocks, int format);
int rawfs_open(RAWFS *fs, const char *name, int create);  /* >= 0: handle */
int rawfs_read(RAWFS *fs, int fd, uint32_t off, void *buf, uint32_t len, uint32_t *got);
int rawfs_write(RAWFS *fs, int fd, uint32_t off, const void *buf, uint32_t len);
int rawfs_truncate(RAWFS *fs, int fd, uint32_t len);
int rawfs_size(RAWFS *fs, int fd, uint32_t *size);
int rawfs_remove(RAWFS *fs, const char *name);
int rawfs_rename(RAWFS *fs, const char *from, const char *to, int overwrite);
/* Name of the `index`-th file (0-based, in table order); ENOENT past the end. */
int rawfs_readdir(RAWFS *fs, uint32_t index, char *name, size_t name_len);
uint32_t rawfs_crc32(const void *data, size_t len);

#endif

/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * OPTEE_RPC_CMD_FS (OP-TEE REE FS requests) served from OpteeRawFs, shared
 * by the UEFI, Windows and Linux supplicants. The caller turns the RPC's
 * struct optee_msg_param array into SUPP_PARAMs (memrefs resolved to
 * addresses it can touch) and copies values and memref sizes back after.
 * Layouts follow optee_os core/include/optee_rpc_cmd.h (OPTEE_RPC_FS_*).
 */
#ifndef OPTEE_SUPP_FS_H_
#define OPTEE_SUPP_FS_H_

#include "OpteeRawFs.h"

/* struct optee_msg_param attribute types (optee_msg.h) */
#define SUPP_ATTR_NONE          0x0u
#define SUPP_ATTR_VALUE_INPUT   0x1u
#define SUPP_ATTR_VALUE_OUTPUT  0x2u
#define SUPP_ATTR_VALUE_INOUT   0x3u
#define SUPP_ATTR_MEM_INPUT     0x5u   /* RMEM or TMEM, already resolved */
#define SUPP_ATTR_MEM_OUTPUT    0x6u
#define SUPP_ATTR_MEM_INOUT     0x7u

/* TEE_Result values returned in optee_msg_arg.ret */
#define SUPP_TEE_SUCCESS             0x00000000u
#define SUPP_TEE_ERROR_GENERIC       0xFFFF0000u
#define SUPP_TEE_ERROR_BAD_PARAMS    0xFFFF0006u
#define SUPP_TEE_ERROR_ITEM_NOT_FOUND 0xFFFF0008u
#define SUPP_TEE_ERROR_OUT_OF_MEMORY 0xFFFF000Cu
#define SUPP_TEE_ERROR_SHORT_BUFFER          0xFFFF0010u
#define SUPP_TEE_ERROR_STORAGE_NO_SPACE      0xFFFF3041u
#define SUPP_TEE_ERROR_STORAGE_NOT_AVAILABLE 0xF0100003u

typedef struct {
  uint32_t attr;       /* SUPP_ATTR_*; memrefs use MEM_* whatever their kind */
  uint64_t a, b, c;    /* value */
  void    *buf;        /* memref */
  uint64_t size;       /* memref size; updated for outputs */
} SUPP_PARAM;

#define SUPP_FS_MAX_DIRS  4u

typedef struct {
  RAWFS   *fs;
  uint32_t dir_next[SUPP_FS_MAX_DIRS];   /* readdir position + 1; 0 = closed */
} SUPP_FS;

/* Serve one OPTEE_RPC_CMD_FS request; returns the TEE_Result for .ret. */
uint32_t supp_fs_handle(SUPP_FS *s, SUPP_PARAM *p, uint32_t count);

#endif

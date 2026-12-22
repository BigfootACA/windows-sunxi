/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Minimal OP-TEE message-ABI client with an RPC loop, for supplicants that
 * have no OS TEE driver (UEFI, Windows). Plain C99; the caller provides the
 * SMC, the static shared memory window (OPTEE_SMC_GET_SHM_CONFIG, minus
 * anything else living in it, e.g. the fTPM CRB) and the storage back ends.
 *
 * Handled RPCs: RPC_ALLOC / RPC_FREE / FOREIGN_INTR, and RPC_CMD with
 * SHM_ALLOC, SHM_FREE, FS (OpteeSuppFs), GET_TIME, SUSPEND, NOTIFICATION
 * (SEND only). RPMB (legacy and PROBE/FRAMES) is answered NOT_SUPPORTED:
 * the fTPM NV lives in REE FS only (user decision 2026-12-14, no UFS/eMMC
 * RPMB), and optee_os is built with CFG_RPMB_FS=n. Memrefs are TMEM with physical
 * addresses inside the window (static SHM, no registered memory).
 * Register and structure layouts: optee_os optee_smc.h, optee_msg.h,
 * optee_rpc_cmd.h.
 */
#ifndef OPTEE_MSG_CLIENT_H_
#define OPTEE_MSG_CLIENT_H_

#include "OpteeSuppFs.h"

#define OMC_SMC_CALL_WITH_ARG      0x32000004u
#define OMC_SMC_RETURN_FROM_RPC    0x32000003u
#define OMC_SMC_RETURN_OK          0x0u
#define OMC_SMC_RETURN_ETHREAD_LIMIT 0x1u
#define OMC_SMC_RPC_PREFIX         0xFFFF0000u
#define OMC_RPC_ALLOC              0xFFFF0000u
#define OMC_RPC_FREE               0xFFFF0002u
#define OMC_RPC_FOREIGN_INTR       0xFFFF0004u
#define OMC_RPC_CMD                0xFFFF0005u

#define OMC_ATTR_VALUE_INPUT       0x1u
#define OMC_ATTR_VALUE_OUTPUT      0x2u
#define OMC_ATTR_VALUE_INOUT       0x3u
#define OMC_ATTR_TMEM_INPUT        0x9u
#define OMC_ATTR_TMEM_OUTPUT       0xAu
#define OMC_ATTR_TMEM_INOUT        0xBu
#define OMC_ATTR_TYPE_MASK         0xFFu
#define OMC_ATTR_META              0x100u

#define OMC_CMD_OPEN_SESSION       0u
#define OMC_CMD_INVOKE_COMMAND     1u
#define OMC_CMD_CLOSE_SESSION      2u

#define OMC_RPC_CMD_RPMB           1u
#define OMC_RPC_CMD_FS             2u
#define OMC_RPC_CMD_GET_TIME       3u
#define OMC_RPC_CMD_NOTIFICATION   4u
#define OMC_RPC_CMD_SUSPEND        5u
#define OMC_RPC_CMD_SHM_ALLOC      6u
#define OMC_RPC_CMD_SHM_FREE       7u
#define OMC_RPC_CMD_RPMB_PROBE_RESET 22u     /* refused, see above */
#define OMC_RPC_CMD_RPMB_PROBE_NEXT 23u
#define OMC_RPC_CMD_RPMB_FRAMES    24u

#define OMC_TEE_ERROR_NOT_SUPPORTED 0xFFFF000Au
#define OMC_TEE_ERROR_COMMUNICATION 0xFFFF000Eu
#define OMC_TEE_ERROR_BUSY         0xFFFF000Du
#define OMC_LOGIN_REE_KERNEL       0x80000000u

#define OMC_MAX_PARAMS             4u
#define OMC_MAX_ALLOCS             32u

typedef struct {
  uint64_t attr;
  union {
    struct { uint64_t buf_ptr, size, shm_ref; } tmem;
    struct { uint64_t a, b, c; } value;
  } u;
} OMC_PARAM;                                 /* struct optee_msg_param */

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4200)
#endif
typedef struct {
  uint32_t cmd, func, session, cancel_id, pad, ret, ret_origin, num_params;
  OMC_PARAM params[];
} OMC_ARG;                                   /* struct optee_msg_arg */
#ifdef _MSC_VER
#pragma warning(pop)
#endif

typedef struct {
  void *ctx;
  /* SMC with a0..a7 in, a0..a7 out. */
  void (*smc)(void *ctx, uint64_t regs[8]);
  /* Wall clock for GET_TIME (may be NULL: 0). */
  void (*get_time)(void *ctx, uint64_t *seconds, uint64_t *nanoseconds);
  /* SUSPEND: sleep this many milliseconds (may be NULL). */
  void (*sleep_ms)(void *ctx, uint32_t ms);
} OMC_OPS;

typedef struct {
  OMC_OPS  ops;
  uint64_t shm_pa;       /* the window this client may allocate from */
  uint64_t shm_size;
  uint8_t *shm_va;       /* its mapping */
  struct { uint64_t pa, size; } allocs[OMC_MAX_ALLOCS];
  SUPP_FS  fs;           /* .fs = NULL: FS requests are refused */
} OMC;

/* One parameter the caller passes to open / invoke: value or a buffer it owns. */
typedef struct {
  uint32_t attr;         /* OMC_ATTR_VALUE_* or OMC_ATTR_TMEM_*, NONE = 0 */
  uint64_t a, b, c;
  void    *buf;          /* TMEM: copied through the shared window */
  uint64_t size;         /* TMEM: in = buffer size, out = size the TEE set */
} OMC_USER_PARAM;

void     omc_init(OMC *c, const OMC_OPS *ops, uint64_t shm_pa, void *shm_va, uint64_t shm_size, RAWFS *fs);
/* Shared-memory allocator (exported for tests). */
uint64_t omc_shm_alloc(OMC *c, uint64_t size);   /* 0 = none */
void     omc_shm_free(OMC *c, uint64_t pa);
void    *omc_shm_va(OMC *c, uint64_t pa, uint64_t size);   /* NULL if outside */

/* Return the TEE_Result (origin in *origin, may be NULL). */
uint32_t omc_open_session(OMC *c, const uint8_t uuid[16], OMC_USER_PARAM *p, uint32_t n,
                          uint32_t *session, uint32_t *origin);
uint32_t omc_invoke(OMC *c, uint32_t session, uint32_t func, OMC_USER_PARAM *p, uint32_t n,
                    uint32_t *origin);
uint32_t omc_close_session(OMC *c, uint32_t session);

#endif

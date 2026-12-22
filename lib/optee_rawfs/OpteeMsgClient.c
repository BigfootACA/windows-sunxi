/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * OP-TEE message-ABI client with an RPC loop; see OpteeMsgClient.h.
 */
#include "OpteeMsgClient.h"

#include "OpteeRawFsPort.h"

#define SHM_ALIGN  4096u

RAWFS_STATIC_ASSERT(sizeof(OMC_PARAM) == 32, "optee_msg_param layout");
RAWFS_STATIC_ASSERT(sizeof(OMC_ARG) == 32, "optee_msg_arg header layout");

static uint64_t align_up(uint64_t v) { return (v + SHM_ALIGN - 1u) & ~(uint64_t)(SHM_ALIGN - 1u); }

void omc_init(OMC *c, const OMC_OPS *ops, uint64_t shm_pa, void *shm_va, uint64_t shm_size, RAWFS *fs)
{
  memset(c, 0, sizeof(*c));
  c->ops = *ops;
  /* use only whole pages of the window */
  const uint64_t start = align_up(shm_pa);
  const uint64_t skip = start - shm_pa;
  c->shm_pa = start;
  c->shm_va = (uint8_t *)shm_va + skip;
  c->shm_size = shm_size > skip ? (shm_size - skip) & ~(uint64_t)(SHM_ALIGN - 1u) : 0;
  c->fs.fs = fs;
}

/* First fit over the window, allocations kept sorted by address. */
uint64_t omc_shm_alloc(OMC *c, uint64_t size)
{
  if (size == 0 || size > c->shm_size) return 0;
  size = align_up(size);
  uint32_t n = 0;
  while (n < OMC_MAX_ALLOCS && c->allocs[n].size) n++;
  if (n == OMC_MAX_ALLOCS) return 0;
  uint64_t at = c->shm_pa;
  uint32_t i = 0;
  for (; i < n; i++) {
    if (c->allocs[i].pa - at >= size) break;
    at = c->allocs[i].pa + c->allocs[i].size;
  }
  if (i == n && c->shm_pa + c->shm_size - at < size) return 0;
  memmove(&c->allocs[i + 1], &c->allocs[i], (n - i) * sizeof(c->allocs[0]));
  c->allocs[i].pa = at;
  c->allocs[i].size = size;
  memset(c->shm_va + (at - c->shm_pa), 0, (size_t)size);
  return at;
}

void omc_shm_free(OMC *c, uint64_t pa)
{
  uint32_t n = 0;
  while (n < OMC_MAX_ALLOCS && c->allocs[n].size) n++;
  for (uint32_t i = 0; i < n; i++) {
    if (c->allocs[i].pa != pa) continue;
    memmove(&c->allocs[i], &c->allocs[i + 1], (n - i - 1u) * sizeof(c->allocs[0]));
    memset(&c->allocs[n - 1u], 0, sizeof(c->allocs[0]));
    return;
  }
}

void *omc_shm_va(OMC *c, uint64_t pa, uint64_t size)
{
  if (pa < c->shm_pa || size > c->shm_size || pa - c->shm_pa > c->shm_size - size) return NULL;
  return c->shm_va + (pa - c->shm_pa);
}

/* ---- RPC commands ----------------------------------------------------------- */

static void rpc_fs(OMC *c, OMC_ARG *arg)
{
  SUPP_PARAM p[OMC_MAX_PARAMS];
  const uint32_t n = arg->num_params;
  if (!c->fs.fs || n == 0 || n > OMC_MAX_PARAMS) { arg->ret = OMC_TEE_ERROR_NOT_SUPPORTED; return; }
  memset(p, 0, sizeof(p));
  for (uint32_t i = 0; i < n; i++) {
    const OMC_PARAM *q = &arg->params[i];
    const uint32_t t = (uint32_t)(q->attr & OMC_ATTR_TYPE_MASK);
    if (t >= OMC_ATTR_VALUE_INPUT && t <= OMC_ATTR_VALUE_INOUT) {
      p[i].attr = t;
      p[i].a = q->u.value.a; p[i].b = q->u.value.b; p[i].c = q->u.value.c;
    } else if (t >= OMC_ATTR_TMEM_INPUT && t <= OMC_ATTR_TMEM_INOUT) {
      p[i].attr = t - (OMC_ATTR_TMEM_INPUT - SUPP_ATTR_MEM_INPUT);
      p[i].size = q->u.tmem.size;
      p[i].buf = q->u.tmem.size ? omc_shm_va(c, q->u.tmem.buf_ptr, q->u.tmem.size) : NULL;
      if (q->u.tmem.size && !p[i].buf) { arg->ret = SUPP_TEE_ERROR_BAD_PARAMS; return; }
    } else if (t != 0) {
      arg->ret = SUPP_TEE_ERROR_BAD_PARAMS;
      return;
    }
  }
  arg->ret = supp_fs_handle(&c->fs, p, n);
  for (uint32_t i = 0; i < n; i++) {
    OMC_PARAM *q = &arg->params[i];
    const uint32_t t = (uint32_t)(q->attr & OMC_ATTR_TYPE_MASK);
    if (t == OMC_ATTR_VALUE_OUTPUT || t == OMC_ATTR_VALUE_INOUT) {
      q->u.value.a = p[i].a; q->u.value.b = p[i].b; q->u.value.c = p[i].c;
    } else if (t == OMC_ATTR_TMEM_OUTPUT || t == OMC_ATTR_TMEM_INOUT) {
      q->u.tmem.size = p[i].size;
    }
  }
}

static void rpc_cmd(OMC *c, OMC_ARG *arg)
{
  OMC_PARAM *p = arg->params;
  arg->ret = 0;
  switch (arg->cmd) {
  case OMC_RPC_CMD_SHM_ALLOC: {
    if (arg->num_params != 1 || (p[0].attr & OMC_ATTR_TYPE_MASK) != OMC_ATTR_VALUE_INPUT) {
      arg->ret = SUPP_TEE_ERROR_BAD_PARAMS;
      return;
    }
    const uint64_t size = p[0].u.value.b;
    const uint64_t pa = omc_shm_alloc(c, size);
    if (!pa) { arg->ret = SUPP_TEE_ERROR_OUT_OF_MEMORY; return; }
    p[0].attr = OMC_ATTR_TMEM_OUTPUT;
    p[0].u.tmem.buf_ptr = pa;
    p[0].u.tmem.size = size;
    p[0].u.tmem.shm_ref = pa;              /* the cookie is the address */
    return;
  }
  case OMC_RPC_CMD_SHM_FREE:
    if (arg->num_params != 1 || (p[0].attr & OMC_ATTR_TYPE_MASK) != OMC_ATTR_VALUE_INPUT) {
      arg->ret = SUPP_TEE_ERROR_BAD_PARAMS;
      return;
    }
    omc_shm_free(c, p[0].u.value.b);
    return;
  case OMC_RPC_CMD_FS:
    rpc_fs(c, arg);
    return;
  case OMC_RPC_CMD_GET_TIME: {
    uint64_t s = 0, ns = 0;
    if (c->ops.get_time) c->ops.get_time(c->ops.ctx, &s, &ns);
    p[0].attr = OMC_ATTR_VALUE_OUTPUT;
    p[0].u.value.a = s;
    p[0].u.value.b = ns;
    return;
  }
  case OMC_RPC_CMD_SUSPEND:
    if (c->ops.sleep_ms && arg->num_params >= 1) c->ops.sleep_ms(c->ops.ctx, (uint32_t)p[0].u.value.a);
    return;
  case OMC_RPC_CMD_NOTIFICATION:
    /* single-threaded client: nothing waits, so SEND is a no-op, WAIT cannot be served */
    arg->ret = (arg->num_params >= 1 && p[0].u.value.a == 1u) ? 0u : OMC_TEE_ERROR_NOT_SUPPORTED;
    return;
  default:
    arg->ret = OMC_TEE_ERROR_NOT_SUPPORTED;
    return;
  }
}

/* ---- calls ------------------------------------------------------------------ */

static uint32_t do_call(OMC *c, uint64_t arg_pa)
{
  uint64_t r[8] = { OMC_SMC_CALL_WITH_ARG, arg_pa >> 32, arg_pa & 0xFFFFFFFFu, 0, 0, 0, 0, 0 };
  for (;;) {
    c->ops.smc(c->ops.ctx, r);
    const uint32_t a0 = (uint32_t)r[0];
    if (a0 == OMC_SMC_RETURN_OK) return 0;
    if (a0 == OMC_SMC_RETURN_ETHREAD_LIMIT) return OMC_TEE_ERROR_BUSY;
    if ((a0 & 0xFFFF0000u) != OMC_SMC_RPC_PREFIX) return OMC_TEE_ERROR_COMMUNICATION;
    switch (a0) {
    case OMC_RPC_ALLOC: {
      const uint64_t pa = omc_shm_alloc(c, r[1]);
      r[1] = pa >> 32; r[2] = pa & 0xFFFFFFFFu;
      r[4] = pa >> 32; r[5] = pa & 0xFFFFFFFFu;
      break;
    }
    case OMC_RPC_FREE:
      omc_shm_free(c, (r[1] << 32) | (r[2] & 0xFFFFFFFFu));
      break;
    case OMC_RPC_CMD: {
      const uint64_t pa = (r[1] << 32) | (r[2] & 0xFFFFFFFFu);
      OMC_ARG *rpc = (OMC_ARG *)omc_shm_va(c, pa, sizeof(OMC_ARG));
      if (rpc && rpc->num_params <= OMC_MAX_PARAMS &&
          omc_shm_va(c, pa, sizeof(OMC_ARG) + rpc->num_params * sizeof(OMC_PARAM))) {
        rpc_cmd(c, rpc);
      } else if (rpc) {
        rpc->ret = SUPP_TEE_ERROR_BAD_PARAMS;
      }
      break;
    }
    default:                               /* FOREIGN_INTR and unknown: just resume */
      break;
    }
    r[0] = OMC_SMC_RETURN_FROM_RPC;          /* a1-a2 as set above, a3-a7 preserved */
  }
}

/*
 * Build an argument with `meta` leading params (open session) plus the
 * caller's, bouncing TMEM buffers through the window; run it; copy back.
 */
static uint32_t run(OMC *c, uint32_t cmd, uint32_t func, uint32_t session, const OMC_PARAM *meta,
                    uint32_t nmeta, OMC_USER_PARAM *up, uint32_t n, uint32_t *session_out, uint32_t *origin)
{
  if (n > OMC_MAX_PARAMS) return SUPP_TEE_ERROR_BAD_PARAMS;
  const uint32_t total = nmeta + n;
  const uint64_t arg_pa = omc_shm_alloc(c, sizeof(OMC_ARG) + total * sizeof(OMC_PARAM));
  if (!arg_pa) return SUPP_TEE_ERROR_OUT_OF_MEMORY;
  OMC_ARG *arg = (OMC_ARG *)omc_shm_va(c, arg_pa, sizeof(OMC_ARG) + total * sizeof(OMC_PARAM));
  uint64_t bounce[OMC_MAX_PARAMS] = { 0 };
  uint32_t res = 0;

  arg->cmd = cmd;
  arg->func = func;
  arg->session = session;
  arg->num_params = total;
  for (uint32_t i = 0; i < nmeta; i++) arg->params[i] = meta[i];
  for (uint32_t i = 0; i < n; i++) {
    OMC_PARAM *q = &arg->params[nmeta + i];
    const uint32_t t = up[i].attr;
    q->attr = t;
    if (t >= OMC_ATTR_TMEM_INPUT && t <= OMC_ATTR_TMEM_INOUT) {
      if (up[i].size) {
        bounce[i] = omc_shm_alloc(c, up[i].size);
        if (!bounce[i]) { res = SUPP_TEE_ERROR_OUT_OF_MEMORY; goto out; }
        if (t != OMC_ATTR_TMEM_OUTPUT && up[i].buf) memcpy(omc_shm_va(c, bounce[i], up[i].size), up[i].buf, (size_t)up[i].size);
      }
      q->u.tmem.buf_ptr = bounce[i];
      q->u.tmem.size = up[i].size;
      q->u.tmem.shm_ref = bounce[i];
    } else {
      q->u.value.a = up[i].a; q->u.value.b = up[i].b; q->u.value.c = up[i].c;
    }
  }

  res = do_call(c, arg_pa);
  if (origin) *origin = res ? 2u /* TEE_ORIGIN_COMMS */ : arg->ret_origin;
  if (res) goto out;
  res = arg->ret;
  if (session_out) *session_out = arg->session;
  for (uint32_t i = 0; i < n; i++) {
    const OMC_PARAM *q = &arg->params[nmeta + i];
    const uint32_t t = up[i].attr;
    if (t == OMC_ATTR_VALUE_OUTPUT || t == OMC_ATTR_VALUE_INOUT) {
      up[i].a = q->u.value.a; up[i].b = q->u.value.b; up[i].c = q->u.value.c;
    } else if (t == OMC_ATTR_TMEM_OUTPUT || t == OMC_ATTR_TMEM_INOUT) {
      const uint64_t got = q->u.tmem.size;
      if (up[i].buf && bounce[i]) memcpy(up[i].buf, omc_shm_va(c, bounce[i], up[i].size), (size_t)(got < up[i].size ? got : up[i].size));
      up[i].size = got;
    }
  }

out:
  for (uint32_t i = 0; i < n; i++) if (bounce[i]) omc_shm_free(c, bounce[i]);
  omc_shm_free(c, arg_pa);
  return res;
}

uint32_t omc_open_session(OMC *c, const uint8_t uuid[16], OMC_USER_PARAM *p, uint32_t n,
                          uint32_t *session, uint32_t *origin)
{
  OMC_PARAM meta[2];
  memset(meta, 0, sizeof(meta));
  meta[0].attr = OMC_ATTR_META | OMC_ATTR_VALUE_INPUT;
  memcpy(&meta[0].u.value, uuid, 16);        /* octets, as tee_uuid_from_octets reads them */
  meta[1].attr = OMC_ATTR_META | OMC_ATTR_VALUE_INPUT;
  meta[1].u.value.c = OMC_LOGIN_REE_KERNEL;
  return run(c, OMC_CMD_OPEN_SESSION, 0, 0, meta, 2, p, n, session, origin);
}

uint32_t omc_invoke(OMC *c, uint32_t session, uint32_t func, OMC_USER_PARAM *p, uint32_t n, uint32_t *origin)
{
  return run(c, OMC_CMD_INVOKE_COMMAND, func, session, NULL, 0, p, n, NULL, origin);
}

uint32_t omc_close_session(OMC *c, uint32_t session)
{
  return run(c, OMC_CMD_CLOSE_SESSION, 0, session, NULL, 0, NULL, 0, NULL, NULL);
}

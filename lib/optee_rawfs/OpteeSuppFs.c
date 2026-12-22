/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * OPTEE_RPC_CMD_FS on OpteeRawFs; see OpteeSuppFs.h. Mirrors tee-supplicant
 * (tee_supp_fs.c): create truncates an existing file, read returns the
 * bytes read in memref[1].size, readdir ends with ITEM_NOT_FOUND.
 */
#include "OpteeSuppFs.h"

#include "OpteeRawFsPort.h"

enum {
  FS_OPEN = 0, FS_CREATE, FS_CLOSE, FS_READ, FS_WRITE, FS_TRUNCATE,
  FS_REMOVE, FS_RENAME, FS_OPENDIR, FS_CLOSEDIR, FS_READDIR,
};

static int is_value(const SUPP_PARAM *p) { return p->attr >= SUPP_ATTR_VALUE_INPUT && p->attr <= SUPP_ATTR_VALUE_INOUT; }
static int is_mem(const SUPP_PARAM *p) { return p->attr >= SUPP_ATTR_MEM_INPUT && p->attr <= SUPP_ATTR_MEM_INOUT; }

static uint32_t map_err(int r)
{
  switch (r) {
  case RAWFS_OK:     return SUPP_TEE_SUCCESS;
  case RAWFS_ENOENT: return SUPP_TEE_ERROR_ITEM_NOT_FOUND;
  case RAWFS_ENOSPC: return SUPP_TEE_ERROR_STORAGE_NO_SPACE;
  case RAWFS_EIO:    return SUPP_TEE_ERROR_STORAGE_NOT_AVAILABLE;
  case RAWFS_EINVAL:
  case RAWFS_EBADF:
  case RAWFS_ENAMETOOLONG: return SUPP_TEE_ERROR_BAD_PARAMS;
  default:           return SUPP_TEE_ERROR_GENERIC;
  }
}

/*
 * File name from a memref: a NUL-terminated string inside the buffer, as
 * OP-TEE sends it ("/dirf.db", "/<number>"). The leading '/' is dropped.
 */
static int get_name(const SUPP_PARAM *p, char *out, size_t out_len)
{
  if (!is_mem(p) || !p->buf || p->size == 0) return 0;
  const char *s = (const char *)p->buf;
  const char *nul = memchr(s, '\0', (size_t)p->size);
  if (!nul) return 0;
  while (*s == '/') s++;
  const size_t n = (size_t)(nul - s);
  if (n == 0 || n >= out_len) return 0;
  memcpy(out, s, n + 1u);
  return 1;
}

uint32_t supp_fs_handle(SUPP_FS *s, SUPP_PARAM *p, uint32_t count)
{
  char name[RAWFS_NAME_MAX + 1], name2[RAWFS_NAME_MAX + 1];

  if (!s || !s->fs || !p || count < 1 || !is_value(&p[0])) return SUPP_TEE_ERROR_BAD_PARAMS;
  const uint32_t op = (uint32_t)p[0].a;
  const uint64_t fd64 = p[0].b;
  const int fd = fd64 < RAWFS_MAX_FILES ? (int)fd64 : -1;

  switch (op) {
  case FS_OPEN:
  case FS_CREATE: {
    if (count < 3 || !get_name(&p[1], name, sizeof(name)) || !is_value(&p[2])) return SUPP_TEE_ERROR_BAD_PARAMS;
    const int r = rawfs_open(s->fs, name, op == FS_CREATE);
    if (r < 0) return map_err(r);
    p[2].a = (uint64_t)r;
    return SUPP_TEE_SUCCESS;
  }
  case FS_CLOSE: {
    uint32_t size;
    return rawfs_size(s->fs, fd, &size) == RAWFS_OK ? SUPP_TEE_SUCCESS : SUPP_TEE_ERROR_BAD_PARAMS;
  }
  case FS_READ: {
    if (count < 2 || !is_mem(&p[1]) || p[0].c > UINT32_MAX || p[1].size > UINT32_MAX) return SUPP_TEE_ERROR_BAD_PARAMS;
    uint32_t got = 0;
    const int r = rawfs_read(s->fs, fd, (uint32_t)p[0].c, p[1].buf, (uint32_t)p[1].size, &got);
    if (r != RAWFS_OK) return map_err(r);
    p[1].size = got;
    return SUPP_TEE_SUCCESS;
  }
  case FS_WRITE:
    if (count < 2 || !is_mem(&p[1]) || p[0].c > UINT32_MAX || p[1].size > UINT32_MAX) return SUPP_TEE_ERROR_BAD_PARAMS;
    return map_err(rawfs_write(s->fs, fd, (uint32_t)p[0].c, p[1].buf, (uint32_t)p[1].size));
  case FS_TRUNCATE:
    if (p[0].c > UINT32_MAX) return SUPP_TEE_ERROR_BAD_PARAMS;
    return map_err(rawfs_truncate(s->fs, fd, (uint32_t)p[0].c));
  case FS_REMOVE:
    if (count < 2 || !get_name(&p[1], name, sizeof(name))) return SUPP_TEE_ERROR_BAD_PARAMS;
    return map_err(rawfs_remove(s->fs, name));
  case FS_RENAME:
    if (count < 3 || !get_name(&p[1], name, sizeof(name)) || !get_name(&p[2], name2, sizeof(name2))) {
      return SUPP_TEE_ERROR_BAD_PARAMS;
    }
    return map_err(rawfs_rename(s->fs, name, name2, p[0].b != 0));
  case FS_OPENDIR:
    /* One flat directory: every name is listed, whatever the path. */
    if (count < 3 || !is_value(&p[2])) return SUPP_TEE_ERROR_BAD_PARAMS;
    for (uint32_t i = 0; i < SUPP_FS_MAX_DIRS; i++) {
      if (s->dir_next[i]) continue;
      s->dir_next[i] = 1;
      p[2].a = i;
      return SUPP_TEE_SUCCESS;
    }
    return SUPP_TEE_ERROR_OUT_OF_MEMORY;
  case FS_CLOSEDIR:
    if (fd64 >= SUPP_FS_MAX_DIRS || !s->dir_next[fd64]) return SUPP_TEE_ERROR_BAD_PARAMS;
    s->dir_next[fd64] = 0;
    return SUPP_TEE_SUCCESS;
  case FS_READDIR: {
    if (count < 2 || !is_mem(&p[1]) || fd64 >= SUPP_FS_MAX_DIRS || !s->dir_next[fd64]) return SUPP_TEE_ERROR_BAD_PARAMS;
    const int r = rawfs_readdir(s->fs, s->dir_next[fd64] - 1u, name, sizeof(name));
    if (r != RAWFS_OK) return map_err(r);
    const size_t n = strlen(name) + 1u;
    if (!p[1].buf || p[1].size < n) {
      p[1].size = n;                        /* tell the TEE what it needs */
      return SUPP_TEE_ERROR_SHORT_BUFFER;
    }
    memcpy(p[1].buf, name, n);
    p[1].size = n;
    s->dir_next[fd64]++;
    return SUPP_TEE_SUCCESS;
  }
  default:
    return SUPP_TEE_ERROR_BAD_PARAMS;
  }
}

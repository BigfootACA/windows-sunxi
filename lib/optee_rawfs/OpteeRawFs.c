/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Raw-area file store for OP-TEE's REE FS; see OpteeRawFs.h.
 */
#include "OpteeRawFs.h"

#include "OpteeRawFsPort.h"

#define FIRST_DATA  2u

RAWFS_STATIC_ASSERT(sizeof(RAWFS_ENTRY) == 60, "RAWFS_ENTRY layout");
RAWFS_STATIC_ASSERT(sizeof(RAWFS_TABLE) <= RAWFS_BLOCK, "table fits one block");

uint32_t rawfs_crc32(const void *data, size_t len)
{
  const uint8_t *p = (const uint8_t *)data;
  uint32_t crc = 0xFFFFFFFFu;
  while (len--) {
    crc ^= *p++;
    for (int i = 0; i < 8; i++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}

static uint32_t table_crc(const RAWFS_TABLE *t)
{
  return rawfs_crc32(t, offsetof(RAWFS_TABLE, crc));
}

/* A table that is internally consistent for an area of `blocks` blocks. */
static int table_valid(const RAWFS_TABLE *t, uint32_t blocks)
{
  if (t->magic != RAWFS_MAGIC || t->version != RAWFS_VERSION || t->blocks != blocks) return 0;
  if (t->crc != table_crc(t)) return 0;
  uint8_t owner[RAWFS_MAX_BLOCKS];
  memset(owner, 0, sizeof(owner));
  for (uint32_t b = blocks; b < RAWFS_MAX_BLOCKS; b++) {
    if (t->next[b] != RAWFS_FREE) return 0;
  }
  if (t->next[0] != RAWFS_FREE || t->next[1] != RAWFS_FREE) return 0;
  for (uint32_t i = 0; i < RAWFS_MAX_FILES; i++) {
    const RAWFS_ENTRY *e = &t->files[i];
    if (!e->used) continue;
    if (e->used != 1u || e->name[0] == '\0' || memchr(e->name, '\0', sizeof(e->name)) == NULL) return 0;
    uint32_t n = 0;
    for (uint32_t b = e->first; b != RAWFS_END; b = t->next[b]) {
      if (b < FIRST_DATA || b >= blocks || owner[b] || t->next[b] == RAWFS_FREE) return 0;
      owner[b] = 1;
      n++;
    }
    if ((uint64_t)n * RAWFS_BLOCK < e->size || (n != 0 && (uint64_t)(n - 1) * RAWFS_BLOCK >= e->size)) return 0;
  }
  for (uint32_t b = FIRST_DATA; b < blocks; b++) {
    if (!owner[b] && t->next[b] != RAWFS_FREE) return 0;   /* leaked chain */
  }
  return 1;
}

static int write_table(RAWFS *fs, uint32_t slot)
{
  memset(fs->buf, 0, sizeof(fs->buf));
  fs->t.crc = table_crc(&fs->t);
  memcpy(fs->buf, &fs->t, sizeof(fs->t));
  return fs->dev.write(fs->dev.ctx, slot, 1, fs->buf) == 0 ? RAWFS_OK : RAWFS_EIO;
}

/* Make the in-memory table durable: next generation, into the older copy. */
static int commit(RAWFS *fs)
{
  fs->t.generation++;
  const uint32_t slot = fs->slot ^ 1u;
  int r = write_table(fs, slot);
  if (r == RAWFS_OK) fs->slot = slot;
  return r;
}

int rawfs_mount(RAWFS *fs, const RAWFS_DEV *dev, uint32_t blocks, int format)
{
  if (!fs || !dev || !dev->read || !dev->write || blocks < FIRST_DATA + 1u || blocks > RAWFS_MAX_BLOCKS) {
    return RAWFS_EINVAL;
  }
  memset(fs, 0, sizeof(*fs));
  fs->dev = *dev;
  RAWFS_TABLE copy[2];
  int ok[2];
  for (uint32_t s = 0; s < 2; s++) {
    ok[s] = fs->dev.read(fs->dev.ctx, s, 1, fs->buf) == 0;
    memcpy(&copy[s], fs->buf, sizeof(copy[s]));
    ok[s] = ok[s] && table_valid(&copy[s], blocks);
  }
  int pick = -1;
  if (ok[0] && ok[1]) pick = (int32_t)(copy[1].generation - copy[0].generation) > 0 ? 1 : 0;
  else if (ok[0]) pick = 0;
  else if (ok[1]) pick = 1;
  if (pick >= 0) {
    fs->t = copy[pick];
    fs->slot = (uint32_t)pick;
    return RAWFS_OK;
  }
  if (!format) return RAWFS_ENOENT;

  memset(&fs->t, 0, sizeof(fs->t));
  fs->t.magic = RAWFS_MAGIC;
  fs->t.version = RAWFS_VERSION;
  fs->t.blocks = blocks;
  for (uint32_t i = 0; i < RAWFS_MAX_FILES; i++) fs->t.files[i].first = RAWFS_END;
  fs->t.generation = 1;
  int r = write_table(fs, 0);
  if (r == RAWFS_OK) {
    fs->t.generation = 2;
    r = write_table(fs, 1);
  }
  fs->slot = 1;
  return r;
}

static int name_ok(const char *name)
{
  if (!name || !name[0]) return RAWFS_EINVAL;
  return strlen(name) > RAWFS_NAME_MAX ? RAWFS_ENAMETOOLONG : RAWFS_OK;
}

static int find(const RAWFS *fs, const char *name)
{
  for (uint32_t i = 0; i < RAWFS_MAX_FILES; i++) {
    if (fs->t.files[i].used && strcmp(fs->t.files[i].name, name) == 0) return (int)i;
  }
  return RAWFS_ENOENT;
}

static RAWFS_ENTRY *entry(RAWFS *fs, int fd)
{
  if (fd < 0 || (uint32_t)fd >= RAWFS_MAX_FILES || !fs->t.files[fd].used) return NULL;
  return &fs->t.files[fd];
}

static uint32_t chain_length(const RAWFS *fs, const RAWFS_ENTRY *e)
{
  uint32_t n = 0;
  for (uint32_t b = e->first; b != RAWFS_END; b = fs->t.next[b]) n++;
  return n;
}

static uint32_t free_blocks(const RAWFS *fs)
{
  uint32_t n = 0;
  for (uint32_t b = FIRST_DATA; b < fs->t.blocks; b++) n += fs->t.next[b] == RAWFS_FREE;
  return n;
}

/* Block number of the file's `index`-th block (must exist). */
static uint32_t block_at(const RAWFS *fs, const RAWFS_ENTRY *e, uint32_t index)
{
  uint32_t b = e->first;
  while (index--) b = fs->t.next[b];
  return b;
}

static void free_chain(RAWFS *fs, uint32_t b)
{
  while (b != RAWFS_END) {
    const uint32_t n = fs->t.next[b];
    fs->t.next[b] = RAWFS_FREE;
    b = n;
  }
}

/*
 * Grow the file to `count` blocks with zero-filled blocks. The data is
 * written before the table refers to it, so a crash leaves only free blocks.
 */
static int grow(RAWFS *fs, RAWFS_ENTRY *e, uint32_t count)
{
  uint32_t have = chain_length(fs, e);
  if (count <= have) return RAWFS_OK;
  if (count - have > free_blocks(fs)) return RAWFS_ENOSPC;
  uint32_t last = have ? block_at(fs, e, have - 1u) : RAWFS_END;
  memset(fs->buf, 0, sizeof(fs->buf));
  for (uint32_t b = FIRST_DATA; b < fs->t.blocks && have < count; b++) {
    if (fs->t.next[b] != RAWFS_FREE) continue;
    if (fs->dev.write(fs->dev.ctx, b, 1, fs->buf) != 0) return RAWFS_EIO;
    fs->t.next[b] = RAWFS_END;
    if (last == RAWFS_END) e->first = (uint16_t)b;
    else fs->t.next[last] = (uint16_t)b;
    last = b;
    have++;
  }
  return RAWFS_OK;
}

int rawfs_open(RAWFS *fs, const char *name, int create)
{
  int r = name_ok(name);
  if (r != RAWFS_OK) return r;
  r = find(fs, name);
  if (r >= 0) {
    if (!create) return r;
    /* create on an existing file: OP-TEE's create truncates */
    RAWFS_ENTRY *e = &fs->t.files[r];
    if (e->size == 0 && e->first == RAWFS_END) return r;
    free_chain(fs, e->first);
    e->first = RAWFS_END;
    e->size = 0;
    const int c = commit(fs);
    return c == RAWFS_OK ? r : c;
  }
  if (!create) return RAWFS_ENOENT;
  for (uint32_t i = 0; i < RAWFS_MAX_FILES; i++) {
    RAWFS_ENTRY *e = &fs->t.files[i];
    if (e->used) continue;
    memset(e, 0, sizeof(*e));
    strcpy(e->name, name);
    e->used = 1;
    e->first = RAWFS_END;
    const int c = commit(fs);
    return c == RAWFS_OK ? (int)i : c;
  }
  return RAWFS_ENOSPC;
}

int rawfs_size(RAWFS *fs, int fd, uint32_t *size)
{
  RAWFS_ENTRY *e = entry(fs, fd);
  if (!e || !size) return RAWFS_EBADF;
  *size = e->size;
  return RAWFS_OK;
}

int rawfs_read(RAWFS *fs, int fd, uint32_t off, void *buf, uint32_t len, uint32_t *got)
{
  RAWFS_ENTRY *e = entry(fs, fd);
  if (!e) return RAWFS_EBADF;
  if (got) *got = 0;
  if (off >= e->size || len == 0) return RAWFS_OK;
  if (len > e->size - off) len = e->size - off;
  uint8_t *out = (uint8_t *)buf;
  uint32_t done = 0;
  uint32_t b = block_at(fs, e, off / RAWFS_BLOCK);
  while (done < len) {
    const uint32_t in = (off + done) % RAWFS_BLOCK;
    uint32_t n = RAWFS_BLOCK - in;
    if (n > len - done) n = len - done;
    if (fs->dev.read(fs->dev.ctx, b, 1, fs->buf) != 0) return RAWFS_EIO;
    memcpy(out + done, fs->buf + in, n);
    done += n;
    b = fs->t.next[b];
  }
  if (got) *got = done;
  return RAWFS_OK;
}

int rawfs_write(RAWFS *fs, int fd, uint32_t off, const void *buf, uint32_t len)
{
  RAWFS_ENTRY *e = entry(fs, fd);
  if (!e) return RAWFS_EBADF;
  if (len == 0) return RAWFS_OK;
  if ((uint64_t)off + len > (uint64_t)fs->t.blocks * RAWFS_BLOCK) return RAWFS_ENOSPC;
  const uint32_t end = off + len;
  const uint32_t oldSize = e->size;
  const uint16_t oldFirst = e->first;
  const uint32_t oldBlocks = chain_length(fs, e);
  int r = grow(fs, e, (end + RAWFS_BLOCK - 1u) / RAWFS_BLOCK);
  if (r != RAWFS_OK) goto undo;
  /* A hole past the old end reads as zero: clear the old last block's tail. */
  if (off > oldSize && (oldSize % RAWFS_BLOCK) != 0) {
    const uint32_t tail = block_at(fs, e, oldSize / RAWFS_BLOCK);
    if (fs->dev.read(fs->dev.ctx, tail, 1, fs->buf) != 0) { r = RAWFS_EIO; goto undo; }
    memset(fs->buf + oldSize % RAWFS_BLOCK, 0, RAWFS_BLOCK - oldSize % RAWFS_BLOCK);
    if (fs->dev.write(fs->dev.ctx, tail, 1, fs->buf) != 0) { r = RAWFS_EIO; goto undo; }
  }

  const uint8_t *in = (const uint8_t *)buf;
  uint32_t done = 0;
  uint32_t b = block_at(fs, e, off / RAWFS_BLOCK);
  while (done < len) {
    const uint32_t at = (off + done) % RAWFS_BLOCK;
    uint32_t n = RAWFS_BLOCK - at;
    if (n > len - done) n = len - done;
    if (n != RAWFS_BLOCK && fs->dev.read(fs->dev.ctx, b, 1, fs->buf) != 0) { r = RAWFS_EIO; goto undo; }
    memcpy(fs->buf + at, in + done, n);
    if (fs->dev.write(fs->dev.ctx, b, 1, fs->buf) != 0) { r = RAWFS_EIO; goto undo; }
    done += n;
    b = fs->t.next[b];
  }
  if (end > e->size) e->size = end;
  if (e->size != oldSize || chain_length(fs, e) != oldBlocks) return commit(fs);
  return RAWFS_OK;

undo:
  /* Drop the blocks grow() added; the durable table never referred to them. */
  if (oldBlocks == 0) {
    free_chain(fs, e->first);
    e->first = oldFirst;
  } else {
    const uint32_t last = block_at(fs, e, oldBlocks - 1u);
    free_chain(fs, fs->t.next[last]);
    fs->t.next[last] = RAWFS_END;
  }
  e->size = oldSize;
  return r;
}

int rawfs_truncate(RAWFS *fs, int fd, uint32_t len)
{
  RAWFS_ENTRY *e = entry(fs, fd);
  if (!e) return RAWFS_EBADF;
  if (len == e->size) return RAWFS_OK;
  const uint32_t want = (len + RAWFS_BLOCK - 1u) / RAWFS_BLOCK;
  if (len > e->size) {
    /* Zero the tail of the current last block, then add zero blocks. */
    if (e->size % RAWFS_BLOCK) {
      const uint32_t b = block_at(fs, e, e->size / RAWFS_BLOCK);
      if (fs->dev.read(fs->dev.ctx, b, 1, fs->buf) != 0) return RAWFS_EIO;
      memset(fs->buf + e->size % RAWFS_BLOCK, 0, RAWFS_BLOCK - e->size % RAWFS_BLOCK);
      if (fs->dev.write(fs->dev.ctx, b, 1, fs->buf) != 0) return RAWFS_EIO;
    }
    if ((uint64_t)len > (uint64_t)fs->t.blocks * RAWFS_BLOCK) return RAWFS_ENOSPC;
    const uint32_t oldBlocks = chain_length(fs, e);
    int r = grow(fs, e, want);
    if (r != RAWFS_OK) {
      if (oldBlocks == 0) { free_chain(fs, e->first); e->first = RAWFS_END; }
      else { const uint32_t last = block_at(fs, e, oldBlocks - 1u); free_chain(fs, fs->t.next[last]); fs->t.next[last] = RAWFS_END; }
      return r;
    }
  } else if (want == 0) {
    free_chain(fs, e->first);
    e->first = RAWFS_END;
  } else {
    const uint32_t last = block_at(fs, e, want - 1u);
    free_chain(fs, fs->t.next[last]);
    fs->t.next[last] = RAWFS_END;
  }
  e->size = len;
  return commit(fs);
}

int rawfs_remove(RAWFS *fs, const char *name)
{
  int r = name_ok(name);
  if (r != RAWFS_OK) return r;
  r = find(fs, name);
  if (r < 0) return r;
  RAWFS_ENTRY *e = &fs->t.files[r];
  free_chain(fs, e->first);
  memset(e, 0, sizeof(*e));
  e->first = RAWFS_END;
  return commit(fs);
}

int rawfs_rename(RAWFS *fs, const char *from, const char *to, int overwrite)
{
  int r = name_ok(from);
  if (r == RAWFS_OK) r = name_ok(to);
  if (r != RAWFS_OK) return r;
  const int src = find(fs, from);
  if (src < 0) return src;
  const int dst = find(fs, to);
  if (dst == src) return RAWFS_OK;
  if (dst >= 0) {
    if (!overwrite) return RAWFS_EEXIST;
    RAWFS_ENTRY *d = &fs->t.files[dst];
    free_chain(fs, d->first);
    memset(d, 0, sizeof(*d));
    d->first = RAWFS_END;
  }
  RAWFS_ENTRY *s = &fs->t.files[src];
  memset(s->name, 0, sizeof(s->name));
  strcpy(s->name, to);
  return commit(fs);                 /* one table write: rename is atomic */
}

int rawfs_readdir(RAWFS *fs, uint32_t index, char *name, size_t name_len)
{
  for (uint32_t i = 0; i < RAWFS_MAX_FILES; i++) {
    if (!fs->t.files[i].used) continue;
    if (index-- != 0) continue;
    const size_t n = strlen(fs->t.files[i].name);
    if (!name || name_len <= n) return RAWFS_EINVAL;
    memcpy(name, fs->t.files[i].name, n + 1u);
    return RAWFS_OK;
  }
  return RAWFS_ENOENT;
}

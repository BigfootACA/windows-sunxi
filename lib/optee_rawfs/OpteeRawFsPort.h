/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * The few C library calls the OpteeRawFs sources make. Hosted builds (the
 * host tests, a Linux tee-supplicant backend) take them from libc; edk2
 * builds (OPTEE_RAWFS_EDK2, set by OpteeRawFsLib.inf) map them onto
 * BaseMemoryLib / BaseLib, since edk2 has no libc. A Windows kernel build
 * has these in the CRT.
 */
#ifndef OPTEE_RAW_FS_PORT_H_
#define OPTEE_RAW_FS_PORT_H_

#include <stddef.h>
#include "OpteeRawFsInt.h"

#ifdef OPTEE_RAWFS_EDK2
#include <Base.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>

#define memcpy(d, s, n)   CopyMem ((d), (s), (n))
#define memmove(d, s, n)  CopyMem ((d), (s), (n))   /* CopyMem handles overlap */
#define memset(d, v, n)   SetMem ((d), (n), (UINT8)(v))
#define memcmp(a, b, n)   ((int)CompareMem ((a), (b), (n)))
#define strlen(s)         ((size_t)AsciiStrLen (s))
#define strcmp(a, b)      ((int)AsciiStrCmp ((a), (b)))

static inline char *rawfs_strcpy (char *d, const char *s)
{
  CopyMem (d, s, AsciiStrLen (s) + 1);
  return d;
}

static inline void *rawfs_memchr (const void *p, int c, size_t n)
{
  const unsigned char *q = (const unsigned char *)p;
  for (; n != 0; n--, q++) {
    if (*q == (unsigned char)c) {
      return (void *)q;
    }
  }
  return NULL;
}

#define strcpy(d, s)      rawfs_strcpy ((d), (s))
#define memchr(p, c, n)   rawfs_memchr ((p), (c), (n))
#else
#include <string.h>
#endif

#endif

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <dispmprt.h>
#include "modeset/transaction.h"

NTSTATUS ModeCommitPinned(const D3DKMDT_VIDPN_SOURCE_MODE *,const D3DKMDT_VIDPN_TARGET_MODE *,
    const struct timing *,const struct timing *,UINT64,const struct scanout *,const struct scanout *,
    const struct authority *,const struct transaction_io *);

NTSTATUS DodApply(const D3DKMDT_VIDPN_SOURCE_MODE *source,const D3DKMDT_VIDPN_TARGET_MODE *target,
    const ULONG *current,const ULONG *next,UINT64 generation,UINT64 address,SIZE_T bytes,ULONG pitch,
    const struct authority *authority,const struct transaction_io *io)
{
    struct timing old,desired;
    C_ASSERT(sizeof(old)==11*sizeof(ULONG));
    RtlCopyMemory(&old,current,sizeof(old));RtlCopyMemory(&desired,next,sizeof(desired));
    struct scanout buffer={address,bytes,pitch,true,true,true,true};
    return ModeCommitPinned(source,target,&old,&desired,generation,&buffer,NULL,authority,io);
}
BOOLEAN DodBackendReady(const struct authority *a,const struct transaction_io *io)
{
    return mode_backend_ready(a,io);
}

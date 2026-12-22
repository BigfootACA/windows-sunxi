/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "windows_witness.h"
static bool authorized(void *context,uint64_t gen)
{
    MODE_WINDOWS_WITNESS *w=context;
    return KeGetCurrentIrql()==PASSIVE_LEVEL&&w->still_authorized(w->owner,gen);
}
static bool read_register(void *context,enum block block,uint32_t offset,uint32_t *value)
{
    MODE_WINDOWS_MMIO *m=((MODE_WINDOWS_WITNESS *)context)->mmio;
    if((unsigned)block>=4||!m->mapping[block]||m->length[block]<4||
       (offset&3)||offset>m->length[block]-4)return false;
    *value=READ_REGISTER_ULONG((volatile ULONG *)(m->mapping[block]+offset));return true;
}
static bool acknowledge(void *context,uint32_t mask)
{
    MODE_WINDOWS_MMIO *m=((MODE_WINDOWS_WITNESS *)context)->mmio;
    if((mask!=1&&mask!=5)||!m->mapping[de352]||m->length[de352]<0x8108)return false;
    WRITE_REGISTER_ULONG((volatile ULONG *)(m->mapping[de352]+0x8104),mask);return true;
}
static uint64_t clock_us(void *context){UNREFERENCED_PARAMETER(context);return KeQueryInterruptTime()/10;}
static void pause_us(void *context,uint32_t us)
{
    LARGE_INTEGER delay;UNREFERENCED_PARAMETER(context);
    delay.QuadPart=-10LL*us;
    KeDelayExecutionThread(KernelMode,FALSE,&delay);
}
_Use_decl_annotations_
BOOLEAN ModeWitnessInitialize(MODE_WINDOWS_WITNESS *w,struct witness_io *io)
{
    if(!w||!io||!w->mmio||!w->still_authorized||KeGetCurrentIrql()!=PASSIVE_LEVEL)return FALSE;
    *io=(struct witness_io){w,authorized,read_register,acknowledge,clock_us,pause_us};
    return TRUE;
}

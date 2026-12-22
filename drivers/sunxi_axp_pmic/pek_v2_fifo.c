/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pek_v2_fifo.h"
PEK_V2_RESULT PekV2Begin(PEK_V2_FIFO *q, PEK_V2_U64 epoch)
{
    if (!q || !epoch) return PekV2Invalid;
    if (q->Active || epoch <= q->Epoch) return PekV2Invalid;
    q->Epoch=epoch; q->Sequence=0; q->Head=0; q->Count=0; q->Gap=0; q->Active=1;
    return PekV2Ok;
}
PEK_V2_RESULT PekV2Push(PEK_V2_FIFO *q, PEK_V2_U32 pressed)
{
    if (!q || pressed>1) return PekV2Invalid;
    if (!q->Active) return PekV2Stopped;
    if (q->Gap) return PekV2Gap;
    if (q->Sequence == ~(PEK_V2_U64)0) { q->Gap=1; q->Count=0; return PekV2Exhausted; }
    if (q->Count == PEK_V2_FIFO_CAPACITY) { q->Gap=1; q->Count=0; return PekV2Gap; }
    PEK_V2_U32 index=(q->Head+q->Count)%PEK_V2_FIFO_CAPACITY;
    PEK_V2_EVENT e={q->Epoch,++q->Sequence,pressed,0};
    q->Items[index]=e; ++q->Count; return PekV2Ok;
}
PEK_V2_RESULT PekV2Take(PEK_V2_FIFO *q, PEK_V2_EVENT *event)
{
    if (!q || !event) return PekV2Invalid;
    if (!q->Active) return PekV2Stopped;
    if (q->Gap) return PekV2Gap;
    if (!q->Count) return PekV2Empty;
    *event=q->Items[q->Head]; q->Head=(q->Head+1)%PEK_V2_FIFO_CAPACITY; --q->Count;
    return PekV2Ok;
}
void PekV2Stop(PEK_V2_FIFO *q)
{
    if (q) {q->Active=0;q->Head=0;q->Count=0;q->Gap=0;}
}

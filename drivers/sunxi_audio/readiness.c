/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "readiness.h"
bool HdmiEligible(const HDMI_SNAPSHOT *s,uint64_t generation)
{
 if(!s || s->version!=HDMI_SNAPSHOT_VERSION || s->size<sizeof(*s) || !generation || s->generation!=generation ||
    !s->i2s_provider || !s->display_provider || !s->connected || !s->eld_verified || !s->lpcm_verified || !s->clock_verified)
    return false;
 return s->channels==2 && s->slots==2 && s->slot_bits==32 &&
        (s->sample_bits==16 || s->sample_bits==24 || s->sample_bits==32) &&
        (s->sample_rate==32000 || s->sample_rate==44100 || s->sample_rate==48000 || s->sample_rate==96000 || s->sample_rate==192000);
}
void HdmiInvalidate(HDMI_SNAPSHOT *s)
{
 if(!s)return;
 s->connected=false; s->eld_verified=false; s->lpcm_verified=false; s->clock_verified=false;
 s->i2s_provider=0; s->display_provider=0; s->generation=0;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <pcm_validate.h>
bool SpdifValidate(const SPDIF_PCM *f,uint32_t *divider,uint64_t *frames)
{
 uint64_t denominator, quotient, frame_bytes;
 if(!f || !divider || !frames)return false;
 *divider=0; *frames=0;
 if(!f->pcm || !f->clock_owned || !f->dma_owned || !f->link_verified || f->channels!=2 || !f->rate)return false;
 if(!((f->container_bits==16 && f->valid_bits==16) || (f->container_bits==32 && f->valid_bits==24)))return false;
 denominator=(uint64_t)f->rate*128u;
 if(!f->clock_hz || f->clock_hz%denominator)return false;
 quotient=f->clock_hz/denominator;
 if(!quotient || quotient>UINT32_MAX)return false;
 frame_bytes=(uint64_t)f->channels*(f->container_bits/8u);
 if(!f->buffer_bytes || f->buffer_bytes%frame_bytes)return false;
 *divider=(uint32_t)(quotient-1); *frames=f->buffer_bytes/frame_bytes; return true;
}

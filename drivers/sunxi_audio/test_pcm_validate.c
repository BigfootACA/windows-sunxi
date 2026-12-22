/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <pcm_validate.h>
#include <assert.h>
int main(void) {
 uint32_t div; uint64_t frames; SPDIF_PCM f={48000,2,16,16,24576000,4096,true,true,true,true};
 assert(SpdifValidate(&f,&div,&frames) && div==3 && frames==1024);
 f.pcm=false; assert(!SpdifValidate(&f,&div,&frames)); f.pcm=true;
 f.clock_hz++; assert(!SpdifValidate(&f,&div,&frames)); f.clock_hz--;
 f.valid_bits=32; f.container_bits=32; assert(!SpdifValidate(&f,&div,&frames));
 f.valid_bits=24; f.buffer_bytes=4095; assert(!SpdifValidate(&f,&div,&frames));
 f.buffer_bytes=4096; f.link_verified=false; assert(!SpdifValidate(&f,&div,&frames)); return 0;
}

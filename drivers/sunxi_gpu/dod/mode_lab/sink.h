/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
enum { SINK_720P60=1, SINK_1080P60=2, SINK_MAX_BLOCKS=8 };
bool sink_parse(const uint8_t *bytes,size_t length,unsigned *modes);
struct sink_link {
    uint64_t generation,changed,last;
    unsigned modes;
    bool raw,connected,disabled;
};
// Zero-initialize. Caller serializes samples, read starts and publication.
void sink_sample(struct sink_link *link,bool level,uint64_t now,uint32_t debounce);
uint64_t sink_read_token(const struct sink_link *link);
bool sink_publish(struct sink_link *link,uint64_t token,const uint8_t *bytes,size_t length);

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "sunxi_npu_ep.h"
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <utility>
#include <memory>
#include <mutex>

// Per EP handle. The API accepts mutable application buffers, so a pointer
// or size alone cannot identify a model. Keep one exact private copy.
struct NbgCache {
    std::mutex lock;
    std::unique_ptr<uint8_t[]> model;
    size_t bytes = 0;
    uint64_t generation = 0;
    uint64_t request = 0;
    SUNXI_NPU_NBG_STATS stats = {};
    void clear() {
        model.reset();
        bytes = 0;
        generation = 0;
    }
};

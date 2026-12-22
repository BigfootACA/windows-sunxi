/* SPDX-License-Identifier: MIT
 * Test allocation lifetime across a display driver restart. With --hold,
 * wait for a newline on stdin without issuing any more calls on the old BO.
 * The operator restarts the adapter separately and runs a second instance.
 * Correlate both allocations with the driver's scattered-page ETW messages.
 * --release asks the replacement adapter to retire this process's old
 * mapping after the newline. An acknowledgement alone is insufficient.
 * --spare reopens a same-size physical allocation without a device restart.
 */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include "../../drivers/sunxi_gpu/umd/sunxi_wddm_escape.h"

int main(int argc, char **argv)
{
    const int release = argc == 2 && strcmp(argv[1], "--release") == 0;
    const int hold = release || (argc == 2 && strcmp(argv[1], "--hold") == 0);
    const int spare = argc == 2 && strcmp(argv[1], "--spare") == 0;
    if (argc != 1 && !hold && !spare) return 2;
    SUNXI_GPU_ESC_DEV_QUERY query = {0};
    SUNXI_WDDM_ADAPTER *adapter = SunxiWddmOpenAdapter(&query);
    if (!adapter) return 3;
    const unsigned bytes = 257u * 4096u;
    const unsigned flags = SUNXI_GPU_BO_FLAG_WC | SUNXI_GPU_BO_FLAG_CONTIGUOUS |
                           SUNXI_GPU_BO_FLAG_BELOW_4G | (spare ? 0 : SUNXI_GPU_BO_FLAG_IOMMU_OK);
    uint32_t bo = 0;
    uint64_t address = 0;
    void *ptr = NULL;
    int32_t status = SunxiWddmBoCreate(adapter, bytes, flags, &bo, &address);
    if (status >= 0) status = SunxiWddmBoCpuMap(adapter, bo, &ptr);
    if (status < 0 || !ptr) {
        fprintf(stderr, "create/map failed %08x\n", (unsigned)status);
        if (bo) SunxiWddmBoDestroy(adapter, bo);
        SunxiWddmCloseAdapter(adapter);
        return 4;
    }
    printf("bytes=%u address=%llx\n", bytes, (unsigned long long)address);
    fflush(stdout);
    if (hold) {
        /* Leave the CPU mapping to process teardown. The adapter handle
         * and BO number may have become stale during device removal. */
        if (getchar() == EOF) return 6;
        if (release) {
            MEMORY_BASIC_INFORMATION before, after;
            if (!VirtualQuery(ptr, &before, sizeof(before))) return 7;
            SUNXI_WDDM_ADAPTER *next = SunxiWddmOpenAdapter(&query);
            if (!next) return 8;
            SUNXI_GPU_ESC_ORPHAN_RELEASE r = {0};
            r.user_va = (uintptr_t)ptr;
            status = SunxiWddmEscape(next, SunxiGpuEscOrphanRelease, &r, sizeof(r));
            if (!VirtualQuery(ptr, &after, sizeof(after))) return 9;
            printf("release status=%08x generation=%u released=%llu retained=%llu "
                   "before=%lx after=%lx\n", (unsigned)status, r.current_generation,
                   (unsigned long long)r.released_bytes, (unsigned long long)r.orphan_bytes,
                   before.State, after.State);
            SunxiWddmCloseAdapter(next);
            return status == 0 && before.State == MEM_COMMIT && after.State == MEM_FREE &&
                   r.released_bytes >= bytes ? 0 : 10;
        }
        return 0;
    }
    if (spare) {
        memset(ptr, 0x5a, bytes);
        MemoryBarrier();
    }
    status = SunxiWddmBoCpuUnmap(adapter, bo);
    if (status >= 0) status = SunxiWddmBoDestroy(adapter, bo);
    if (spare && status >= 0) {
        uint64_t next = 0;
        ptr = NULL;
        bo = 0;
        status = SunxiWddmBoCreate(adapter, bytes, flags, &bo, &next);
        if (status >= 0) status = SunxiWddmBoCpuMap(adapter, bo, &ptr);
        if (status >= 0 && ptr) {
            unsigned nonzero = 0;
            for (unsigned i = 0; i < bytes; ++i)
                nonzero += ((volatile unsigned char *)ptr)[i] != 0;
            printf("reused=%d nonzero=%u\n", next == address, nonzero);
            status = SunxiWddmBoCpuUnmap(adapter, bo);
            if (nonzero || next != address) status = -1;
        } else {
            status = -1;
        }
        if (bo && SunxiWddmBoDestroy(adapter, bo) < 0) status = -1;
    }
    SunxiWddmCloseAdapter(adapter);
    return status < 0 ? 5 : 0;
}

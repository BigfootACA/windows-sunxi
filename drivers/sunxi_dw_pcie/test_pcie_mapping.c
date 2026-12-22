/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Pure address and topology fixtures. No MMIO or device access. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define MIB UINT64_C(0x100000)
#define FUNCTION_BYTES UINT64_C(0x1000)

struct span {
    uint64_t first;
    uint64_t last;
};

enum config_path {
    INVALID,
    ABSENT,
    ROOT_DBI,
    TYPE_0,
    TYPE_1
};

static void check(bool result, const char *description)
{
    if (!result) {
        fprintf(stderr, "%s\n", description);
        exit(EXIT_FAILURE);
    }
}

static bool ecam_span(uint64_t bus_zero_base, unsigned first_bus,
                      unsigned last_bus, uint64_t backing_bytes,
                      struct span *result)
{
    if ((bus_zero_base % MIB) != 0 || last_bus > 255 ||
        first_bus > last_bus)
        return false;

    uint64_t first_offset = first_bus * MIB;
    uint64_t last_offset = (last_bus + 1) * MIB - 1;
    uint64_t length = last_offset - first_offset + 1;

    if (length > backing_bytes || bus_zero_base > UINT64_MAX - last_offset)
        return false;

    *result = (struct span){bus_zero_base + first_offset,
                            bus_zero_base + last_offset};
    return true;
}

static bool spans_overlap(struct span one, struct span two)
{
    return one.first <= two.last && two.first <= one.last;
}

static enum config_path decode_config(struct span ecam, unsigned first_bus,
                                      unsigned secondary, unsigned subordinate,
                                      unsigned bus, unsigned device,
                                      unsigned function, unsigned offset,
                                      unsigned width, bool link_up,
                                      bool downstream_present, uint64_t *address)
{
    if (first_bus >= secondary || secondary > subordinate ||
        subordinate > 255 || bus < first_bus || bus > subordinate ||
        device > 31 || function > 7 ||
        (width != 1 && width != 2 && width != 4) ||
        offset > FUNCTION_BYTES - width || (offset % width) != 0)
        return INVALID;

    uint64_t displacement = (bus - first_bus) * MIB +
                            (uint64_t)device * 0x8000 +
                            function * FUNCTION_BYTES + offset;

    if (ecam.first > ecam.last || displacement > ecam.last - ecam.first ||
        width - 1 > ecam.last - ecam.first - displacement)
        return INVALID;

    if (bus == first_bus) {
        if (device != 0 || function != 0)
            return ABSENT;
        *address = ecam.first + displacement;
        return ROOT_DBI;
    }

    if (!link_up || !downstream_present || bus < secondary ||
        (bus == secondary && device != 0))
        return ABSENT;

    *address = ecam.first + displacement;
    return bus == secondary ? TYPE_0 : TYPE_1;
}

static bool vendor_target(unsigned bus, unsigned device, unsigned function,
                          uint32_t *target)
{
    if (bus > 255 || device > 31 || function > 7)
        return false;

    *target = (uint32_t)(bus << 24 | device << 19 | function << 16);
    return true;
}

int main(void)
{
    const uint64_t base = UINT64_C(0x100000000);
    struct span ecam;
    struct span shifted;
    uint64_t address = 0;
    uint32_t target = 0;

    check(!ecam_span(base, 0, 255, 16 * MIB, &ecam), "16 MiB cannot cover 256 buses");
    check(!ecam_span(base + 1, 0, 15, 16 * MIB, &ecam), "misaligned base");
    check(!ecam_span(base, 16, 15, 16 * MIB, &ecam), "inverted allocation");
    check(!ecam_span(base, 0, 256, 257 * MIB, &ecam), "bus outside 8 bits");
    check(!ecam_span(UINT64_MAX - MIB + 1, 0, 1, 2 * MIB, &ecam),
          "physical address overflow");
    check(ecam_span(UINT64_MAX - MIB + 1, 0, 0, MIB, &ecam) &&
          ecam.last == UINT64_MAX, "inclusive end at the physical limit");
    check(ecam_span(base, 0, 15, 16 * MIB, &ecam), "synthetic 16-bus allocation");
    check(ecam_span(base, 8, 15, 8 * MIB, &shifted) &&
          shifted.first == base + 8 * MIB && shifted.last == ecam.last,
          "nonzero start bus uses bus-zero base");
    check(spans_overlap(ecam, shifted), "overlapping config allocations");
    check(!spans_overlap(ecam, (struct span){ecam.last + 1, ecam.last + MIB}),
          "adjacent apertures are disjoint");
    check(spans_overlap(ecam, (struct span){ecam.last, ecam.last + MIB}),
          "inclusive single-byte overlap");

    check(decode_config(ecam, 0, 1, 15, 0, 0, 0, 0xffc, 4, false, false,
                        &address) == ROOT_DBI && address == base + 0xffc,
          "root extended config available independent of link");
    check(decode_config(ecam, 0, 1, 15, 0, 0, 1, 0, 4, true, true,
                        &address) == ABSENT && address == base + 0xffc,
          "root phantom function is suppressed");
    check(decode_config(ecam, 0, 1, 15, 0, 1, 0, 0, 4, true, true,
                        &address) == ABSENT,
          "root phantom slot is suppressed");
    check(decode_config(ecam, 0, 1, 15, 1, 0, 3, 0x80, 4, true, true,
                        &address) == TYPE_0 && address == base + MIB + 0x3080,
          "Type 0 multifunction endpoint");
    check(decode_config(ecam, 0, 1, 15, 1, 1, 0, 0, 4, true, true,
                        &address) == ABSENT,
          "Type 0 nonexistent slot does not alias the endpoint");
    check(decode_config(ecam, 0, 1, 15, 15, 31, 7, 0xffc, 4, true, true,
                        &address) == TYPE_1 && address == ecam.last - 3,
          "Type 1 final function/register");
    check(decode_config(ecam, 0, 1, 15, 15, 31, 7, 0xffc, 4, false, true,
                        &address) == ABSENT && address == ecam.last - 3,
          "link-down bypasses the ECAM target");
    check(decode_config(ecam, 0, 1, 15, 2, 1, 0, 0, 4, true, false,
                        &address) == ABSENT,
          "absent downstream probe bypasses the ECAM target");
    check(decode_config(ecam, 0, 1, 15, 16, 0, 0, 0, 4, true, true,
                        &address) == INVALID,
          "reject downstream bus over limit");
    check(decode_config(ecam, 0, 1, 16, 16, 0, 0, 0, 4, true, true,
                        &address) == INVALID,
          "reject an overlarge subordinate limit at the aperture boundary");
    check(decode_config(ecam, 0, 1, 15, 1, 0, 0, 0xfff, 2, true, true,
                        &address) == INVALID,
          "reject a straddling or misaligned register");
    check(decode_config(ecam, 0, 3, 15, 2, 0, 0, 0, 4, true, true,
                        &address) == ABSENT &&
          decode_config(ecam, 0, 3, 15, 3, 0, 0, 0, 4, true, true,
                        &address) == TYPE_0,
          "derive Type 0 from secondary bus rather than hard-coding bus 1");
    check(vendor_target(1, 3, 5, &target) && target == UINT32_C(0x011d0000),
          "vendor target packs BDF in distinct positions from ECAM");
    check(vendor_target(255, 31, 7, &target) && target == UINT32_C(0xffff0000),
          "maximum vendor target");
    check(!vendor_target(256, 0, 0, &target) && !vendor_target(0, 32, 0, &target) &&
          !vendor_target(0, 0, 8, &target), "invalid BDF cannot wrap into an alias");

    puts("PASS: synthetic ECAM aperture, topology, absent BDF and iATU fixtures");
    return EXIT_SUCCESS;
}

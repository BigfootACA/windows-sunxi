/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Loads, patches and starts the firmware of an AIC8800 chip.
 *
 * One call of aic_load() brings a device to the point where it either
 * leaves the bus to come back with running firmware (AIC_STAGE_BOOT), or
 * accepts AIC_MM_SET_STACK_START_REQ (the other stages). It allocates
 * nothing and keeps its state in the caller's aic_loader; the caller
 * supplies the bus, the files and the delay.
 *
 * Replies from the chip are untrusted, and firmware files are accepted only
 * with a known hash. An unknown chip revision is refused.
 */
#pragma once
#include "aic_chip.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    AIC_DBG_MEM_READ_REQ = 0x400,
    AIC_DBG_MEM_READ_CFM = 0x401,
    AIC_DBG_MEM_WRITE_REQ = 0x402,
    AIC_DBG_MEM_WRITE_CFM = 0x403,
    AIC_DBG_MEM_BLOCK_WRITE_REQ = 0x40b,
    AIC_DBG_MEM_BLOCK_WRITE_CFM = 0x40c,
    AIC_DBG_START_APP_REQ = 0x40d,
    AIC_DBG_START_APP_CFM = 0x40e,
    AIC_DBG_MEM_MASK_WRITE_REQ = 0x411,
    AIC_DBG_MEM_MASK_WRITE_CFM = 0x412
};

enum {
    AIC_LOAD_REQUEST_MAX = 8 + 1024,
    AIC_LOAD_REPLY_MAX = 16,
    AIC_LOAD_IMAGE_MAX = 8,      /* files one chip needs */
    AIC_LOAD_EXTENSION_MAX = 2,
    AIC_LOAD_SKIP_MAX = 64,      /* other messages before a reply */
    /* The vendor waits for 4 s; some AIC_DBG_START_APP_REQ run a calibration
     * before they answer. */
    AIC_LOAD_REPLY_MS = 4500,
    AIC_IDENTITY_ADDRESS = 0x40500000
};

typedef enum {
    AIC_LOAD_OK = 0,
    AIC_LOAD_BUS,         /* a callback failed, see callback_status */
    AIC_LOAD_PROTOCOL,    /* the chip answered with a malformed message */
    AIC_LOAD_ECHO,        /* it confirmed another address or value */
    AIC_LOAD_REFUSED,     /* it reported a failed block write */
    AIC_LOAD_UNSUPPORTED, /* unknown device or chip revision */
    AIC_LOAD_FIRMWARE,    /* a file is not the expected one */
    AIC_LOAD_TIMEOUT      /* the chip did not become ready */
} aic_load_status;

/*
 * The bus and the platform. The calls block; callbacks return 0 on success
 * and any other value on failure, which ends the load.
 */
typedef struct {
    /* Send one message to AIC_TASK_DBG. */
    int (*send)(void *context, uint16_t request, const uint8_t *payload,
                uint16_t length);
    /*
     * The next message from the chip: its id, its length in received, and as
     * much of its payload as fits into capacity. Fails when none has come
     * AIC_LOAD_REPLY_MS after the last send. aic_load() skips messages that
     * it does not wait for, and goes by the id alone: the vendor driver calls
     * the task fields dummies and never reads them.
     */
    int (*receive)(void *context, uint16_t *id, uint8_t *payload,
                   uint16_t capacity, uint16_t *received);
    void (*delay)(void *context, uint32_t milliseconds);
    /*
     * Read a file and compute its SHA-256. The bytes must stay valid until
     * aic_load() returns. aic_load() compares size and hash.
     */
    int (*image)(void *context, const aic_firmware *firmware,
                 const uint8_t **bytes, uint32_t *size,
                 uint8_t sha256[AIC_SHA256_SIZE]);
} aic_load_ops;

typedef struct {
    const aic_load_ops *ops;
    void *context;
    const aic_device_id *device;

    uint32_t identity;  /* word at AIC_IDENTITY_ADDRESS */
    uint8_t chip_id;    /* bits 16-23 of it: revision and variant */
    uint8_t sub_id;     /* ROM revision, on the chips that have one */
    uint8_t h_variant, mcu_variant;

    /* PCIe: from the configuration space, set by the caller after
     * aic_load_init(). The vendor has other settings for one board maker. */
    uint16_t subsystem_vendor;

    /* The same for the AIC8800D80 on USB: it is to keep working while the
     * bus is suspended. Not proven, see wifi/standby.cpp. */
    uint8_t wake;

    /* Set before the first change that only a reset of the chip undoes. */
    uint8_t committed;

    int callback_status;
    uint16_t last_request;
    uint32_t last_address;
    uint32_t register_mismatches; /* see aic_load.c, write_word() */

    /* The files this chip needs, for aic_firmware_get(). file_count is 0 when
     * the load ended before that was known. */
    uint8_t files[AIC_LOAD_IMAGE_MAX], file_count;
    struct {
        const uint8_t *bytes;
        uint32_t size;
    } images[AIC_LOAD_IMAGE_MAX];
    uint8_t request[AIC_LOAD_REQUEST_MAX];
    uint8_t reply[AIC_LOAD_REPLY_MAX];
} aic_loader;

void aic_load_init(aic_loader *loader, const aic_load_ops *ops,
                   void *context, const aic_device_id *device);
aic_load_status aic_load(aic_loader *loader);

#ifdef __cplusplus
}
#endif

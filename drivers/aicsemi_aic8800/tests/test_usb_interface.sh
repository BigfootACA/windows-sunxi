#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail

source_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT

# Exercise the production USB open/close functions against a synthetic WDF bus.
sed -n '/^VOID AicUsbClose/,/^NTSTATUS AicUsbRead/{ /^NTSTATUS AicUsbRead/!p; }' \
    "$source_dir/transport.c" > "$tmp/transport-open.inc"
cat > "$tmp/test.c" <<'EOF'
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "chip/aic_chip.h"

typedef void VOID;
typedef int NTSTATUS;
typedef unsigned char UCHAR, BOOLEAN;
typedef uint16_t USHORT;
typedef unsigned WDFDEVICE, WDFUSBINTERFACE;
enum { AIC_USB_BOOT = 0, AIC_USB_WIFI = 1 };
typedef struct { unsigned Type, In; } MOCK_ENDPOINT, *WDFUSBPIPE;
typedef struct { unsigned Contract; } WDF_USB_DEVICE_CREATE_CONFIG;
typedef struct { int Single; } WDF_USB_DEVICE_SELECT_CONFIG_PARAMS;
typedef struct { USHORT idVendor, idProduct, bcdUSB; } USB_DEVICE_DESCRIPTOR;
typedef struct {
    UCHAR bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol, bInterfaceNumber;
} USB_INTERFACE_DESCRIPTOR;
typedef struct { unsigned PipeType; } WDF_USB_PIPE_INFORMATION;
typedef struct {
    unsigned Usb;
    WDFUSBPIPE DataIn, DataOut, MessageIn, MessageOut;
    USHORT Vendor, Product;
    BOOLEAN SuperSpeed;
} AIC_USB;

#define TRUE 1
#define FALSE 0
#define STATUS_SUCCESS 0
#define STATUS_NOT_SUPPORTED (-1)
#define STATUS_INVALID_PARAMETER (-2)
#define NT_SUCCESS(status) ((status) >= 0)
#define USBD_CLIENT_CONTRACT_VERSION_602 602
#define WDF_NO_OBJECT_ATTRIBUTES 0
#define WdfUsbPipeTypeBulk 1
#define RtlZeroMemory(dst, n) memset(dst, 0, n)
#define WDF_USB_DEVICE_CREATE_CONFIG_INIT(p, value) ((p)->Contract = (value))
#define WDF_USB_DEVICE_SELECT_CONFIG_PARAMS_INIT_SINGLE_INTERFACE(p) ((p)->Single = 1)
#define WDF_USB_PIPE_INFORMATION_INIT(p) ((p)->PipeType = 0)

static USB_DEVICE_DESCRIPTOR deviceDescriptor;
static USB_INTERFACE_DESCRIPTOR interfaceDescriptor;
static UCHAR interfaceCount, pipeCount;
static MOCK_ENDPOINT endpoints[5];
static unsigned fetchedPipes, configured, disposed;

static VOID WdfObjectDelete(unsigned usb) { assert(usb == 1); ++disposed; }
static NTSTATUS WdfUsbTargetDeviceCreateWithParameters(WDFDEVICE device,
    WDF_USB_DEVICE_CREATE_CONFIG *create, unsigned attributes, unsigned *usb)
{
    assert(device == 1 && create->Contract == USBD_CLIENT_CONTRACT_VERSION_602 && !attributes);
    *usb = 1;
    return STATUS_SUCCESS;
}
static VOID WdfUsbTargetDeviceGetDeviceDescriptor(unsigned usb, USB_DEVICE_DESCRIPTOR *descriptor)
{
    assert(usb == 1);
    *descriptor = deviceDescriptor;
}
static UCHAR WdfUsbTargetDeviceGetNumInterfaces(unsigned usb) { assert(usb == 1); return interfaceCount; }
static WDFUSBINTERFACE WdfUsbTargetDeviceGetInterface(unsigned usb, UCHAR index)
{
    assert(usb == 1 && !index);
    return 1;
}
static VOID WdfUsbInterfaceGetDescriptor(WDFUSBINTERFACE interface, UCHAR alt,
    USB_INTERFACE_DESCRIPTOR *descriptor)
{
    assert(interface == 1 && !alt);
    *descriptor = interfaceDescriptor;
}
static NTSTATUS WdfUsbTargetDeviceSelectConfig(unsigned usb, unsigned attributes,
    WDF_USB_DEVICE_SELECT_CONFIG_PARAMS *select)
{
    assert(usb == 1 && !attributes && select->Single);
    ++configured;
    return STATUS_SUCCESS;
}
static UCHAR WdfUsbInterfaceGetNumConfiguredPipes(WDFUSBINTERFACE interface)
{
    assert(interface == 1);
    return pipeCount;
}
static WDFUSBPIPE WdfUsbInterfaceGetConfiguredPipe(WDFUSBINTERFACE interface,
    UCHAR index, WDF_USB_PIPE_INFORMATION *info)
{
    assert(interface == 1 && index < pipeCount);
    ++fetchedPipes;
    info->PipeType = endpoints[index].Type;
    return &endpoints[index];
}
static int WdfUsbTargetPipeIsInEndpoint(WDFUSBPIPE pipe) { return pipe->In; }

#include "transport-open.inc"

static VOID Fixture(USHORT stage)
{
    deviceDescriptor = (USB_DEVICE_DESCRIPTOR){ 0xa69c, stage ? 0x8d81 : 0x8d80, 0x0200 };
    interfaceDescriptor = (USB_INTERFACE_DESCRIPTOR){ 0xff, 0xff, 0xff, 2 };
    interfaceCount = 1;
    pipeCount = 4;
    for (unsigned i = 0; i < 5; ++i) {
        endpoints[i].Type = WdfUsbPipeTypeBulk;
        endpoints[i].In = !(i % 2);
    }
    fetchedPipes = configured = disposed = 0;
}

static VOID ExpectRejection(USHORT stage, unsigned configExpected)
{
    AIC_USB bus;
    assert(AicUsbOpen(1, stage, &bus) == STATUS_NOT_SUPPORTED);
    assert(configured == configExpected && disposed == 1 && !bus.Usb && !bus.Product);
    if (!configExpected) assert(!fetchedPipes);
}

int main(void)
{
    const USHORT products[] = { AIC_USB_BOOT, AIC_USB_WIFI };
    const UCHAR rejectedInterfaces[] = { 0, 1, 3, 5, 0xff };
    for (unsigned p = 0; p < sizeof(products) / sizeof(*products); ++p) {
        USHORT product = products[p];
        AIC_USB bus;
        Fixture(product);
        assert(AicUsbOpen(1, product, &bus) == STATUS_SUCCESS);
        assert(configured == 1 && fetchedPipes == 4 && bus.Product == (product ? 0x8d81 : 0x8d80));
        assert(bus.DataIn == &endpoints[0] && bus.DataOut == &endpoints[1]);
        assert(bus.MessageIn == (product ? &endpoints[2] : NULL));
        assert(bus.MessageOut == (product ? &endpoints[3] : NULL));
        AicUsbClose(&bus);
        assert(disposed == 1 && !bus.Usb);

        for (unsigned i = 0; i < sizeof(rejectedInterfaces); ++i) {
            Fixture(product);
            interfaceDescriptor.bInterfaceNumber = rejectedInterfaces[i];
            if (product) {
                ExpectRejection(product, 0);
            } else {
                assert(AicUsbOpen(1, 0, &bus) == STATUS_SUCCESS);
                AicUsbClose(&bus);
            }
        }
        Fixture(product);
        interfaceDescriptor.bInterfaceClass = 0xe0;
        ExpectRejection(product, 0);
        Fixture(product);
        interfaceDescriptor.bInterfaceSubClass = 0;
        ExpectRejection(product, 0);
        Fixture(product);
        interfaceDescriptor.bInterfaceProtocol = 0;
        ExpectRejection(product, 0);
        Fixture(product);
        // The caller of the download stage looks at the identity itself.
        deviceDescriptor.idVendor = 0x1111;
        deviceDescriptor.idProduct = 0x2222;
        if (product) {
            ExpectRejection(product, 0);
            Fixture(0);
            ExpectRejection(product, 0);
        } else {
            assert(AicUsbOpen(1, 0, &bus) == STATUS_SUCCESS && bus.Product == 0x2222);
            AicUsbClose(&bus);
        }
        Fixture(product);
        interfaceCount = 2;
        ExpectRejection(product, 0);
        Fixture(product);
        pipeCount = 2;
        endpoints[1].Type = 0;
        ExpectRejection(product, 1);
        Fixture(product);
        pipeCount = 5;
        if (product) {
            ExpectRejection(product, 1);
        } else {
            assert(AicUsbOpen(1, 0, &bus) == STATUS_SUCCESS && bus.DataIn == &endpoints[0]);
            assert(!bus.MessageIn && !bus.MessageOut);
            AicUsbClose(&bus);
        }
    }
    AIC_USB unused;
    assert(AicUsbOpen(1, 2, &unused) == STATUS_INVALID_PARAMETER);
    // Every device of the table: the Wi-Fi function past the boot ROM.
    const aic_device_id *id;
    unsigned single = 0, known = 0;
    for (unsigned i = 0; (id = aic_device_get(i)) != NULL; ++i) {
        AIC_USB bus;
        unsigned accepted = 0, number = 0;
        for (unsigned n = 0; n < 4; ++n) {
            Fixture(AIC_USB_WIFI);
            deviceDescriptor = (USB_DEVICE_DESCRIPTOR){ id->vendor, id->product, n == 2 ? 0x0320 : 0x0210 };
            interfaceDescriptor.bInterfaceNumber = (UCHAR)n;
            if (AicUsbOpen(1, AIC_USB_WIFI, &bus) != STATUS_SUCCESS) continue;
            ++accepted;
            number = n;
            assert(bus.Vendor == id->vendor && bus.Product == id->product && bus.SuperSpeed == (n == 2));
            assert(!bus.MessageIn == !aic_chip_get(id->chip)->usb_message_in && bus.MessageOut);
            AicUsbClose(&bus);
        }
        if (id->stage == AIC_STAGE_BOOT) {
            assert(!accepted);
            continue;
        }
        assert(accepted == 1 && (number == 0 || number == 2));
        ++known;
        single += !number;
    }
    assert(known == 17 && single == 5);
    puts("PASS: download stage, 8D81 MI_02, the other devices, descriptor and endpoint guards, cleanup");
    return 0;
}
EOF

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -fsanitize=undefined \
    -I "$tmp" -I "$source_dir" "$tmp/test.c" \
    "$source_dir"/chip/aic_{chip,dcdw}.c "$source_dir/core/aic_msg.c" -o "$tmp/test"
"$tmp/test"

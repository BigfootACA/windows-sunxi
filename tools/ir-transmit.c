/* SPDX-License-Identifier: MIT */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
#include <initguid.h>
#include <irclass_ioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include "../drivers/sunxi_infrared_remote/sunxi_ir_tx.h"

static HANDLE OpenTx(void)
{
    const GUID *guid = &GUID_DEVINTERFACE_SUNXI_IR_TX;
    HDEVINFO set = SetupDiGetClassDevsW(guid,NULL,NULL,DIGCF_PRESENT|DIGCF_DEVICEINTERFACE);
    HANDLE h = INVALID_HANDLE_VALUE;
    if (set == INVALID_HANDLE_VALUE) return h;
    SP_DEVICE_INTERFACE_DATA id = {0};
    id.cbSize = sizeof(id);
    if (SetupDiEnumDeviceInterfaces(set,NULL,guid,0,&id)) {
        DWORD len = 0;
        SetupDiGetDeviceInterfaceDetailW(set,&id,NULL,0,&len,NULL);
        if (len >= sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
            PSP_DEVICE_INTERFACE_DETAIL_DATA_W path = HeapAlloc(GetProcessHeap(),0,len);
            if (path) {
                path->cbSize = sizeof(*path);
                if (SetupDiGetDeviceInterfaceDetailW(set,&id,path,len,NULL,NULL))
                    h = CreateFileW(path->DevicePath,GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE,NULL,OPEN_EXISTING,0,NULL);
                HeapFree(GetProcessHeap(),0,path);
            }
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return h;
}

static int Probe(HANDLE h, int argc, char **argv)
{
    IR_DEV_CAPS_V2 caps = {0};
    DWORD n = 0, mask = 0;
    if (!DeviceIoControl(h,IOCTL_IR_GET_DEV_CAPS,NULL,0,&caps,sizeof(caps),&n,NULL) ||
        n != sizeof(caps) || caps.ProtocolVersion != DEV_CAPS_PROTOCOL_VERSION_V2 ||
        caps.NumTransmitPorts != 1 || caps.NumReceivePorts ||
        !DeviceIoControl(h,IOCTL_IR_GET_EMITTERS,NULL,0,&mask,sizeof(mask),&n,NULL) ||
        n != sizeof(mask) || mask != 1) return 1;
    printf("CIR TX version 0x%Ix, emitter mask 0x%lx\n",caps.ProtocolVersion,mask);
    if (argc == 1) return 0;
    unsigned long value[2];
    for (int i=0;i<2;i++) {
        char *end;
        value[i] = strtoul(argv[i+2],&end,0);
        if (end == argv[i+2] || *end || value[i] > 255) return 2;
    }
    if (strcmp(argv[1],"nec")==0) {
        SUNXI_IR_TX_NEC_REQ req = {(UCHAR)value[0],(UCHAR)value[1],0};
        return !DeviceIoControl(h,IOCTL_SUNXI_IR_TX_SEND_NEC,&req,sizeof(req),NULL,0,&n,NULL);
    }
    if (strcmp(argv[1],"cir")!=0) return 2;
    /* One native IR_TRANSMIT_CHUNK with 67 signed RLC microsecond values. */
    struct { ULONG_PTR Next,Repeat,Bytes; LONG Data[68]; } chunk = {0};
    C_ASSERT(FIELD_OFFSET(IR_TRANSMIT_CHUNK,Data) == 24);
    IR_TRANSMIT_PARAMS params = {0};
    params.TransmitPortMask = 1;
    params.CarrierPeriod = 26;
    chunk.Repeat = 1;
    chunk.Bytes = 67 * sizeof(LONG);
    chunk.Data[0] = 9000;
    chunk.Data[1] = -4500;
    ULONG bits = value[0] | ((255u-value[0]) << 8) |
                 (value[1] << 16) | ((255u-value[1]) << 24);
    for (int i=0;i<32;i++) {
        chunk.Data[2+2*i] = 562;
        chunk.Data[3+2*i] = bits & (1u<<i) ? -1687 : -562;
    }
    chunk.Data[66] = 562;
    return !DeviceIoControl(h,IOCTL_IR_TRANSMIT,&params,sizeof(params),&chunk,sizeof(chunk),&n,NULL);
}

int main(int argc, char **argv)
{
    if (argc != 1 && argc != 4) {
        fprintf(stderr,"usage: ir-transmit [cir|nec address command]\n");
        return 2;
    }
    HANDLE h = OpenTx();
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr,"Could not open RADXA611\n");
        return 1;
    }
    int rc = Probe(h,argc,argv);
    if (rc == 1) fprintf(stderr,"CIR request failed (%lu)\n",GetLastError());
    CloseHandle(h);
    return rc;
}

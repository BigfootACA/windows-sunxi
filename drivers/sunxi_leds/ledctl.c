/* SPDX-License-Identifier: GPL-2.0-or-later */
// Build in an x64/ARM64 Developer Command Prompt: cl /W4 ledctl.c setupapi.lib
#include <windows.h>
#include <setupapi.h>
#include <winioctl.h>
#include <initguid.h>
#include <stdio.h>
#include <stdlib.h>
#include "leds.h"

int wmain(int argc, wchar_t **argv)
{
    if (argc != 2 && argc != 3) { fputws(L"ledctl INDEX [off|on|heartbeat|keep]\n",stderr); return 2; }
    wchar_t *end;
    unsigned long index=wcstoul(argv[1],&end,10);
    if (!*argv[1] || *end || index>=16) return 2;
    ULONG mode=0;
    if(argc==3) {
        const wchar_t *modes[]={L"off",L"on",L"heartbeat",L"keep"};
        while(mode<4 && wcscmp(argv[2],modes[mode]))++mode;
        if(mode==4)return 2;
    }
    HDEVINFO list=SetupDiGetClassDevsW(&GUID_DEVINTERFACE_SUNXI_LEDS,NULL,NULL,DIGCF_DEVICEINTERFACE|DIGCF_PRESENT);
    if(list==INVALID_HANDLE_VALUE)return 1;
    SP_DEVICE_INTERFACE_DATA iface={sizeof(iface)};
    DWORD size=0;
    int rc=1;
    if(SetupDiEnumDeviceInterfaces(list,NULL,&GUID_DEVINTERFACE_SUNXI_LEDS,0,&iface)){
        SP_DEVICE_INTERFACE_DATA extra={sizeof(extra)};
        if(SetupDiEnumDeviceInterfaces(list,NULL,&GUID_DEVINTERFACE_SUNXI_LEDS,1,&extra) ||
           GetLastError()!=ERROR_NO_MORE_ITEMS){fputws(L"Expected exactly one LED controller.\n",stderr);goto out;}
        SetupDiGetDeviceInterfaceDetailW(list,&iface,NULL,0,&size,NULL);
        PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail=calloc(1,size);
        if(!detail)goto out;
        detail->cbSize=sizeof(*detail);
        if(SetupDiGetDeviceInterfaceDetailW(list,&iface,detail,size,NULL,NULL)){
            HANDLE h=CreateFileW(detail->DevicePath,GENERIC_READ|(argc==3?GENERIC_WRITE:0),
                FILE_SHARE_READ|FILE_SHARE_WRITE,NULL,OPEN_EXISTING,0,NULL);
            if(h!=INVALID_HANDLE_VALUE){
                DWORD n;
                SUNXI_LED_SET set={1,index,mode};
                SUNXI_LED_QUERY query={1,index};
                SUNXI_LED_INFO info={0};
                if((argc==2 || DeviceIoControl(h,IOCTL_SUNXI_LED_SET,&set,sizeof(set),NULL,0,&n,NULL)) &&
                    DeviceIoControl(h,IOCTL_SUNXI_LED_QUERY,&query,sizeof(query),&info,sizeof(info),&n,NULL) &&
                    n==sizeof(info)){
                    printf("%lu/%lu %s mode=%lu state=%lu status=0x%08lx\n",info.Index,info.Count,info.Label,
                        info.Mode,info.LogicalState,(unsigned long)info.LastStatus);
                    rc=0;
                }
                CloseHandle(h);
            }
        }
        free(detail);
    }
out:
    SetupDiDestroyDeviceInfoList(list);
    return rc;
}

/* SPDX-License-Identifier: MIT */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <initguid.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include "../drivers/sunxi_gpadc/sunxi_gpadc.h"

static int ReadAll(HANDLE h, int verbose)
{
    SUNXI_GPADC_CAPS caps = {0};
    DWORD bytes = 0;
    if (!DeviceIoControl(h,IOCTL_SUNXI_GPADC_QUERY,NULL,0,&caps,sizeof(caps),&bytes,NULL) ||
        bytes!=sizeof(caps) || caps.Version!=1 || !caps.ChannelCount || caps.ChannelCount>7 ||
        !caps.ChannelMask || caps.ChannelMask >= (1u<<caps.ChannelCount) ||
        caps.ResolutionBits!=12 || caps.ReferenceMicrovolts!=1800000 || caps.ClockHz!=24000000) {
        fprintf(stderr,"Invalid GPADC capabilities (Win32 %lu)\n",GetLastError());
        return 1;
    }
    if (verbose) printf("GPADC channels=%lu mask=0x%02lx reference=%lu uV clock=%lu Hz\n",
           caps.ChannelCount,caps.ChannelMask,caps.ReferenceMicrovolts,caps.ClockHz);
    for (ULONG ch=0;ch<=caps.ChannelCount;ch++) {
        SUNXI_GPADC_READ in = {SUNXI_GPADC_VERSION,ch};
        SUNXI_GPADC_SAMPLE out = {0};
        // On an immediate IOCTL error Win32 can leave this untouched.
        bytes = 0;
        BOOL ok = DeviceIoControl(h,IOCTL_SUNXI_GPADC_READ,&in,sizeof(in),&out,sizeof(out),&bytes,NULL);
        DWORD err = GetLastError();
        if (!(caps.ChannelMask & (1u<<ch))) {
            if (ok || err!=ERROR_INVALID_PARAMETER || bytes) {
                fprintf(stderr,"Invalid response for excluded channel %lu (Win32 %lu)\n",ch,err);
                return 1;
            }
            continue;
        }
        if (!ok || bytes!=sizeof(out) || out.Version!=in.Version || out.Channel!=ch || out.Raw>4095 ||
            out.Microvolts!=(out.Raw*1800000ull+2047ull)/4095ull) {
            fprintf(stderr,"Invalid channel %lu result (Win32 %lu)\n",ch,err);
            return 1;
        }
        if (verbose) printf("channel=%lu raw=%lu microvolts=%lu\n",ch,out.Raw,out.Microvolts);
    }
    return 0;
}

int main(int argc, char **argv)
{
    unsigned long scans = 1;
    if (argc == 2) {
        char *end;
        scans = strtoul(argv[1], &end, 10);
        if (*end || !scans || scans > 10000) return 2;
    } else if (argc != 1) return 2;
    const GUID *guid = &GUID_DEVINTERFACE_SUNXI_GPADC;
    HDEVINFO set = SetupDiGetClassDevsW(guid,NULL,NULL,DIGCF_PRESENT|DIGCF_DEVICEINTERFACE);
    if (set==INVALID_HANDLE_VALUE) return 1;
    SP_DEVICE_INTERFACE_DATA id = {0};
    id.cbSize = sizeof(id);
    DWORD index;
    int result = 1;
    for (index=0;SetupDiEnumDeviceInterfaces(set,NULL,guid,index,&id);index++) {
        DWORD n = 0;
        (void)SetupDiGetDeviceInterfaceDetailW(set,&id,NULL,0,&n,NULL);
        if (n < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) goto done;
        PSP_DEVICE_INTERFACE_DETAIL_DATA_W path = HeapAlloc(GetProcessHeap(),0,n);
        if (!path) goto done;
        path->cbSize = sizeof(*path);
        HANDLE h = INVALID_HANDLE_VALUE;
        if (SetupDiGetDeviceInterfaceDetailW(set,&id,path,n,NULL,NULL))
            h = CreateFileW(path->DevicePath,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,
                            NULL,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,NULL);
        HeapFree(GetProcessHeap(),0,path);
        if (h==INVALID_HANDLE_VALUE) goto done;
        int rc = 0;
        for (unsigned long i = 0; i < scans; ++i) {
            rc = ReadAll(h, i == 0 || i == scans-1);
            if (rc) {
                fprintf(stderr,"Failed on scan %lu\n",i+1);
                break;
            }
        }
        CloseHandle(h);
        if (rc) goto done;
        printf("PASS %lu scans including excluded channel checks\n",scans);
    }
    if (index && GetLastError()==ERROR_NO_MORE_ITEMS) result = 0;
    if (!index) fprintf(stderr,"No started RADXA170 GPADC interface found\n");
done:
    SetupDiDestroyDeviceInfoList(set);
    return result;
}

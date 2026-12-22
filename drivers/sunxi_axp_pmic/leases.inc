static ULONG FindClaim(PMIC *p,ULONGLONG token)
{
    if(token)for(ULONG i=0;i<RTL_NUMBER_OF(p->Claims);i++)if(p->Claims[i].Token==token)return i;
    return MAXULONG;
}
static BOOLEAN Depends(PMIC *p,ULONG k,ULONG parent)
{
    for(ULONG n=0;k<p->Chip->Count && n<p->Chip->Count;n++,k=p->Rails[k].Parent)
        if(k==parent)return TRUE;
    return FALSE;
}
static BOOLEAN Held(PMIC *p,ULONG k)
{
    for(ULONG i=0;i<RTL_NUMBER_OF(p->Claims);i++)
        if(p->Claims[i].On && Depends(p,p->Claims[i].Rail,k))return TRUE;
    return FALSE;
}
static NTSTATUS RailOperation(PVOID c,ULONG k,OP op,ULONG *uv)
{
    PMIC *p=PmicContext((WDFDEVICE)c);
    WdfWaitLockAcquire(p->Lock,NULL);
    NTSTATUS s=STATUS_DEVICE_BUSY;
    if(!p->Online)s=STATUS_DEVICE_NOT_READY;
    else if(k>=p->Chip->Count)s=STATUS_INVALID_PARAMETER;
    else if((op!=DisableRail && op!=SetUv)||!Held(p,k)){
        s=RailLocked(c,k,op,uv);
        if(NT_SUCCESS(s)&&op==EnableRail)p->LegacyHold[k]=TRUE;
        if(NT_SUCCESS(s)&&op==DisableRail)p->LegacyHold[k]=FALSE;
    }
    WdfWaitLockRelease(p->Lock);return s;
}
static NTSTATUS Claim(PVOID c,PDEVICE_OBJECT consumer,PCSTR name,ULONGLONG *token)
{
    static const PCSTR keys[]={"sunxi,regulator-consumer-paths","sunxi,regulator-consumer-rails","sunxi,regulator-consumer-permissions"};
    PMIC *p=PmicContext((WDFDEVICE)c);
    if(!consumer||!name||!token)return STATUS_INVALID_PARAMETER;
    *token=0;
    WCHAR biosName[256];DEVPROPTYPE propertyType=0;ULONG bytes=0;
    NTSTATUS ps=IoGetDevicePropertyData(consumer,&DEVPKEY_Device_BiosDeviceName,LOCALE_NEUTRAL,0,sizeof(biosName),biosName,&bytes,&propertyType);
    if(!NT_SUCCESS(ps)||propertyType!=DEVPROP_TYPE_STRING||bytes<2*sizeof(WCHAR)||bytes>sizeof(biosName)||bytes%sizeof(WCHAR)||biosName[bytes/sizeof(WCHAR)-1]!=0)return STATUS_ACCESS_DENIED;
    WdfWaitLockAcquire(p->Lock,NULL);
    NTSTATUS s=STATUS_ACCESS_DENIED;
    if(!p->Online || p->Chip->Table!=Axp8191)goto done;
    SUNXI_ARG lists[3],fields[3];ULONG rights=0,rail=MAXULONG;
    for(ULONG j=0;j<3;j++)if(!NT_SUCCESS(SunxiProperty(p->Dsd,keys[j],&lists[j])))goto done;
    for(ULONG i=0;;i++){
        ULONG ended=0;
        for(ULONG j=0;j<3;j++){
            NTSTATUS st=SunxiElement(lists[j],i,&fields[j]);
            if(st==STATUS_NO_MORE_ENTRIES)ended++;else if(!NT_SUCCESS(st))goto done;
        }
        if(ended==3)break;
        PCSTR path,rname;ULONGLONG v;
        if(i>=64||ended||!NT_SUCCESS(SunxiString(fields[0],&path))||path[0]!='\\'||
            !NT_SUCCESS(SunxiString(fields[1],&rname))||!*rname||
            !NT_SUCCESS(SunxiInteger(fields[2],&v))||v>15)goto done;
        SIZE_T count=strlen(path);BOOLEAN matches=count+1==bytes/sizeof(WCHAR);
        for(SIZE_T n=0;matches&&n<count;n++)if(biosName[n]!=(UCHAR)path[n])matches=FALSE;
        if(strcmp(name,rname)||!matches)continue;
        if(rail!=MAXULONG)goto done;
        for(ULONG k=0;k<p->Chip->Count;k++)if(p->Rails[k].Name&&!strcmp(name,p->Rails[k].Name)){rail=k;break;}
        rights=(ULONG)v;
    }
    if(rail==MAXULONG||!p->Rails[rail].GraphKnown||(rail==1&&p->SlaveDcdc2))goto done;
    for(ULONG i=0;i<RTL_NUMBER_OF(p->Claims);i++)if(!p->Claims[i].Token){
        if(p->NextClaim==MAXULONGLONG)break;
        ObReferenceObject(consumer);
        p->Claims[i].Consumer=consumer;p->Claims[i].Rail=rail;p->Claims[i].Rights=rights;
        *token=p->Claims[i].Token=++p->NextClaim;s=STATUS_SUCCESS;goto done;
    }
    s=STATUS_INSUFFICIENT_RESOURCES;
done:
    WdfWaitLockRelease(p->Lock);return s;
}
static NTSTATUS Enabled(PMIC *p,ULONG k,BOOLEAN *on)
{
    const RAIL *r=&p->Chip->Table[k];UCHAR b;
    if(!r->EnableMask){*on=TRUE;return STATUS_SUCCESS;}
    NTSTATUS s=ReadReg(p,r->EnableReg,&b);
    if(NT_SUCCESS(s))*on=(b&r->EnableMask)!=0;
    return s;
}
static NTSTATUS Info(PVOID c,ULONGLONG token,SUNXI_RAIL_INFO *info)
{
    if(!info)return STATUS_INVALID_PARAMETER;
    PMIC *p=PmicContext((WDFDEVICE)c);WdfWaitLockAcquire(p->Lock,NULL);
    ULONG i=FindClaim(p,token);NTSTATUS s=STATUS_DEVICE_NOT_READY;
    if(i!=MAXULONG&&p->Online){
        ULONG k=p->Claims[i].Rail;BOARD_RAIL *b=&p->Rails[k];BOOLEAN on;
        RtlZeroMemory(info,sizeof(*info));info->MinimumUv=b->Minimum;info->MaximumUv=b->Maximum;
        s=Enabled(p,k,&on);
        if(NT_SUCCESS(s)){
            info->Flags=(on?1u:0u)|(!p->Chip->Table[k].EnableMask?2u:0u)|(b->Protected?4u:0u)|(b->GraphKnown?8u:0u);
            s=RailLocked(c,k,GetUv,&info->CurrentUv);
            if(s==STATUS_NOT_SUPPORTED)s=STATUS_SUCCESS;
        }
    }
    WdfWaitLockRelease(p->Lock);return s;
}
static NTSTATUS VoteLocked(PVOID c,ULONG i,BOOLEAN on,ULONG uv)
{
    PMIC *p=PmicContext((WDFDEVICE)c);ULONG k=p->Claims[i].Rail,dummy=0;
    BOARD_RAIL *b=&p->Rails[k];NTSTATUS s;
    if(!p->Online||b->Faulted)return STATUS_DEVICE_NOT_READY;
    if(!on&&uv)return STATUS_INVALID_PARAMETER;
    if(on&&(!(p->Claims[i].Rights&1)||(uv&&!(p->Claims[i].Rights&2))))return STATUS_ACCESS_DENIED;
    if(!on){
        BOOLEAN previous=p->Claims[i].On;p->Claims[i].On=FALSE;
        if(previous&&p->EnabledHere[k]&&!Held(p,k)&&!p->LegacyHold[k]&&!b->Protected&&(p->Claims[i].Rights&4)){
            s=RailLocked(c,k,DisableRail,&dummy);
            if(!NT_SUCCESS(s)){p->Claims[i].On=previous;return s;}
            p->EnabledHere[k]=FALSE;
        }
        p->Claims[i].Uv=0;return STATUS_SUCCESS;
    }
    for(ULONG parent=b->Parent;parent!=MAXULONG;parent=p->Rails[parent].Parent){
        BOOLEAN enabled;
        s=Enabled(p,parent,&enabled);
        if(!NT_SUCCESS(s)||!enabled)return NT_SUCCESS(s)?STATUS_DEVICE_NOT_READY:s;
    }
    for(ULONG j=0;j<RTL_NUMBER_OF(p->Claims);j++)
        if(j!=i&&p->Claims[j].On&&p->Claims[j].Rail==k&&uv&&p->Claims[j].Uv&&uv!=p->Claims[j].Uv)
            return STATUS_DEVICE_BUSY;
    BOOLEAN enabled;ULONG oldUv=0;
    s=Enabled(p,k,&enabled);if(!NT_SUCCESS(s))return s;
    if(uv){
        s=RailLocked(c,k,GetUv,&oldUv);if(!NT_SUCCESS(s))return s;
        if(oldUv!=uv){
            // Rights bit3: consumer may scale a firmware-held (protected or boot-enabled) rail; disable stays forbidden.
            if(p->LegacyHold[k]||((b->Protected||(enabled&&!p->EnabledHere[k]))&&!(p->Claims[i].Rights&8)))return STATUS_ACCESS_DENIED;
            s=RailLocked(c,k,SetUv,&uv);if(!NT_SUCCESS(s))return s;
        }
    }
    if(!enabled){
        s=RailLocked(c,k,EnableRail,&dummy);
        if(!NT_SUCCESS(s)){
            if(uv&&oldUv!=uv&&!NT_SUCCESS(RailLocked(c,k,SetUv,&oldUv)))b->Faulted=TRUE;
            return s;
        }
        p->EnabledHere[k]=TRUE;
    }
    p->Claims[i].On=TRUE;p->Claims[i].Uv=uv;return STATUS_SUCCESS;
}
static NTSTATUS Vote(PVOID c,ULONGLONG token,BOOLEAN on,ULONG uv)
{
    PMIC *p=PmicContext((WDFDEVICE)c);WdfWaitLockAcquire(p->Lock,NULL);
    ULONG i=FindClaim(p,token);
    NTSTATUS s=i==MAXULONG?STATUS_INVALID_HANDLE:VoteLocked(c,i,on,uv);
    WdfWaitLockRelease(p->Lock);return s;
}
static NTSTATUS ReleaseClaim(PVOID c,ULONGLONG token)
{
    PMIC *p=PmicContext((WDFDEVICE)c);WdfWaitLockAcquire(p->Lock,NULL);
    ULONG i=FindClaim(p,token);NTSTATUS s=STATUS_INVALID_HANDLE;
    if(i!=MAXULONG){
        s=p->Claims[i].On?VoteLocked(c,i,FALSE,0):STATUS_SUCCESS;
        if(!NT_SUCCESS(s))p->EnabledHere[p->Claims[i].Rail]=FALSE;
        ObDereferenceObject(p->Claims[i].Consumer);RtlZeroMemory(&p->Claims[i],sizeof(p->Claims[i]));
    }
    WdfWaitLockRelease(p->Lock);return s;
}
static VOID EndClaims(PMIC *p)
{
    for(ULONG i=0;i<RTL_NUMBER_OF(p->Claims);i++)if(p->Claims[i].Consumer){
        ObDereferenceObject(p->Claims[i].Consumer);RtlZeroMemory(&p->Claims[i],sizeof(p->Claims[i]));
    }
    RtlZeroMemory(p->EnabledHere,sizeof(p->EnabledHere));
}

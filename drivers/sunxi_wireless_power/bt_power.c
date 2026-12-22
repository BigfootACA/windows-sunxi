/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "bt_power.h"

static void DropReference(SUNXI_BT_POWER *power)
{
    PINTERFACE header = &power->Provider.Header;
    header->InterfaceDereference(header->Context);
    RtlZeroMemory(power, sizeof(*power));
}

NTSTATUS SunxiBtPowerAttach(SUNXI_BT_POWER *power,
    const SUNXI_WLAN_POWER_INTERFACE_V2 *provider)
{
    NTSTATUS status;
    ULONGLONG registration = 0;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || power->Registration)
        return STATUS_INVALID_DEVICE_STATE;
    if (!provider || provider->Header.Size != sizeof(*provider) ||
        provider->Header.Version != 2 || !provider->Header.Context ||
        !provider->Header.InterfaceReference || !provider->Header.InterfaceDereference ||
        !provider->Enroll || !provider->Withdraw || !provider->Acquire ||
        !provider->Release || !provider->SetQuiesced)
        return STATUS_INVALID_PARAMETER;

    power->Provider = *provider;
    power->Provider.Header.InterfaceReference(power->Provider.Header.Context);
    status = power->Provider.Enroll(power->Provider.Header.Context,
        SunxiWlanBluetooth, &registration);
    if (NT_SUCCESS(status) && !registration)
        status = STATUS_DEVICE_PROTOCOL_ERROR;
    if (!NT_SUCCESS(status)) {
        DropReference(power);
        return status;
    }
    power->Registration = registration;
    return STATUS_SUCCESS;
}

NTSTATUS SunxiBtPowerStart(SUNXI_BT_POWER *power)
{
    NTSTATUS status;
    ULONGLONG vote = 0;
    SUNXI_WLAN_POWER_INTERFACE_V2 *provider = &power->Provider;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !power->Registration || power->Vote)
        return STATUS_INVALID_DEVICE_STATE;

    status = provider->SetQuiesced(provider->Header.Context, power->Registration, FALSE);
    if (!NT_SUCCESS(status))
        return status;
    status = provider->Acquire(provider->Header.Context, power->Registration, &vote);
    if (!NT_SUCCESS(status))
        return status;
    if (!vote)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    power->Vote = vote;
    return STATUS_SUCCESS;
}

static NTSTATUS StopTransport(const SUNXI_BT_POWER *power,
    SUNXI_BT_DRAIN_TRANSPORT drain, PVOID transport)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !power->Registration)
        return STATUS_INVALID_DEVICE_STATE;
    if (!drain)
        return STATUS_INVALID_PARAMETER;
    return drain(transport);
}

static NTSTATUS DrainAndRelease(SUNXI_BT_POWER *power,
    SUNXI_BT_DRAIN_TRANSPORT drain, PVOID transport)
{
    NTSTATUS status = StopTransport(power, drain, transport);
    SUNXI_WLAN_POWER_INTERFACE_V2 *provider = &power->Provider;
    if (NT_SUCCESS(status) && power->Vote) {
        status = provider->Release(provider->Header.Context, power->Registration, power->Vote);
        if (NT_SUCCESS(status))
            power->Vote = 0;
    }
    return status;
}

NTSTATUS SunxiBtPowerPark(SUNXI_BT_POWER *power,
    SUNXI_BT_DRAIN_TRANSPORT drain, PVOID transport)
{
    NTSTATUS status = DrainAndRelease(power, drain, transport);
    SUNXI_WLAN_POWER_INTERFACE_V2 *provider = &power->Provider;

    if (!NT_SUCCESS(status))
        return status;
    return provider->SetQuiesced(provider->Header.Context, power->Registration, TRUE);
}

NTSTATUS SunxiBtPowerDetach(SUNXI_BT_POWER *power,
    SUNXI_BT_DRAIN_TRANSPORT drain, PVOID transport)
{
    SUNXI_WLAN_POWER_INTERFACE_V2 *provider = &power->Provider;
    NTSTATUS status = DrainAndRelease(power, drain, transport);

    if (!NT_SUCCESS(status))
        return status;
    status = provider->Withdraw(provider->Header.Context, power->Registration);
    if (NT_SUCCESS(status))
        DropReference(power);
    return status;
}

NTSTATUS SunxiBtPowerProviderLost(SUNXI_BT_POWER *power,
    SUNXI_BT_DRAIN_TRANSPORT drain, PVOID transport)
{
    NTSTATUS status = StopTransport(power, drain, transport);

    if (NT_SUCCESS(status))
        DropReference(power);
    return status;
}

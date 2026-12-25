# `sunxi_optee` — OP-TEE Secure World Transport & fTPM / StMM Driver Status Matrix

> [中文](../../zh/status/sunxi_optee.md) | English · [Back to Repository Overview](../../../README.md)

## Overview

| Property | Details |
|---|---|
| **Source Path** | [`drivers/sunxi_optee/`](../../../drivers/sunxi_optee/) |
| **Hardware ID / Binding** | `ACPI\RADXA040` |
| **Windows Setup Class** | SecurityDevices (`{d94ee5d8-d189-4994-83d2-f68d7d41b0e6}`) |
| **Driver Model** | KMDF ARM64 SMC client (interfaces with OP-TEE BL32, fTPM TA & StMM UEFI NV variables) |
| **Verification** | Radxa Cubie A7Z (fTPM & StMM runtime UEFI variable persistence verified); CM-A7 awaits BL32 firmware |

Legend: ✅ Board-verified · 🟡 Build-only / Partial · 🚧 In progress · ⏳ Planned · ⏸️ Paused

## Feature Sub-Matrix

| Feature | Status | Notes |
|---|---|---|
| OP-TEE SMC Session & Shared Memory Transport | ✅ | Verified SMC session establishment and round-trip calls on A7Z |
| Microsoft fTPM & NV Write-Back | ✅ | fTPM ready and NV write-back verified on A7Z UFS boot |
| StMM Runtime UEFI NV Variable Persistence (`lib/optee_rawfs`) | ✅ | Verified runtime read/write and cross-reboot persistence on A7Z FEL (requires 16 MiB ESP offset on UFS) |
| UEFI Secure Boot Auth Vars & Capsule Update | 🚧 | Initial firmware framework built; production keys and runtime `UpdateCapsule` pending |

## Known Limitations & Notes

- Requires OP-TEE BL32 and matching TAs in firmware; CM-A7 default firmware currently lacks BL32.
- The processor that runs a TPM command is held until the command ends: `tpm.sys` cannot resume an interrupted call, so the secure world keeps normal interrupts masked. Measured on the A7Z: up to about 1.6 s while creating an RSA-2048 key in the TPM and about 0.5 s for ECDSA P-256; signing takes 30–123 ms on average. Creating, signing, verifying and deleting keys all work.

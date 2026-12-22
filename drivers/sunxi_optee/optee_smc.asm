; SPDX-License-Identifier: GPL-2.0-or-later
; sunxi_optee: one SMC with x0..x7 in and out (SMC Calling Convention).
;   VOID OpteeSmc(UINT64 Regs[8]);
; Every SMC the driver makes goes through this one routine. With Hyper-V,
; the root partition's SMC traps to EL2 first, and whether Hyper-V forwards
; the OP-TEE function IDs (0x32000003/4, 0xB2000007, 0xBF00FF01) is to be
; checked on the board; if it does not, this routine is the only thing to
; change.
        AREA    |.text|, CODE, READONLY
        EXPORT  OpteeSmc

OpteeSmc PROC
        stp     x19, x20, [sp, #-16]!
        mov     x19, x0
        ldp     x0, x1, [x19, #0]
        ldp     x2, x3, [x19, #16]
        ldp     x4, x5, [x19, #32]
        ldp     x6, x7, [x19, #48]
        smc     #0
        stp     x0, x1, [x19, #0]
        stp     x2, x3, [x19, #16]
        stp     x4, x5, [x19, #32]
        stp     x6, x7, [x19, #48]
        ldp     x19, x20, [sp], #16
        ret
        ENDP
        END

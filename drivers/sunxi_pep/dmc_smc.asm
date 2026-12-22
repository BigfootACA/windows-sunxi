; SPDX-License-Identifier: GPL-2.0-or-later
; A733 vendor BL31, x1 is the firmware P-state ID, never a rate.
        AREA    |.text|, CODE, READONLY
        EXPORT  DmcSmc
DmcSmc PROC
        mov     w1, w0
        mov     w0, #0x96
        movk    w0, #0xc000, lsl #16
        mov     x2, xzr
        mov     x3, xzr
        dsb     sy
        smc     #0
        isb
        ret
        ENDP
        END

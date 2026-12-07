;
; Woa64ButtonsHvc.asm: bring-up trace point for the EL2 monitor (hvc #0x415A, x0 = 4-char tag, x1/x2 = values).
; Only called when the service's Parameters\MonitorTrace value is 1 (see Woa64Buttons.c).
;
; SPDX-License-Identifier: BSD-2-Clause-Patent
;
        AREA    |.text|, CODE, READONLY
        EXPORT  Woa64ButtonsHvcTrace

Woa64ButtonsHvcTrace PROC
        hvc     #0x415A
        ret
        ENDP

        END

;
; Woa64AndroidVolHvc.asm: bring-up trace point for the EL2 monitor (hvc #0x415A, x0 = 4-char tag, x1/x2 = values).
; Only called when the service's Parameters\MonitorTrace value is 1 (see Woa64AndroidVol.c).
;
; SPDX-License-Identifier: BSD-2-Clause-Patent
;
        AREA    |.text|, CODE, READONLY
        EXPORT  Woa64AndroidVolHvcTrace

Woa64AndroidVolHvcTrace PROC
        hvc     #0x415A
        ret
        ENDP

        END

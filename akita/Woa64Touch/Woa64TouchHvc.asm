;
; Woa64TouchHvc.asm: bring-up trace point for the EL2 monitor (hvc #0x415A, x0 = 4-char tag, x1/x2 = values).
; Only called when the service's Parameters\MonitorTrace value is 1 (see Woa64Touch.c).
;
; SPDX-License-Identifier: BSD-2-Clause-Patent
;
        AREA    |.text|, CODE, READONLY
        EXPORT  Woa64TouchHvcTrace

Woa64TouchHvcTrace PROC
        hvc     #0x415A
        ret
        ENDP

        END

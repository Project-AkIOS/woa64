;
; Woa64WdtHvc.asm: the bring-up EL2 monitor's calls (only made when the service's MonitorHandoff value is 1, see
; Woa64Wdt.c).
;
; SPDX-License-Identifier: BSD-2-Clause-Patent
;
        AREA    |.text|, CODE, READONLY
        EXPORT  Woa64WdtHvcHandoff
        EXPORT  Woa64WdtHvcRestartPoll
        EXPORT  Woa64WdtHvcTrace

; Windows feeds the watchdogs now (x0 = armed watchdogs)
Woa64WdtHvcHandoff PROC
        hvc     #0x4159
        ret
        ENDP

; returns 1 when the monitor wants Windows to restart (its planned reset); x0 starts at 0, so a monitor that does
; not know this call leaves the answer at "no"
Woa64WdtHvcRestartPoll PROC
        mov     x0, #0
        hvc     #0x415B
        ret
        ENDP

; a bring-up trace line in the monitor's log: x0 = 4-character tag, x1, x2 = values
Woa64WdtHvcTrace PROC
        hvc     #0x415A
        ret
        ENDP

        END

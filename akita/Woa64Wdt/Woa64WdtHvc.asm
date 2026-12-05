;
; Woa64WdtHvc.asm: tell the bring-up EL2 monitor that Windows feeds the watchdogs now (x0 = armed watchdogs).
; Only called when the service's MonitorHandoff value is 1 (see Woa64Wdt.c).
;
; SPDX-License-Identifier: BSD-2-Clause-Patent
;
        AREA    |.text|, CODE, READONLY
        EXPORT  Woa64WdtHvcHandoff

Woa64WdtHvcHandoff PROC
        hvc     #0x4159
        ret
        ENDP

        END

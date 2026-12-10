;
; Woa64ModemHvc.asm: bring-up trace point for the EL2 monitor (hvc #0x415A, x0 = 4-char tag, x1/x2 = values), only
; called when the service's Parameters\MonitorTrace value is 1; and the call to the secure monitor that the PCIe PHYs'
; isolation bits in the PMU are read and written through (smc #0, x0 = function, x1-x4 = arguments, result in x0;
; x0-x17 may be changed by the call, all of them caller-saved). See Woa64Modem.c.
;
; SPDX-License-Identifier: BSD-2-Clause-Patent
;
        AREA    |.text|, CODE, READONLY
        EXPORT  Woa64ModemHvcTrace
        EXPORT  Woa64ModemSmc

Woa64ModemHvcTrace PROC
        hvc     #0x415A
        ret
        ENDP

Woa64ModemSmc PROC
        smc     #0
        ret
        ENDP

        END

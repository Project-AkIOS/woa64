;
; Woa64WifiHvc.asm: bring-up trace point for the EL2 monitor (hvc #0x415A, x0 = 4-char tag, x1/x2 = values), only
; called when the service's Parameters\MonitorTrace value is 1; and the call to the secure monitor that the PCIe PHYs'
; isolation bits in the PMU are read and written through (smc #0, x0 = function, x1-x4 = arguments, result in x0;
; x0-x17 may be changed by the call, all of them caller-saved). See Woa64Wifi.c.
;
; SPDX-License-Identifier: BSD-2-Clause-Patent
;
        AREA    |.text|, CODE, READONLY
        EXPORT  Woa64WifiHvcTrace
        EXPORT  Woa64WifiSmc

Woa64WifiHvcTrace PROC
        hvc     #0x415A
        ret
        ENDP

Woa64WifiSmc PROC
        smc     #0
        ret
        ENDP

        END

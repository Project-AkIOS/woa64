;
; Woa64ThermalHvc.asm: bring-up trace point for the EL2 monitor (hvc #0x415A, x0 = 4-char tag, x1/x2 = values).
; Only called when the service's Parameters\MonitorTrace value is 1 (see Woa64Thermal.c).
;
; SPDX-License-Identifier: BSD-2-Clause-Patent
;
        AREA    |.text|, CODE, READONLY
        EXPORT  Woa64ThermalHvcTrace
        EXPORT  Woa64ThermalSystemOff

Woa64ThermalHvcTrace PROC
        hvc     #0x415A
        ret
        ENDP


; PSCI SYSTEM_OFF (0x84000008) through smc: the EL2 monitor traps it and drops PS_HOLD (the PMIC cuts the supplies);
; with USB power it goes on to EL3. The last resort of the thermal / battery power-off; does not return.
Woa64ThermalSystemOff PROC
        movz    x0, #0x0008
        movk    x0, #0x8400, lsl #16
        smc     #0
1
        wfi
        b       %b1
        ENDP

        END

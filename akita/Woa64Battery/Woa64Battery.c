/*
 * Woa64Battery: the Pixel 8a's (akita) battery for Windows, as a battery miniclass driver under battc.sys.
 *
 * The battery is measured by the MAX77759's fuel gauge (Maxim ModelGauge m5) at I2C address 0x36; the same chip's
 * charger is at 0x69. Both hang off hsi2c@10CB0000 (a Samsung USI high-speed I2C controller, 400 kHz), which Google's
 * bootloader leaves configured (it talks to the charger and the eUSB2 repeater on that bus); ACPI\AKWP0006's one memory
 * resource is that controller. The gauge is only read ("write the register number, read two bytes"); the charger, the
 * USB-C port controller (0x25) and the eUSB2 repeater (0x3e) get the few writes described below.
 *
 * The gauge's registers and units, checked against Android's maxfg power supply on this phone (2026-12-08):
 *
 *   0x05 RepCap      2 mAh            0x06 RepSOC      1/256 %          0x08 Temp       1/256 degC (signed)
 *   0x09 VCell       78.125 uV        0x0A Current     312.5 uA (signed, + = into the battery)
 *   0x0B AvgCurrent  312.5 uA         0x10 FullCapRep  2 mAh            0x11 TTE        5.625 s
 *   0x17 Cycles      1/100 cycle      0x18 DesignCap   2 mAh            0x23 FullCapNom 2 mAh
 *
 * Charger: CHG_INT_OK (0xB4) bit 6 CHGIN_OK = a source on the USB port; CHG_DETAILS_01 (0xB6) bits 3:0 = charger
 * state (0-3 = precharge / constant current / constant voltage / top-off: charging; 4 done). Both as AkIOS'
 * hakios.akita_battery.c reads them.
 *
 * Charging is the charger's own (the bootloader's settings and the chip's defaults), held down for safety as Android
 * holds it on this phone (see ChargeControl): this driver writes the input current limit from the cable's advertisement
 * and, after a replug, the USB data switch and the eUSB repeater's port (InputLimit, AfterReplug, as AkIOS found
 * necessary), and the charge current / the charger's mode for the battery's temperature and the phone's (ChargeControl).
 * The next boot's bootloader sets its own values again.
 *
 * Windows wants capacities in mWh: mAh times a nominal 3.85 V. The remaining capacity is reported as RepSOC of the
 * full capacity, so Windows' percentage is the gauge's own (as Android shows it). The driver polls every 10 s (every
 * 5 s on a cable, for the charging limits) and tells battc when the percentage or the power state changed; there is
 * no AC adapter device, Windows takes "on AC" from the battery's BATTERY_POWER_ON_LINE.
 *
 * The I2C controller (an Exynos 7 HSI2C in a USI block) is driven in its auto mode, polled, as AkIOS'
 * akios_i2c11.c drives it on this phone: no interrupt.
 * The first transfers are traced in full to the EL2 monitor, and the driver only registers a battery after it has read
 * a plausible DesignCap: a controller it cannot drive leaves no battery rather than a wrong one.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <ntddk.h>
#include <wdf.h>
#include <batclass.h>
#include "Woa64Jeita.h"

#define HSI2C_SIZE          0x1000
#define POLL_S              10
#define POLL_CABLE_S        5
#define NOMINAL_MV          3850

/* hsi2c registers */
#define HSI2C_CTL           0x00
#define HSI2C_FIFO_CTL      0x04
#define HSI2C_INT_ENABLE    0x20
#define HSI2C_INT_STATUS    0x24
#define HSI2C_ERR_STATUS    0x2C
#define HSI2C_FIFO_STATUS   0x30
#define HSI2C_TX_DATA       0x34
#define HSI2C_RX_DATA       0x38
#define HSI2C_CONF          0x40
#define HSI2C_AUTO_CONF     0x44
#define HSI2C_TIMEOUT       0x48
#define HSI2C_TRANS_STATUS  0x50
#define HSI2C_TIMING_FS1    0x60
#define HSI2C_TIMING_FS2    0x64
#define HSI2C_TIMING_FS3    0x68
#define HSI2C_TIMING_SLA    0x6C
#define HSI2C_ADDR          0x70
#define USI_CON             0xC0
#define USI_OPTION          0xC4

#define CTL_FUNC_MODE_I2C   (1u << 0)
#define CTL_MASTER          (1u << 3)
#define CTL_RXCHON          (1u << 6)
#define CTL_TXCHON          (1u << 7)
#define FIFO_RX_EN          (1u << 0)
#define FIFO_TX_EN          (1u << 1)
#define FIFO_TX_FULL        (1u << 7)
#define FIFO_RX_EMPTY       (1u << 24)
#define TIMEOUT_EN          (1u << 31)
#define MASTER_BUSY         (1u << 17)
#define INT_DONE            (1u << 7)
#define INT_ERRORS          ((1u << 8) | (1u << 9) | (1u << 10) | (1u << 11))   /* abort, no ACK, no device, timeout */
#define INT_ALL             (INT_DONE | INT_ERRORS)
#define CONF_AUTO_MODE      (1u << 31)
#define AUTO_READ           (1u << 16)
#define AUTO_STOP           (1u << 17)
#define AUTO_RUN            (1u << 31)
#define ADDR_SLAVE(a)       (((ULONG)(a) & 0x3ff) << 10)

/* chips */
#define FG_ADDR             0x36
#define CHG_ADDR            0x69
#define FG_REPCAP           0x05
#define FG_REPSOC           0x06
#define FG_TEMP             0x08
#define FG_VCELL            0x09
#define FG_CURRENT          0x0A
#define FG_AVGCURRENT       0x0B
#define FG_FULLCAPREP       0x10
#define FG_TTE              0x11
#define FG_CYCLES           0x17
#define FG_DESIGNCAP        0x18
#define CHG_INT_OK          0xB4
#define CHG_DETAILS_01      0xB6
#define CHG_CNFG_00         0xB9            /* bits 3:0 MODE: 0 charger and buck off, 5 both on (Google's max77759_charger.c) */
#define CHG_CNFG_02         0xBB            /* bits 5:0 CHGCC: 0x03 200 mA .. 0x3C 4 A, 66.67 mA a step; protected */
#define CHG_CNFG_06         0xBF            /* bits 3:2 CHGPROT: 3 = the protected registers writable */
#define CHG_CNFG_09         0xC2            /* CHGIN_ILIM bits 6:0 (0x04 + (uA - 125000) / 25000); bit 7 NO_AUTOIBUS */
#define TCPC_ADDR           0x25            /* the MAX77759's USB-C port controller (TCPCI) */
#define TCPC_CC_STATUS      0x1D            /* bit 4: the phone the sink; bits 1:0 / 3:2 CC1 / CC2 advertisement */
#define TCPC_BC_STATUS1     0x87            /* bits 1:0: the BC1.2 charger type found (0: not yet) */
#define TCPC_USBSW_CTRL     0x93
#define USBSW_CONNECT       0x09            /* D+/D- to the USB PHY */
#define RPTR_ADDR           0x3E            /* the eUSB2 repeater */
#define RPTR_GLOBAL_CONFIG  0xB2
#define RPTR_DISABLE_P1     0x40
#define ILIM_MAX_UA         2000000

#define BATTERY_TAG         1

/*
 * Bring-up tracing: with Parameters\MonitorTrace = 1 each step is reported to the EL2 monitor (HVC #0x415A). Never set
 * it without that monitor: HVC is undefined at EL1 when nothing runs at EL2. gTraceLeft caps this driver's share of the
 * monitor's per-boot trace budget.
 */
extern void Woa64BatteryHvcTrace(ULONG Tag, ULONG64 A, ULONG64 B);
extern void Woa64BatterySystemOff(void);     /* PSCI SYSTEM_OFF (smc); the monitor drops PS_HOLD. Never returns. */
static BOOLEAN gTrace;
static LONG gTraceLeft = 70;
#define TAG4(s) ((ULONG)(s)[0] | ((ULONG)(s)[1] << 8) | ((ULONG)(s)[2] << 16) | ((ULONG)(s)[3] << 24))
#define TRACE(t, a, b) do { if (gTrace && InterlockedDecrement(&gTraceLeft) >= 0) \
                                Woa64BatteryHvcTrace(TAG4(t), (ULONG64)(a), (ULONG64)(b)); } while (0)

/*
 * Diagnostics block, always kept: the monitor finds it in the loaded image by its magic "W64DIAG1" and prints it at its
 * planned reset. Words: polls, last RepSOC raw, charge control (below), last Current raw (low 16) | charger CHG_INT_OK / DETAILS_01 (bits 16-31),
 * I2C errors, last error (step << 32 | INT_STATUS, F1F0F1F0: FIFO wait), BatteryClassStatusNotify calls (low 32) | CHGIN_ILIM written (bits 32-39) and as found (40-47).
 * Charge control (word 3): bits 0-15 the limit in force (mA; 0xffff charging off; 0 none yet), 16-23 CHGCC written,
 * 24-31 CHG_CNFG_00 as found, 32-47 the battery's temperature (0.1 C, signed), 48-51 JEITA zone + 1, 52-55 tier,
 * 56-59 the thermal limit's state (0 none/stale, 1 a current, 2 off), 60 charging switched off (mode 0), 61 a stop
 * decided, 62 the full-charge hold (mode 4).
 */
static volatile ULONG64 gDiag[8] = { 0x3147414944343657ULL, 0, 0, 0, 0, 0, 0, 0 };

/*
 * The thermal charge-current limit, from Woa64Thermal (Android's fcc cooling device on VIRTUAL-SKIN-CHARGE): a message
 * on the callback object \Callback\Woa64Charge every 2 s -- Argument1 WOA64_CHARGE_MSG, Argument2 the limit in mA in
 * bits 0-15 (0 none, 0xffff charging stopped) and the charge skin (millidegrees, signed) in bits 32-63. Kept here,
 * applied by the next tick; a limit older than THERM_STALE_S is ignored (the battery's own limits still hold).
 */
#define WOA64_CHARGE_MSG    0x47524843UL    /* "CHRG" */
#define WOA64_STOP_MSG      0x504f5453UL    /* "STOP": to Woa64Thermal, which prepares the PMIC and powers off too */
#define WOA64_CHARGE_OFF    0xffff
#define THERM_STALE_S       30
static volatile LONG gThermLimitMa;
static volatile LONG gThermSkinMc;
static volatile LONG64 gThermStamp;         /* KeQueryInterruptTime of the last message (0: none yet) */
static volatile LONG gThermMsgs;            /* messages received (gDiag[5] bits 32-63) */

/* the battery's own stops: Android's BatteryService powers the phone off at 68 C */
#define BATT_STOP_DC        680
#define BATT_STOP_READS     2
#define GAUGE_FAILS_OFF     6               /* looks in a row without the gauge (on a cable): charging off */

/*
 * The full-charge hold, as Android's google_battery does it (its recharge logic): once the battery is full on a cable
 * -- 100 % and the charger done, or tapered to its end current in constant voltage -- charging is held off (the phone
 * runs from the cable, the battery rests at full), and only resumed when the charge dropped under RECHARGE_PCT
 * (Android's default is 97 %; 80 here, the owner's choice: stop at 100, start at 80, for the battery's health) or
 * this boot ended. No top-up trickle at 100 % for hours, and no small top-up cycles near full.
 */
#define RECHARGE_PCT        80
#define FULL_TAPER_DIV      20              /* end of charge: under capacity / 20 (0.05 C) in CV / top-off */
#define POWEROFF_FALLBACK_S 60

typedef struct _BATT_STATE {
    ULONG   SocPct;             /* 0-100 */
    ULONG   VoltageMv;
    LONG    CurrentMa;          /* + charging */
    ULONG   FullMah, DesignMah, Cycles;
    LONG    TempDeciC;
    ULONG   TteS;               /* 0xffff raw: unknown */
    ULONG   CableUa;            /* what the USB-C source advertises (0: not a 1.5/3 A source, or unknown) */
    ULONG   ChgState;           /* CHG_DETAILS_01 bits 3:0 (0-3 charging, 4 done) */
    BOOLEAN Online, Charging, Present, Valid;
} BATT_STATE;

typedef struct _DEVICE_CONTEXT {
    volatile UCHAR *Hsi2c;
    WDFWAITLOCK     Lock;           /* the bus and State */
    WDFWAITLOCK     ClassLock;      /* ClassHandle */
    PVOID           ClassHandle;
    WDFTIMER        Timer;
    BOOLEAN         Usable;
    BATT_STATE      State;
    ULONG           LastSoc, LastPowerState;
    ULONG           IlimSetUa;      /* what CHGIN_ILIM was last set to (0: not by us for this cable) */
    BOOLEAN         WasOnline;
    LONG            Verbose;        /* transfers still traced step by step */
    /* charge control (ChargeControl), under Lock */
    JEITA_STATE     Jeita;
    LONG            CcOwn;          /* CHGCC as the bootloader left it (-1 not read yet) */
    LONG            CcApplied;      /* CHGCC this driver wrote last (-1 none) */
    LONG            ModeOwn;        /* CHG_CNFG_00 as found before this driver changed it */
    LONG            ModeSet;        /* the mode this driver set: MODE_OWN (none), MODE_OFF, MODE_BUCK */
    BOOLEAN         FullHold;       /* full: charging held off until the charge drops under RECHARGE_PCT */
    BOOLEAN         Stopping;       /* a power-off decided */
    ULONG           GaugeFails, HotInARow;
    ULONG           LastLimitMa;    /* for the traces: the last limit in force */
    ULONG           NoMsgLooks;
    PCALLBACK_OBJECT ChargeCb;
    PVOID           ChargeCbReg;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD BattDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE BattPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE BattReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY BattD0Entry;
EVT_WDF_DEVICE_D0_EXIT BattD0Exit;
EVT_WDF_TIMER BattTick;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS BattPreprocessDeviceControl;
BCLASS_QUERY_TAG_CALLBACK BattQueryTag;
BCLASS_QUERY_INFORMATION_CALLBACK BattQueryInformation;
BCLASS_SET_INFORMATION_CALLBACK BattSetInformation;
BCLASS_QUERY_STATUS_CALLBACK BattQueryStatus;
BCLASS_SET_STATUS_NOTIFY_CALLBACK BattSetStatusNotify;
BCLASS_DISABLE_STATUS_NOTIFY_CALLBACK BattDisableStatusNotify;

static ULONG Rd(PDEVICE_CONTEXT Ctx, ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Hsi2c + Offset));
}

static VOID Wr(PDEVICE_CONTEXT Ctx, ULONG Offset, ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Hsi2c + Offset), Value);
}

static VOID Snapshot(PDEVICE_CONTEXT Ctx, const char *Tag)
{
    TRACE(Tag, ((ULONG64)Rd(Ctx, HSI2C_INT_STATUS) << 32) | Rd(Ctx, HSI2C_TRANS_STATUS),
          ((ULONG64)Rd(Ctx, HSI2C_FIFO_STATUS) << 32) | Rd(Ctx, HSI2C_AUTO_CONF));
}

/* waits up to WAIT_US for (register & Mask) == Want */
#define WAIT_US             10000
static BOOLEAN WaitFor(PDEVICE_CONTEXT Ctx, ULONG Offset, ULONG Mask, ULONG Want)
{
    ULONG i;

    for (i = 0; i < WAIT_US; i++) {
        if ((Rd(Ctx, Offset) & Mask) == Want) {
            return TRUE;
        }
        KeStallExecutionProcessor(1);
    }
    return FALSE;
}

/* the end of a transfer: 0 when done, else INT_STATUS's error bits (~0: nothing within WAIT_US) */
static ULONG TransferEnd(PDEVICE_CONTEXT Ctx)
{
    ULONG i;

    for (i = 0; i < WAIT_US; i++) {
        ULONG S = Rd(Ctx, HSI2C_INT_STATUS);

        if (S & INT_ALL) {
            Wr(Ctx, HSI2C_INT_STATUS, S);
            return (S & INT_ERRORS) ? S : 0;
        }
        KeStallExecutionProcessor(1);
    }
    return ~0u;
}

/*
 * One auto-mode transfer to or from the chip at Addr: Len bytes, with a STOP after it or not (a repeated start follows).
 * The sequence is AkIOS' akios_i2c11.c transfer(), which runs this bus on this phone: timeout off, slave address, CTL
 * (master, TX or RX channel on), INT_STATUS cleared, AUTO_CONF with the run bit, then the FIFO byte by byte, the end in
 * INT_STATUS (bit 7 done; 8-11 abort, no ACK, no device, timeout), the master idle after a STOP, CTL back to I2C mode.
 */
static BOOLEAN Xfer(PDEVICE_CONTEXT Ctx, UCHAR Addr, BOOLEAN Read, PUCHAR Buf, ULONG Len, BOOLEAN Stop, ULONG Step)
{
    BOOLEAN Ok = TRUE;
    ULONG i, End;

    Wr(Ctx, HSI2C_TIMEOUT, Rd(Ctx, HSI2C_TIMEOUT) & ~TIMEOUT_EN);
    Wr(Ctx, HSI2C_ADDR, ADDR_SLAVE(Addr));
    Wr(Ctx, HSI2C_CTL, (Read ? CTL_RXCHON : CTL_TXCHON) | CTL_FUNC_MODE_I2C | CTL_MASTER);
    Wr(Ctx, HSI2C_INT_STATUS, INT_ALL);
    Wr(Ctx, HSI2C_AUTO_CONF, Len | AUTO_RUN | (Stop ? AUTO_STOP : 0) | (Read ? AUTO_READ : 0));
    for (i = 0; i < Len && Ok; i++) {
        if (Read) {
            Ok = WaitFor(Ctx, HSI2C_FIFO_STATUS, FIFO_RX_EMPTY, 0);
            if (Ok) {
                Buf[i] = (UCHAR)Rd(Ctx, HSI2C_RX_DATA);
            }
        } else {
            Ok = WaitFor(Ctx, HSI2C_FIFO_STATUS, FIFO_TX_FULL, 0);
            if (Ok) {
                Wr(Ctx, HSI2C_TX_DATA, Buf[i]);
            }
        }
    }
    End = TransferEnd(Ctx);
    if (Stop) {
        WaitFor(Ctx, HSI2C_TRANS_STATUS, MASTER_BUSY, 0);
    }
    if (!Ok || End != 0) {
        gDiag[5]++;
        gDiag[6] = ((ULONG64)Step << 32) | (Ok ? End : 0xF1F0F1F0);
        Snapshot(Ctx, Read ? "BXRE" : "BXWE");
        Wr(Ctx, HSI2C_CTL, CTL_FUNC_MODE_I2C);
        return FALSE;
    }
    if (InterlockedDecrement(&Ctx->Verbose) >= 0) {
        Snapshot(Ctx, Read ? "BXRD" : "BXWR");
    }
    Wr(Ctx, HSI2C_CTL, CTL_FUNC_MODE_I2C);
    return TRUE;
}

/* register Reg of the chip at Addr, Len (1-2) bytes, little endian */
static BOOLEAN ReadReg(PDEVICE_CONTEXT Ctx, UCHAR Addr, UCHAR Reg, ULONG Len, PULONG Value)
{
    UCHAR B[2] = { 0, 0 };

    if (!Xfer(Ctx, Addr, FALSE, &Reg, 1, FALSE, ((ULONG)Addr << 8) | Reg) ||
        !Xfer(Ctx, Addr, TRUE, B, Len, TRUE, 0x10000 | ((ULONG)Addr << 8) | Reg)) {
        return FALSE;
    }
    *Value = B[0] | ((ULONG)B[1] << 8);
    return TRUE;
}

/* one byte to register Reg of the chip at Addr */
static BOOLEAN WriteReg(PDEVICE_CONTEXT Ctx, UCHAR Addr, UCHAR Reg, UCHAR Value)
{
    UCHAR B[2];

    B[0] = Reg;
    B[1] = Value;

    return Xfer(Ctx, Addr, FALSE, B, 2, TRUE, 0x20000 | ((ULONG)Addr << 8) | Reg);
}

/* reads everything into Ctx->State; under Ctx->Lock */
static BOOLEAN Sample(PDEVICE_CONTEXT Ctx)
{
    ULONG Soc, Volt, Cur, Full, Design, Cyc, Temp, Tte, C0, C1;
    BATT_STATE *S = &Ctx->State;

    if (!ReadReg(Ctx, FG_ADDR, FG_REPSOC, 2, &Soc) || !ReadReg(Ctx, FG_ADDR, FG_VCELL, 2, &Volt) ||
        !ReadReg(Ctx, FG_ADDR, FG_AVGCURRENT, 2, &Cur) || !ReadReg(Ctx, FG_ADDR, FG_FULLCAPREP, 2, &Full) ||
        !ReadReg(Ctx, FG_ADDR, FG_DESIGNCAP, 2, &Design) || !ReadReg(Ctx, FG_ADDR, FG_CYCLES, 2, &Cyc) ||
        !ReadReg(Ctx, FG_ADDR, FG_TEMP, 2, &Temp) || !ReadReg(Ctx, FG_ADDR, FG_TTE, 2, &Tte) ||
        !ReadReg(Ctx, CHG_ADDR, CHG_INT_OK, 1, &C0) || !ReadReg(Ctx, CHG_ADDR, CHG_DETAILS_01, 1, &C1)) {
        S->Valid = FALSE;
        return FALSE;
    }
    gDiag[1]++;
    gDiag[2] = Soc;
    gDiag[4] = (Cur & 0xffff) | (C0 << 16) | (C1 << 24);
    S->SocPct = min((Soc + 128) / 256, 100);
    S->VoltageMv = (ULONG)(((ULONG64)Volt * 78125) / 1000000);
    S->CurrentMa = (LONG)((SHORT)Cur * 3125) / 10000;
    S->FullMah = Full * 2;
    S->DesignMah = Design * 2;
    S->Cycles = Cyc / 100;
    S->TempDeciC = (LONG)((SHORT)Temp * 10) / 256;
    S->TteS = Tte == 0xffff ? 0xffffffff : (ULONG)(((ULONG64)Tte * 5625) / 1000);
    S->Online = (C0 & (1u << 6)) != 0;                    /* CHGIN_OK */
    S->Charging = S->Online && (C1 & 0xf) <= 3;
    S->ChgState = C1 & 0xf;
    S->Present = TRUE;
    if (ReadReg(Ctx, FG_ADDR, 0x00, 2, &C0) && (C0 & 0x08)) {     /* gauge Status bit 3: no battery */
        S->Present = FALSE;
    }
    /*
     * What the cable advertises (TCPCI CC_STATUS, as hakios.akita_battery.c reads it): when the phone is the sink
     * (bit 4), the connected CC line's level: 1 USB default, 2 1.5 A, 3 3.0 A. Only 1.5/3 A sources raise the limit.
     */
    S->CableUa = 0;
    if (S->Online && ReadReg(Ctx, TCPC_ADDR, TCPC_CC_STATUS, 1, &C1) && (C1 & 0x10)) {
        ULONG Level = (C1 & 3) ? (C1 & 3) : ((C1 >> 2) & 3);

        S->CableUa = Level == 3 ? 3000000 : Level == 2 ? 1500000 : 0;
    }
    S->Valid = TRUE;
    return TRUE;
}

static ULONG PowerState(const BATT_STATE *S)
{
    ULONG P = 0;

    if (S->Online) {
        P |= BATTERY_POWER_ON_LINE;
    }
    if (S->Charging) {
        P |= BATTERY_CHARGING;
    } else if (!S->Online) {
        P |= BATTERY_DISCHARGING;
    }
    if (S->SocPct <= 3 && !S->Online) {
        P |= BATTERY_CRITICAL;
    }
    return P;
}

static ULONG Mwh(ULONG Mah)
{
    return (ULONG)(((ULONG64)Mah * NOMINAL_MV) / 1000);
}

/*
 * THE CHARGER'S INPUT CURRENT (hakios.akita_battery.c, input_limit_apply): what the charger may draw from the cable,
 * CHG_CNFG_09 CHGIN_ILIM, set from what a USB-C source advertises (1.5 or 3.0 A, at most 2 A; a computer's 500 mA left
 * to the chip), with the charger's input current loop (AICL, NO_AUTOIBUS clear) left on so it backs off by itself if
 * the port gives less. AkIOS found that without it the phone drew more than the cable gave and drained on the charger
 * (-774 mA at 3.37 V) until the USB link browned out; with AICL off VBUS sagged too. The register is write protected:
 * CHG_CNFG_06 CHGPROT (bits 3:2) lifted for the write and put back. Under Ctx->Lock.
 */
static VOID InputLimit(PDEVICE_CONTEXT Ctx)
{
    const BATT_STATE *S = &Ctx->State;
    ULONG Want = min(S->CableUa, ILIM_MAX_UA), Reg = 0, Prot = 0;
    UCHAR Value;

    if (!S->Online) {
        Ctx->IlimSetUa = 0;                                         /* set again for the next cable */
        return;
    }
    if (Want == 0 || Want == Ctx->IlimSetUa) {
        return;
    }
    if (!ReadReg(Ctx, CHG_ADDR, CHG_CNFG_09, 1, &Reg) || !ReadReg(Ctx, CHG_ADDR, CHG_CNFG_06, 1, &Prot)) {
        return;
    }
    Value = (UCHAR)(0x04 + (Want - 125000) / 25000);                /* bit 7 (NO_AUTOIBUS) clear: AICL on */
    if (!WriteReg(Ctx, CHG_ADDR, CHG_CNFG_06, (UCHAR)(Prot | 0x0c)) || !WriteReg(Ctx, CHG_ADDR, CHG_CNFG_09, Value)) {
        WriteReg(Ctx, CHG_ADDR, CHG_CNFG_06, (UCHAR)Prot);
        TRACE("BILE", Reg, Prot);
        return;
    }
    WriteReg(Ctx, CHG_ADDR, CHG_CNFG_06, (UCHAR)Prot);
    Ctx->IlimSetUa = Want;
    gDiag[7] = (gDiag[7] & 0xffffffffULL) | ((ULONG64)Value << 32) | ((ULONG64)Reg << 40);
    TRACE("BILM", ((ULONG64)(Want / 1000) << 32) | Value, ((ULONG64)Reg << 32) | Prot);
}

/*
 * AFTER A REPLUG (hakios.akita_battery.c, usb_repeater_check / usb_switch_connect): the MAX77759's BC1.2 charger
 * detection takes D+/D- at every attach and nothing connects them to the USB PHY again unless told (Google's
 * tcpci_max77759.c does it "always"): its end awaited (3 s at most), then USBSW_CTRL = 0x09. The eUSB2 repeater starts
 * with its port 1 disabled once VBUS went: DISABLE_P1 cleared again. The bootloader leaves both right for the first
 * cable, so nothing happens until a cable came back. (AkIOS also restarts its USB controller then; with Windows' own
 * ufxsynopsys that part is not done here.) Under Ctx->Lock, passive level (it sleeps).
 */
static VOID AfterReplug(PDEVICE_CONTEXT Ctx)
{
    ULONG Bc = 0, Waited = 0, Cfg = 0;
    LARGE_INTEGER Step;

    Step.QuadPart = -100 * 10000LL;                                  /* 100 ms */
    while (Waited < 3000 && ReadReg(Ctx, TCPC_ADDR, TCPC_BC_STATUS1, 1, &Bc) && (Bc & 3) == 0) {
        KeDelayExecutionThread(KernelMode, FALSE, &Step);
        Waited += 100;
    }
    WriteReg(Ctx, TCPC_ADDR, TCPC_USBSW_CTRL, USBSW_CONNECT);
    if (ReadReg(Ctx, RPTR_ADDR, RPTR_GLOBAL_CONFIG, 1, &Cfg) && (Cfg & RPTR_DISABLE_P1)) {
        WriteReg(Ctx, RPTR_ADDR, RPTR_GLOBAL_CONFIG, (UCHAR)(Cfg & ~RPTR_DISABLE_P1));
    }
    TRACE("BRPL", ((ULONG64)Waited << 32) | (Bc & 3), Cfg);
}

/*
 * THE POWER-OFF (the battery at 68 C): Windows shut down and powered off the orderly way, NtShutdownSystem(PowerOff) in
 * a system thread, as Woa64Thermal does it. Should it not finish (a driver or service that hangs the shutdown), a timer
 * armed first powers the phone off anyway POWEROFF_FALLBACK_S later: PSCI SYSTEM_OFF, which the EL2 monitor turns into
 * PS_HOLD dropped (the PMIC cuts the supplies; with USB power present it goes on to EL3). Data not yet flushed may be
 * lost then; a phone that keeps heating is worse.
 */
typedef enum { Woa64ShutdownNoReboot, Woa64ShutdownReboot, Woa64ShutdownPowerOff } WOA64_SHUTDOWN_ACTION;
typedef NTSTATUS (NTAPI *NT_SHUTDOWN_SYSTEM)(WOA64_SHUTDOWN_ACTION Action);
static KTIMER gOffTimer;
static KDPC gOffDpc;

static VOID OffFallbackDpc(PKDPC Dpc, PVOID Context, PVOID A1, PVOID A2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(A1);
    UNREFERENCED_PARAMETER(A2);
    TRACE("BOFF", 0xfa11bac0, 0);
    Woa64BatterySystemOff();
}

static VOID PowerOffThread(PVOID Context)
{
    UNICODE_STRING Name;
    NT_SHUTDOWN_SYSTEM Shutdown;

    UNREFERENCED_PARAMETER(Context);
    RtlInitUnicodeString(&Name, L"NtShutdownSystem");
    Shutdown = (NT_SHUTDOWN_SYSTEM)MmGetSystemRoutineAddress(&Name);
    if (Shutdown != NULL) {
        Shutdown(Woa64ShutdownPowerOff);            /* returns only if it failed */
    }
    TRACE("BOFF", 0xdead, Shutdown != NULL);        /* (a second caller's may fail: the fallback timer is armed) */
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID BattPowerOff(PDEVICE_CONTEXT Ctx)
{
    HANDLE Thread;
    OBJECT_ATTRIBUTES Oa;
    LARGE_INTEGER Due;

    if (Ctx->ChargeCb != NULL) {                    /* Woa64Thermal: PMIC restart features off, clocks down, its way off */
        ExNotifyCallback(Ctx->ChargeCb, (PVOID)(ULONG_PTR)WOA64_STOP_MSG,
                         (PVOID)(ULONG_PTR)(ULONG)Ctx->State.TempDeciC);
    }

    KeInitializeDpc(&gOffDpc, OffFallbackDpc, NULL);
    KeInitializeTimer(&gOffTimer);
    Due.QuadPart = -(LONGLONG)POWEROFF_FALLBACK_S * 10000000LL;
    KeSetTimer(&gOffTimer, Due, &gOffDpc);
    InitializeObjectAttributes(&Oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, &Oa, NULL, NULL, PowerOffThread, NULL))) {
        ZwClose(Thread);
    }
}

/* Woa64Thermal's message: stored, applied by the next tick (any IRQL up to DISPATCH; it only stores) */
static VOID ChargeMsg(PVOID CallbackContext, PVOID Argument1, PVOID Argument2)
{
    ULONG64 V = (ULONG64)(ULONG_PTR)Argument2;

    UNREFERENCED_PARAMETER(CallbackContext);
    if ((ULONG)(ULONG_PTR)Argument1 != WOA64_CHARGE_MSG) {
        return;
    }
    InterlockedExchange(&gThermLimitMa, (LONG)(V & 0xffff));
    InterlockedExchange(&gThermSkinMc, (LONG)(V >> 32));
    InterlockedExchange64(&gThermStamp, (LONG64)KeQueryInterruptTime());
    if (InterlockedIncrement(&gThermMsgs) == 1) {
        TRACE("BMSG", V, KeQueryInterruptTime() / 10000ULL);      /* the first: limit | charge skin << 32; ms */
    }
}

/* the callback object both drivers open (whichever comes first creates it) */
static VOID ChargeMsgOpen(PDEVICE_CONTEXT Ctx)
{
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Oa;
    NTSTATUS Status;

    /* permanent: a temporary object loses its name with its last handle, which ExCreateCallback closes at once (r85: the
     * two drivers each had a nameless object of their own); the kernel's own \Callback\PowerState is permanent too */
    RtlInitUnicodeString(&Name, L"\\Callback\\Woa64Charge");
    InitializeObjectAttributes(&Oa, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_PERMANENT, NULL, NULL);
    Status = ExCreateCallback(&Ctx->ChargeCb, &Oa, TRUE, TRUE);
    if (NT_SUCCESS(Status)) {
        Ctx->ChargeCbReg = ExRegisterCallback(Ctx->ChargeCb, ChargeMsg, NULL);
    }
    TRACE("BCBK", ((ULONG64)(ULONG)Status << 32) | (Ctx->ChargeCbReg != NULL), (ULONG_PTR)Ctx->ChargeCb);
}

static VOID ChargeMsgClose(PDEVICE_CONTEXT Ctx)
{
    if (Ctx->ChargeCbReg != NULL) {
        ExUnregisterCallback(Ctx->ChargeCbReg);
        Ctx->ChargeCbReg = NULL;
    }
    if (Ctx->ChargeCb != NULL) {
        ObDereferenceObject(Ctx->ChargeCb);
        Ctx->ChargeCb = NULL;
    }
}

/*
 * The charger's mode (CHG_CNFG_00 bits 3:0, Google's max77759 charger driver's values): MODE_OFF 0 = charger and buck
 * off (the phone runs from its battery, cable or not: the safety stops); MODE_BUCK 4 = buck on, charger off (the
 * phone runs from the cable, the battery rests: the full-charge hold, as Android's charge disable); MODE_OWN = what the
 * charger was in before this driver changed it (5, charger and buck on, as the bootloader leaves it), put back.
 * The bits 7:4 are kept. A mode this driver did not expect (not 5) is left alone for the hold. Under Ctx->Lock.
 */
#define MODE_OWN            (-1)
#define MODE_OFF            0
#define MODE_BUCK           4
#define MODE_CHG_BUCK       5

static VOID ChargerMode(PDEVICE_CONTEXT Ctx, LONG Want)
{
    ULONG Mode = 0, Now;

    if (Want == Ctx->ModeSet) {
        return;
    }
    if (!ReadReg(Ctx, CHG_ADDR, CHG_CNFG_00, 1, &Mode)) {
        return;
    }
    if (Ctx->ModeSet == MODE_OWN) {
        Ctx->ModeOwn = (LONG)Mode;                  /* as found, to put back */
    }
    if (Want == MODE_OWN) {
        Now = (Mode & 0xf0) | ((ULONG)Ctx->ModeOwn & 0x0f);
    } else if (Want == MODE_BUCK && (Ctx->ModeOwn & 0x0f) != MODE_CHG_BUCK) {
        return;                                     /* not charging as expected: nothing to hold */
    } else {
        Now = (Mode & 0xf0) | (ULONG)Want;
    }
    if (Now != Mode && !WriteReg(Ctx, CHG_ADDR, CHG_CNFG_00, (UCHAR)Now)) {
        return;
    }
    TRACE("BMOD", ((ULONG64)(ULONG)Want << 32) | Now, ((ULONG64)Mode << 32) | Ctx->State.SocPct);
    Ctx->ModeSet = Want;
    gDiag[3] = (gDiag[3] & ~((0xffULL << 24) | (3ULL << 62) | (1ULL << 60))) | ((ULONG64)(Ctx->ModeOwn & 0xff) << 24) |
               (Want == MODE_OFF ? 1ULL << 60 : 0) | (Want == MODE_BUCK ? 1ULL << 62 : 0);
}

/*
 * CHGCC for a limit in mA (as hakios.akita_battery.c's charge_limit_apply): never above the charger's own value (what
 * the bootloader set); the register is write protected: CHG_CNFG_06 CHGPROT (bits 3:2) lifted for the write and put
 * back. Under Ctx->Lock.
 */
static VOID ChargeCurrent(PDEVICE_CONTEXT Ctx, ULONG LimitMa)
{
    ULONG Cc = 0, Prot = 0;
    LONG Value;

    if (!ReadReg(Ctx, CHG_ADDR, CHG_CNFG_02, 1, &Cc)) {
        return;
    }
    if (Ctx->CcOwn < 0) {
        Ctx->CcOwn = (LONG)(Cc & 0x3f);
        TRACE("BCC0", Cc, Ctx->State.DesignMah);
    }
    Value = LimitMa <= 200 ? 0x03 : LimitMa >= 4000 ? 0x3c : 0x03 + (LONG)((LimitMa - 200) * 1000 / 66670);
    if (Value > Ctx->CcOwn && Ctx->CcOwn >= 0x03) {
        Value = Ctx->CcOwn;
    }
    if ((LONG)(Cc & 0x3f) == Value) {
        Ctx->CcApplied = Value;                     /* already so (on a cool phone: the charger's own, untouched) */
        return;
    }
    if (!ReadReg(Ctx, CHG_ADDR, CHG_CNFG_06, 1, &Prot)) {
        return;
    }
    if (!WriteReg(Ctx, CHG_ADDR, CHG_CNFG_06, (UCHAR)(Prot | 0x0c)) ||
        !WriteReg(Ctx, CHG_ADDR, CHG_CNFG_02, (UCHAR)((Cc & 0xc0) | (ULONG)Value))) {
        WriteReg(Ctx, CHG_ADDR, CHG_CNFG_06, (UCHAR)Prot);
        TRACE("BCCE", Cc, Prot);
        return;
    }
    WriteReg(Ctx, CHG_ADDR, CHG_CNFG_06, (UCHAR)Prot);
    Ctx->CcApplied = Value;
    gDiag[3] = (gDiag[3] & ~(0xffULL << 16)) | ((ULONG64)(UCHAR)Value << 16);
}

/*
 * CHARGE CONTROL, every tick (under Ctx->Lock), as Android holds charging on this phone:
 *
 *   - the battery's own temperature and voltage: google_battery's JEITA table (Woa64Jeita.h; no charging under 0 C or
 *     from 55 C, less current from 42 C and at the higher voltage tiers);
 *   - the phone's temperature: Woa64Thermal's fcc limit (Android's CHARGE controller on VIRTUAL-SKIN-CHARGE: less
 *     current from 34 C, charging stopped from 47 C);
 *   - the stricter of the two is applied: charging off = the charger's mode 0 (charger and buck off); otherwise CHGCC,
 *     never above the charger's own value; the mode back to what it was when charging may go on again;
 *   - the gauge unreadable GAUGE_FAILS_OFF looks in a row on a cable: charging off (no temperature, no charging);
 *   - the battery at 68 C or more two looks in a row (Android's BatteryService shutdown temperature): charging off and
 *     the phone powered off (BattPowerOff);
 *   - full on a cable: charging held off (buck only) until the charge drops under RECHARGE_PCT (see there).
 *
 * Traces: BJZ (JEITA zone or tier changed: temp | volt, zone | tier | mA), BLIM (the limit in force changed: mA, thermal
 * mA | its age), BMOD (the charger's mode changed: wanted | written, as found | percent), BCC0 (CHGCC as found), BHOT
 * (the battery's stop), BFUL / BRCH (the full-charge hold begins / charging resumes).
 */
static VOID ChargeControl(PDEVICE_CONTEXT Ctx, BOOLEAN Sampled)
{
    const BATT_STATE *S = &Ctx->State;
    ULONG LimitMa, ThermMa = 0, ThermState = 0;
    LONG JeitaMa;
    LONG64 Stamp = InterlockedCompareExchange64(&gThermStamp, 0, 0);
    ULONG64 AgeS = Stamp != 0 ? (KeQueryInterruptTime() - (ULONG64)Stamp) / 10000000ULL : ~0ULL;
    int OldZone = Ctx->Jeita.Zone, OldTier = Ctx->Jeita.Tier;

    if (!Sampled) {
        if (++Ctx->GaugeFails >= GAUGE_FAILS_OFF && Ctx->WasOnline && Ctx->ModeSet != MODE_OFF) {
            ChargerMode(Ctx, MODE_OFF);
            TRACE("BGFX", Ctx->GaugeFails, 0);
        }
        return;
    }
    Ctx->GaugeFails = 0;
    if (!S->Online) {
        JeitaSessionEnd(&Ctx->Jeita);
    }

    /* the full-charge hold (kept across a replug, as Android keeps its charge stop: a cable back at 90 % does not top up) */
    if (S->Online && !Ctx->FullHold && S->SocPct >= 100 &&
               (S->ChgState == 4 || (S->ChgState >= 2 && S->ChgState <= 3 && S->CurrentMa >= 0 &&
                                     (ULONG)S->CurrentMa <= S->DesignMah / FULL_TAPER_DIV))) {
        Ctx->FullHold = TRUE;
        TRACE("BFUL", ((ULONG64)S->SocPct << 32) | S->ChgState, ((ULONG64)S->VoltageMv << 32) | (ULONG)S->CurrentMa);
    } else if (Ctx->FullHold && S->SocPct < RECHARGE_PCT) {
        Ctx->FullHold = FALSE;
        TRACE("BRCH", S->SocPct, S->VoltageMv);
    }

    /* the battery's own stop */
    Ctx->HotInARow = S->TempDeciC >= BATT_STOP_DC ? Ctx->HotInARow + 1 : 0;
    if (Ctx->HotInARow >= BATT_STOP_READS && !Ctx->Stopping) {
        Ctx->Stopping = TRUE;
        gDiag[3] |= 1ULL << 61;
        ChargerMode(Ctx, MODE_OFF);
        TRACE("BHOT", S->TempDeciC, S->VoltageMv);
        BattPowerOff(Ctx);
        return;
    }

    JeitaMa = JeitaLimitMa(&Ctx->Jeita, S->TempDeciC, (int)S->VoltageMv, (int)S->DesignMah);
    if (AgeS <= THERM_STALE_S) {
        ThermMa = (ULONG)gThermLimitMa;
        ThermState = ThermMa == 0 ? 0 : ThermMa == WOA64_CHARGE_OFF ? 2 : 1;
    }
    if (JeitaMa <= 0 || ThermState == 2) {
        LimitMa = WOA64_CHARGE_OFF;
    } else {
        LimitMa = (ULONG)JeitaMa;
        if (ThermState == 1 && ThermMa < LimitMa) {
            LimitMa = ThermMa;
        }
    }

    if (Ctx->Jeita.Zone != OldZone || Ctx->Jeita.Tier != OldTier || Ctx->LastLimitMa == 0) {
        TRACE("BJZ ", ((ULONG64)(ULONG)S->TempDeciC << 32) | S->VoltageMv,
              ((ULONG64)(ULONG)(Ctx->Jeita.Zone + 1) << 40) | ((ULONG64)(ULONG)Ctx->Jeita.Tier << 32) | (ULONG)JeitaMa);
    }
    gDiag[5] = (gDiag[5] & 0xffffffffULL) | ((ULONG64)(ULONG)gThermMsgs << 32);
    if (gThermMsgs == 0 && ++Ctx->NoMsgLooks == 6) {             /* bring-up: no message for 30-60 s: who is there? */
        UNICODE_STRING Name;
        OBJECT_ATTRIBUTES Oa;
        PCALLBACK_OBJECT Again = NULL;
        NTSTATUS St;

        RtlInitUnicodeString(&Name, L"\\Callback\\Woa64Charge");
        InitializeObjectAttributes(&Oa, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        St = ExCreateCallback(&Again, &Oa, FALSE, TRUE);
        TRACE("BCB2", ((ULONG64)(ULONG)St << 32) | (ULONG)AgeS, ((ULONG64)(ULONG_PTR)Again));
        if (NT_SUCCESS(St)) {
            ObDereferenceObject(Again);
        }
    }
    if (LimitMa != Ctx->LastLimitMa) {
        TRACE("BLIM", LimitMa, ((ULONG64)ThermMa << 32) | (ULONG)(AgeS > 0xffffffffULL ? 0xffffffffULL : AgeS));
        Ctx->LastLimitMa = LimitMa;
    }
    gDiag[3] = (gDiag[3] & ((0xffULL << 16) | (0xffULL << 24) | (1ULL << 60) | (3ULL << 62))) | (LimitMa & 0xffff) |
               ((ULONG64)(USHORT)(SHORT)S->TempDeciC << 32) | ((ULONG64)(ULONG)((Ctx->Jeita.Zone + 1) & 0xf) << 48) |
               ((ULONG64)(ULONG)(Ctx->Jeita.Tier & 0xf) << 52) | ((ULONG64)ThermState << 56) |
               (Ctx->Stopping ? 1ULL << 61 : 0);

    if (LimitMa == WOA64_CHARGE_OFF) {
        ChargerMode(Ctx, MODE_OFF);                 /* a safety stop: stricter than the hold */
        return;
    }
    ChargeCurrent(Ctx, LimitMa);                    /* the current first, then the charger on again */
    ChargerMode(Ctx, Ctx->FullHold ? MODE_BUCK : MODE_OWN);
}

/* --- battery class callbacks (PASSIVE_LEVEL) --- */

NTSTATUS BattQueryTag(PVOID Context, PULONG BatteryTag)
{
    PDEVICE_CONTEXT Ctx = Context;

    BOOLEAN Here = Ctx->Usable && Ctx->State.Present;

    *BatteryTag = Here ? BATTERY_TAG : BATTERY_TAG_INVALID;
    return Here ? STATUS_SUCCESS : STATUS_NO_SUCH_DEVICE;
}

static NTSTATUS PutString(PCWSTR Str, PVOID Buffer, ULONG BufferLength, PULONG ReturnedLength)
{
    ULONG Bytes = (ULONG)((wcslen(Str) + 1) * sizeof(WCHAR));

    *ReturnedLength = Bytes;
    if (Buffer == NULL || BufferLength < Bytes) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    RtlCopyMemory(Buffer, Str, Bytes);
    return STATUS_SUCCESS;
}

NTSTATUS BattQueryInformation(PVOID Context, ULONG BatteryTag, BATTERY_QUERY_INFORMATION_LEVEL Level, LONG AtRate,
                              PVOID Buffer, ULONG BufferLength, PULONG ReturnedLength)
{
    PDEVICE_CONTEXT Ctx = Context;
    BATT_STATE S;
    PVOID Src = NULL;
    ULONG Size = 0, Value;
    BATTERY_INFORMATION Info;
    BATTERY_REPORTING_SCALE Scale;

    UNREFERENCED_PARAMETER(AtRate);
    if (BatteryTag != BATTERY_TAG || !Ctx->Usable) {
        return STATUS_NO_SUCH_DEVICE;
    }
    WdfWaitLockAcquire(Ctx->Lock, NULL);
    S = Ctx->State;
    WdfWaitLockRelease(Ctx->Lock);

    switch (Level) {
    case BatteryInformation:
        RtlZeroMemory(&Info, sizeof(Info));
        Info.Capabilities = BATTERY_SYSTEM_BATTERY;
        Info.Technology = 1;                                    /* rechargeable */
        RtlCopyMemory(Info.Chemistry, "LION", 4);
        Info.DesignedCapacity = Mwh(S.DesignMah);
        Info.FullChargedCapacity = Mwh(S.FullMah);
        Info.DefaultAlert1 = Info.FullChargedCapacity * 7 / 100;
        Info.DefaultAlert2 = Info.FullChargedCapacity * 4 / 100;
        Info.CriticalBias = 0;
        Info.CycleCount = S.Cycles;
        Src = &Info;
        Size = sizeof(Info);
        break;
    case BatteryGranularityInformation:
        Scale.Granularity = max(Mwh(S.FullMah) / 100, 1);
        Scale.Capacity = Mwh(S.FullMah);
        Src = &Scale;
        Size = sizeof(Scale);
        break;
    case BatteryTemperature:
        Value = (ULONG)(S.TempDeciC + 2732);                    /* tenths of a kelvin */
        Src = &Value;
        Size = sizeof(Value);
        break;
    case BatteryEstimatedTime:
        Value = (S.Online || S.TteS == 0xffffffff) ? BATTERY_UNKNOWN_TIME : S.TteS;
        Src = &Value;
        Size = sizeof(Value);
        break;
    case BatteryDeviceName:
        return PutString(L"Pixel 8a battery", Buffer, BufferLength, ReturnedLength);
    case BatteryManufactureName:
        return PutString(L"Google", Buffer, BufferLength, ReturnedLength);
    case BatteryUniqueID:
        return PutString(L"akita-bat0", Buffer, BufferLength, ReturnedLength);
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    *ReturnedLength = Size;
    if (Buffer == NULL || BufferLength < Size) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    RtlCopyMemory(Buffer, Src, Size);
    return STATUS_SUCCESS;
}

NTSTATUS BattQueryStatus(PVOID Context, ULONG BatteryTag, PBATTERY_STATUS BatteryStatus)
{
    PDEVICE_CONTEXT Ctx = Context;
    BATT_STATE S;
    ULONG Full;

    if (BatteryTag != BATTERY_TAG || !Ctx->Usable) {
        return STATUS_NO_SUCH_DEVICE;
    }
    WdfWaitLockAcquire(Ctx->Lock, NULL);
    S = Ctx->State;
    WdfWaitLockRelease(Ctx->Lock);
    Full = Mwh(S.FullMah);
    BatteryStatus->PowerState = PowerState(&S);
    BatteryStatus->Capacity = Full * S.SocPct / 100;
    BatteryStatus->Voltage = S.VoltageMv;
    BatteryStatus->Rate = (LONG)(((LONGLONG)S.CurrentMa * (LONGLONG)S.VoltageMv) / 1000);   /* mW, + charging */
    return STATUS_SUCCESS;
}

NTSTATUS BattSetStatusNotify(PVOID Context, ULONG BatteryTag, PBATTERY_NOTIFY BatteryNotify)
{
    UNREFERENCED_PARAMETER(BatteryNotify);
    return (BatteryTag == BATTERY_TAG && ((PDEVICE_CONTEXT)Context)->Usable) ? STATUS_SUCCESS : STATUS_NO_SUCH_DEVICE;
}

NTSTATUS BattDisableStatusNotify(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    return STATUS_SUCCESS;
}

NTSTATUS BattSetInformation(PVOID Context, ULONG BatteryTag, BATTERY_SET_INFORMATION_LEVEL Level, PVOID Buffer)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(BatteryTag);
    UNREFERENCED_PARAMETER(Level);
    UNREFERENCED_PARAMETER(Buffer);
    return STATUS_NOT_SUPPORTED;
}

/* --- polling --- */

VOID BattTick(WDFTIMER Timer)
{
    PDEVICE_CONTEXT Ctx = GetContext(WdfTimerGetParentObject(Timer));
    BOOLEAN Ok, Notify = FALSE;
    ULONG Power = 0;

    WdfWaitLockAcquire(Ctx->Lock, NULL);
    Ok = Sample(Ctx);
    if (Ok) {
        InputLimit(Ctx);
        if (Ctx->State.Online && !Ctx->WasOnline) {
            AfterReplug(Ctx);
        }
    }
    ChargeControl(Ctx, Ok);                         /* also without a sample: the gauge's absence is a reason too */
    if (Ok) {
        Ctx->WasOnline = Ctx->State.Online;
        Power = PowerState(&Ctx->State);
        Notify = Ctx->State.SocPct != Ctx->LastSoc || Power != Ctx->LastPowerState;
        Ctx->LastSoc = Ctx->State.SocPct;
        Ctx->LastPowerState = Power;
    }
    WdfWaitLockRelease(Ctx->Lock);
    if (Notify) {
        WdfWaitLockAcquire(Ctx->ClassLock, NULL);
        if (Ctx->ClassHandle != NULL) {
            BatteryClassStatusNotify(Ctx->ClassHandle);
            gDiag[7]++;
        }
        WdfWaitLockRelease(Ctx->ClassLock);
        TRACE("BNTF", ((ULONG64)Ctx->State.SocPct << 32) | Power, ((ULONG64)Ctx->State.VoltageMv << 32) |
              (ULONG)Ctx->State.CurrentMa);
    }
    WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_SEC(Ctx->WasOnline ? POLL_CABLE_S : POLL_S));
}

/* --- PnP / power --- */

NTSTATUS BattPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);
    ULONG i, Count = WdfCmResourceListGetCount(Translated), Design = 0;
    BATTERY_MINIPORT_INFO Init;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Raw);
    for (i = 0; i < Count && Ctx->Hsi2c == NULL; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR D = WdfCmResourceListGetDescriptor(Translated, i);

        if (D != NULL && D->Type == CmResourceTypeMemory && D->u.Memory.Length >= HSI2C_SIZE) {
            Ctx->Hsi2c = (volatile UCHAR *)MmMapIoSpace(D->u.Memory.Start, HSI2C_SIZE, MmNonCached);
        }
    }
    if (Ctx->Hsi2c == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* what the bootloader left: CTL, CONF | FIFO_CTL, fast-mode timing, USI */
    TRACE("BCTL", ((ULONG64)Rd(Ctx, HSI2C_CTL) << 32) | Rd(Ctx, HSI2C_CONF),
          ((ULONG64)Rd(Ctx, HSI2C_FIFO_CTL) << 32) | Rd(Ctx, HSI2C_INT_ENABLE));
    TRACE("BTIM", ((ULONG64)Rd(Ctx, HSI2C_TIMING_FS1) << 32) | Rd(Ctx, HSI2C_TIMING_FS2),
          ((ULONG64)Rd(Ctx, HSI2C_TIMING_FS3) << 32) | Rd(Ctx, HSI2C_TIMING_SLA));
    TRACE("BUSI", ((ULONG64)Rd(Ctx, USI_CON) << 32) | Rd(Ctx, USI_OPTION),
          ((ULONG64)Rd(Ctx, HSI2C_TIMEOUT) << 32) | Rd(Ctx, HSI2C_ADDR));
    Snapshot(Ctx, "BST0");

    /* as akios_i2c11.c's bus_ready(): automatic mode and both FIFOs on if not left on (MASTER is set per transfer) */
    if ((Rd(Ctx, HSI2C_CONF) & CONF_AUTO_MODE) == 0 ||
        (Rd(Ctx, HSI2C_FIFO_CTL) & (FIFO_RX_EN | FIFO_TX_EN)) != (FIFO_RX_EN | FIFO_TX_EN)) {
        TRACE("BFIX", Rd(Ctx, HSI2C_CONF), Rd(Ctx, HSI2C_FIFO_CTL));
        Wr(Ctx, HSI2C_CONF, Rd(Ctx, HSI2C_CONF) | CONF_AUTO_MODE);
        Wr(Ctx, HSI2C_FIFO_CTL, Rd(Ctx, HSI2C_FIFO_CTL) | FIFO_RX_EN | FIFO_TX_EN);
    }

    Ctx->CcOwn = Ctx->CcApplied = Ctx->ModeOwn = -1;
    Ctx->ModeSet = MODE_OWN;
    ChargeMsgOpen(Ctx);

    WdfWaitLockAcquire(Ctx->Lock, NULL);
    Ctx->Verbose = 4;
    if (ReadReg(Ctx, FG_ADDR, FG_DESIGNCAP, 2, &Design) && Design * 2 >= 1000 && Design * 2 <= 10000) {
        Ctx->Usable = Sample(Ctx);
    }
    WdfWaitLockRelease(Ctx->Lock);
    TRACE("BDES", Design, Ctx->Usable);
    if (!Ctx->Usable) {
        return STATUS_SUCCESS;
    }
    TRACE("BSMP", ((ULONG64)Ctx->State.SocPct << 32) | Ctx->State.VoltageMv,
          ((ULONG64)(ULONG)Ctx->State.CurrentMa << 32) | (Ctx->State.Online | (Ctx->State.Charging << 1)));
    Ctx->LastSoc = Ctx->State.SocPct;
    Ctx->LastPowerState = PowerState(&Ctx->State);
    Ctx->WasOnline = TRUE;                  /* the bootloader left the first cable connected */
    WdfWaitLockAcquire(Ctx->Lock, NULL);
    InputLimit(Ctx);
    WdfWaitLockRelease(Ctx->Lock);

    RtlZeroMemory(&Init, sizeof(Init));
    Init.MajorVersion = BATTERY_CLASS_MAJOR_VERSION;
    Init.MinorVersion = BATTERY_CLASS_MINOR_VERSION;
    Init.Context = Ctx;
    Init.QueryTag = BattQueryTag;
    Init.QueryInformation = BattQueryInformation;
    Init.SetInformation = BattSetInformation;
    Init.QueryStatus = BattQueryStatus;
    Init.SetStatusNotify = BattSetStatusNotify;
    Init.DisableStatusNotify = BattDisableStatusNotify;
    Init.Pdo = WdfDeviceWdmGetPhysicalDevice(Device);
    Init.DeviceName = NULL;
    WdfWaitLockAcquire(Ctx->ClassLock, NULL);
    Status = BatteryClassInitializeDevice(&Init, &Ctx->ClassHandle);
    WdfWaitLockRelease(Ctx->ClassLock);
    TRACE("BCLS", Status, 0);
    return Status;
}

NTSTATUS BattReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(Translated);
    WdfWaitLockAcquire(Ctx->ClassLock, NULL);
    if (Ctx->ClassHandle != NULL) {
        BatteryClassUnload(Ctx->ClassHandle);
        Ctx->ClassHandle = NULL;
    }
    WdfWaitLockRelease(Ctx->ClassLock);
    ChargeMsgClose(Ctx);                    /* (charging is left as it is: limited or off stays so until the next boot) */
    Ctx->Usable = FALSE;
    if (Ctx->Hsi2c != NULL) {
        MmUnmapIoSpace((PVOID)Ctx->Hsi2c, HSI2C_SIZE);
        Ctx->Hsi2c = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS BattD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(Previous);
    if (Ctx->Usable) {
        WdfTimerStart(Ctx->Timer, WDF_REL_TIMEOUT_IN_SEC(POLL_S));
    }
    return STATUS_SUCCESS;
}

NTSTATUS BattD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    WdfTimerStop(GetContext(Device)->Timer, TRUE);
    return STATUS_SUCCESS;
}

/* IOCTLs go to battc first (as the WDK's simbatt sample does); what it does not know goes on to the framework */
NTSTATUS BattPreprocessDeviceControl(WDFDEVICE Device, PIRP Irp)
{
    PDEVICE_CONTEXT Ctx = GetContext(Device);
    NTSTATUS Status = STATUS_NOT_SUPPORTED;

    WdfWaitLockAcquire(Ctx->ClassLock, NULL);
    if (Ctx->ClassHandle != NULL) {
        Status = BatteryClassIoctl(Ctx->ClassHandle, Irp);
    }
    WdfWaitLockRelease(Ctx->ClassLock);
    if (Status == STATUS_NOT_SUPPORTED) {
        IoSkipCurrentIrpStackLocation(Irp);
        Status = WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
    }
    return Status;
}

NTSTATUS BattDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_TIMER_CONFIG TimerConfig;
    WDFDEVICE Device;
    PDEVICE_CONTEXT Ctx;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
    Pnp.EvtDevicePrepareHardware = BattPrepareHardware;
    Pnp.EvtDeviceReleaseHardware = BattReleaseHardware;
    Pnp.EvtDeviceD0Entry = BattD0Entry;
    Pnp.EvtDeviceD0Exit = BattD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);
    Status = WdfDeviceInitAssignWdmIrpPreprocessCallback(Init, BattPreprocessDeviceControl, IRP_MJ_DEVICE_CONTROL,
                                                         NULL, 0);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, DEVICE_CONTEXT);
    Status = WdfDeviceCreate(&Init, &Attributes, &Device);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Ctx = GetContext(Device);
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Device;
    Status = WdfWaitLockCreate(&Attributes, &Ctx->Lock);
    if (NT_SUCCESS(Status)) {
        Status = WdfWaitLockCreate(&Attributes, &Ctx->ClassLock);
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    /* one-shot, re-armed by each tick; passive level: the I2C reads stall and take wait locks */
    WDF_TIMER_CONFIG_INIT(&TimerConfig, BattTick);
    TimerConfig.TolerableDelay = 1000;
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = Device;
    Attributes.ExecutionLevel = WdfExecutionLevelPassive;
    Status = WdfTimerCreate(&TimerConfig, &Attributes, &Ctx->Timer);
    TRACE("BADD", Status, 0);
    return Status;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;
    WDFDRIVER Driver;
    WDFKEY Key;
    ULONG Value = 0;
    NTSTATUS Status;
    DECLARE_CONST_UNICODE_STRING(Name, L"MonitorTrace");

    WDF_DRIVER_CONFIG_INIT(&Config, BattDeviceAdd);
    Status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, &Driver);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &Key))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &Name, &Value))) {
            gTrace = Value == 1;
        }
        WdfRegistryClose(Key);
    }
    TRACE("BDRV", 0, 0);
    return STATUS_SUCCESS;
}

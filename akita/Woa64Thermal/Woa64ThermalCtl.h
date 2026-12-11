/*
 * Woa64ThermalCtl.h: Android's thermal policy for the Pixel 8a (akita), as its thermal HAL runs it, for Woa64Thermal.
 *
 * A port of AkIOS' hakios.akita_dvfs.c controllers (themselves a port of hardware/google/pixel thermal/utils/
 * thermal_throttling.cpp: updatePowerBudget, allocatePowerToCdev, updateCdevRequestByPower,
 * computeCoolingDevicesRequest) with the phone's own numbers: /vendor/etc/thermal_info_config.json's controllers on
 * VIRTUAL-SKIN and VIRTUAL-SKIN-CHARGE, read again from the phone on 2026-12-10, and each cooling device's power per
 * state (the kernel's state2power tables; for fcc the device tree's google,thermal-mitigation-budgets).
 *
 *   - six PID controllers: CPU-LIGHT (aims at 39 C of skin, from 37), CPU-MID (41 from 39), CPU-HIGH (43 from 41),
 *     SOC (45 from 37, with hard limits at 52 and 55), GPU (45 from 43) and CHARGE (38 of charge skin, from 34; hard
 *     limit "charging stopped" at 47 and up). Each gives a power budget (sustainable power + P + I within its limits)
 *     shared among its cooling devices, by weight and by what each device really used at its load (Android's
 *     low-power-device check with its power rails; here from the clock each cluster ran at and its busy share);
 *   - per severity a ceiling (the most throttling a controller may ask for) and at 52-55 C (CHARGE: 47-55) a hard
 *     limit (the least it must ask for); a device's state moves a step at a time, and each device takes the most
 *     throttling request of all controllers;
 *   - severities: up at a threshold, down only under it less its hysteresis (getSeverityFromThresholds);
 *   - the cadence: a look every 2 s; the PIDs at once when a severity changed and every 7 s while any controller is
 *     above severity 0 (the HAL's PassiveDelay).
 *
 * Cooling devices: a CPU cluster's state n caps it n steps under its top (cpufreq_cooling's way); the GPU's state is
 * computed (it is part of the budget sharing) but nothing on Windows applies it yet; fcc's state n is the charge
 * current google,thermal-mitigation[n] (uA), state 26 = charging stopped (Android disables charging there).
 *
 * No kernel or CRT dependency: included by Woa64Thermal.c and by the PC test (re/thermal/pctest).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef WOA64_THERMAL_CTL_H
#define WOA64_THERMAL_CTL_H

enum { W64T_CD_LITTLE, W64T_CD_MID, W64T_CD_BIG, W64T_CD_GPU, W64T_CD_FCC, W64T_NCDEV };

/* mW per state (state 0 = no throttling): the clusters' and the GPU's state2power, fcc's mitigation budgets */
static const int gW64tCdPower[W64T_NCDEV][27] = {
    { 780, 620, 228, 180, 148, 124, 100, 76, 48, 44 },
    { 6056, 5088, 4168, 3216, 2552, 1796, 1472, 1280, 1064, 832, 624, 456, 424, 340, 236 },
    { 3714, 3175, 2415, 1911, 1533, 1363, 1145, 1034, 784, 675, 535, 391, 321, 213, 116 },
    { 2161, 1994, 1802, 1475, 1230, 1041, 881, 758, 653, 561, 483, 414, 192 },
    { 4673, 4400, 4136, 3862, 3611, 3369, 3135, 2861, 2636, 2421, 2220, 2028, 1841, 1665, 1497, 1350, 1209, 1075, 947,
      844, 744, 646, 582, 512, 435, 353, 0 },
};
static const int gW64tCdStates[W64T_NCDEV] = { 10, 15, 15, 13, 27 };

/* fcc state n -> charge current (uA), google,thermal-mitigation on this phone; state 26 = charging stopped */
#define W64T_FCC_OFF_STATE 26
static const int gW64tFccUa[26] = {
    4000000, 3860000, 3720000, 3580000, 3440000, 3300000, 3160000, 3020000, 2880000, 2740000, 2600000, 2460000,
    2320000, 2180000, 2040000, 1900000, 1760000, 1620000, 1480000, 1340000, 1200000, 1060000, 920000, 780000, 640000,
    500000,
};

#define W64T_NOT_SET  0x7fffffff
#define W64T_ANY_STEP 1000

typedef struct {
    int Cdev, Weight;               /* weight in thousandths */
    int ThrottleStep, ReleaseStep;
    int Ceiling[7], Limit[7];       /* the most and the least throttling at each severity */
} W64T_BINDING;

typedef struct {
    const char *Name;
    int Source;                     /* 0 VIRTUAL-SKIN, 1 VIRTUAL-SKIN-CHARGE */
    int IDefault;                   /* the integral to start from, mW */
    int Hot[7], Hyst[7];            /* millidegrees; W64T_NOT_SET where Android has NAN */
    int Target;                     /* the severity whose threshold the PID aims at */
    int KPo, KPu, KI, IMax, SPower, MinPower, MaxPower, ICutoff;   /* mW per degree, mW, degrees */
    int NBind;
    W64T_BINDING Bind[4];
    /* state */
    int Severity;
    long long IBudgetUw;            /* the integral, microwatts */
    int PrevBudget;
    int Request[4];                 /* each binding's state */
} W64T_CONTROLLER;

#define N_ W64T_NOT_SET
static W64T_CONTROLLER gW64tCtls[] = {
    { "CPU-LIGHT", 0, 0, { N_, 37000, 39000, N_, N_, N_, N_ }, { 0, 1900, 1900, 0, 0, 0, 0 }, 2,
      400, 400, 5, 2200, 800, 800, 4600, 4, 3, {
        { W64T_CD_LITTLE, 1000, 1, 1, { 0, 2, 2, 2, 2, 2, 2 }, { 0 } },
        { W64T_CD_MID, 1000, 2, 1, { 0, 6, 6, 6, 6, 6, 6 }, { 0 } },
        { W64T_CD_BIG, 1000, 2, 1, { 0, 8, 8, 8, 8, 8, 8 }, { 0 } } }, 0, 0, 0, { 0 } },
    { "CPU-MID", 0, 0, { N_, 39000, 41000, N_, N_, N_, N_ }, { 0, 0, 1900, 0, 0, 0, 0 }, 2,
      400, 400, 5, 1500, 700, 0, 2800, 4, 3, {
        { W64T_CD_LITTLE, 292, 1, 1, { 0, 6, 6, 6, 6, 6, 6 }, { 0 } },
        { W64T_CD_MID, 804, 2, 1, { 0, 9, 9, 9, 9, 9, 9 }, { 0 } },
        { W64T_CD_BIG, 342, 2, 1, { 0, 12, 12, 12, 12, 12, 12 }, { 0 } } }, 0, 0, 0, { 0 } },
    { "CPU-HIGH", 0, 0, { N_, 41000, 43000, 52000, N_, N_, N_ }, { 0, 0, 1900, 1900, 0, 0, 0 }, 2,
      400, 400, 5, 1000, 600, 0, 1600, 4, 3, {
        { W64T_CD_LITTLE, 156, 1, 1, { 0, 8, 8, 8, 8, 8, 8 }, { 0 } },
        { W64T_CD_MID, 428, 2, 1, { 0, 11, 11, 11, 11, 11, 11 }, { 0 } },
        { W64T_CD_BIG, 225, 2, 1, { 0, 13, 13, 13, 13, 13, 13 }, { 0 } } }, 0, 0, 0, { 0 } },
    { "SOC", 0, 0, { N_, 37000, 43000, 45000, 47000, 52000, 55000 }, { 0, 1900, 1900, 1900, 1400, 1900, 1900 }, 3,
      300, 300, 5, 2600, 800, 800, 3900, 8, 4, {
        { W64T_CD_LITTLE, 1000, 1, 1, { 0, 8, 8, 8, 8, 9, 9 }, { 0, 0, 0, 0, 0, 9, 9 } },
        { W64T_CD_MID, 1000, 1, 1, { 0, 11, 11, 11, 11, 14, 14 }, { 0, 0, 0, 0, 0, 14, 14 } },
        { W64T_CD_BIG, 1000, 1, 1, { 0, 13, 13, 13, 13, 14, 14 }, { 0, 0, 0, 0, 0, 14, 14 } },
        { W64T_CD_GPU, 1000, 1, 1, { 0, 9, 9, 9, 9, 11, 11 }, { 0, 0, 0, 0, 0, 11, 11 } } }, 0, 0, 0, { 0 } },
    { "GPU", 0, 0, { N_, 43000, 45000, 46500, 52000, N_, N_ }, { 0, 1900, 1900, 1400, 1900, 0, 0 }, 2,
      700, 700, 5, 1723, 473, 0, 2500, 4, 1, {
        { W64T_CD_GPU, 1000, W64T_ANY_STEP, W64T_ANY_STEP, { 0, 8, 8, 9, 11, 11, 11 }, { 0 } } }, 0, 0, 0, { 0 } },
    { "CHARGE", 1, 1600, { N_, 34000, 38000, 41000, 45000, 47000, 55000 }, { 0, 1900, 3900, 2900, 3900, 1900, 1900 },
      2, 600, 400, 21, 1600, 2200, 300, 6000, 6, 1, {
        { W64T_CD_FCC, 1000, 1, 1, { 0, 21, 21, 21, 26, 26, 26 }, { 0, 0, 0, 0, 0, 26, 26 } } }, 0, 0, 0, { 0 } },
};
#undef N_
#define W64T_NCTLS ((int)(sizeof(gW64tCtls) / sizeof(gW64tCtls[0])))

static int gW64tState[W64T_NCDEV];          /* the result: each cooling device's state (0 none) */
static unsigned long long gW64tPidLastMs;   /* when the PIDs last ran */
static int gW64tPidRan;                     /* the PIDs ran at least once */

/* what each device used, for the budget sharing: summed per look, averaged when the PIDs run */
static unsigned long long gW64tEstMwAcc[W64T_NCDEV], gW64tEstLoadAcc[W64T_NCDEV];
static unsigned gW64tEstLooks;
static int gW64tEstMw[W64T_NCDEV], gW64tEstLoad[W64T_NCDEV];
static int gW64tEstKnown;

/* one look of a device that is running: its state from its top (0 = at the top step) and its busy share (percent) */
static __inline void W64tPowerLook(int Cdev, int StateFromTop, int LoadPct)
{
    if (Cdev < 0 || Cdev >= W64T_NCDEV || StateFromTop < 0 || StateFromTop >= gW64tCdStates[Cdev]) {
        return;
    }
    LoadPct = LoadPct < 0 ? 0 : LoadPct > 100 ? 100 : LoadPct;
    gW64tEstMwAcc[Cdev] += (unsigned long long)gW64tCdPower[Cdev][StateFromTop] * (unsigned long long)LoadPct / 100;
    gW64tEstLoadAcc[Cdev] += (unsigned long long)LoadPct;
}

/* after each look's W64tPowerLook calls */
static __inline void W64tLookDone(void)
{
    gW64tEstLooks++;
}

/* the HAL's getSeverityFromThresholds (hot side): up at a threshold, down only under it less its hysteresis */
static __inline int W64tSeverityOf(const W64T_CONTROLLER *C, int Mc)
{
    int Hot = 0, Hyst = 0, S;

    for (S = 1; S < 7; S++) {
        if (C->Hot[S] == W64T_NOT_SET) {
            continue;
        }
        if (Mc >= C->Hot[S]) {
            Hot = S;
        }
        if (Mc >= C->Hot[S] - C->Hyst[S]) {
            Hyst = S;
        }
    }
    return Hot > C->Severity ? Hot : (Hyst < C->Severity ? Hyst : C->Severity);
}

static __inline int W64tStateForPower(int Cdev, long long Mw)
{
    int i;

    for (i = 0; i < gW64tCdStates[Cdev] - 1; i++) {
        if (Mw >= gW64tCdPower[Cdev][i]) {
            break;
        }
    }
    return i;
}

/* one controller's update (updatePowerBudget + allocatePowerToCdev + updateCdevRequestByPower) */
static __inline void W64tPidUpdate(W64T_CONTROLLER *C, int Mc)
{
    int Sev = C->Severity, B, Err, TotalWeight = 0, RestWeight;
    int FullyThrottled = 1, FullyReleased = 1, ByPower = gW64tEstKnown;
    int Own[4] = { 0, 0, 0, 0 };
    long long PUw, Budget, Rest;

    if (Sev == 0) {
        for (B = 0; B < C->NBind; B++) {
            C->Request[B] = 0;      /* (the ceiling at severity 0 is 0: all released) */
        }
        C->IBudgetUw = (long long)C->IDefault * 1000;
        return;
    }
    for (B = 0; B < C->NBind; B++) {
        if (C->Request[B] > C->Bind[B].Limit[Sev]) {
            FullyReleased = 0;
        }
        if (C->Request[B] < C->Bind[B].Ceiling[Sev]) {
            FullyThrottled = 0;
        }
    }
    Err = C->Hot[C->Target] - Mc;                                   /* millidegrees */
    PUw = (long long)Err * (Err < 0 ? C->KPo : C->KPu);             /* mdeg * mW/deg = uW */
    if (Err < C->ICutoff * 1000) {
        if ((Err < 0 && C->PrevBudget > C->MinPower && !FullyThrottled) ||
            (Err > 0 && C->PrevBudget < C->MaxPower && !FullyReleased)) {
            C->IBudgetUw += (long long)Err * C->KI;
        }
    }
    if (C->IBudgetUw > (long long)C->IMax * 1000) {
        C->IBudgetUw = (long long)C->IMax * 1000;
    } else if (C->IBudgetUw < -(long long)C->IMax * 1000) {
        C->IBudgetUw = -(long long)C->IMax * 1000;
    }
    Budget = C->SPower + (PUw + C->IBudgetUw) / 1000;
    Budget = Budget < C->MinPower ? C->MinPower : Budget > C->MaxPower ? C->MaxPower : Budget;
    C->PrevBudget = (int)Budget;

    for (B = 0; B < C->NBind; B++) {
        TotalWeight += C->Bind[B].Weight;
    }
    RestWeight = TotalWeight;
    Rest = Budget;
    if (ByPower) {
        /* Android's low-power-device check: a device under its share, not throttled by this controller, gets what it uses */
        for (B = 0; B < C->NBind; B++) {
            int Cd = C->Bind[B].Cdev;

            if (Cd != W64T_CD_FCC && C->Request[B] == 0 &&
                gW64tEstMw[Cd] < Budget * C->Bind[B].Weight / TotalWeight) {
                Own[B] = 1;
                Rest -= gW64tEstMw[Cd];
                RestWeight -= C->Bind[B].Weight;
            }
        }
    }
    for (B = 0; B < C->NBind; B++) {
        const W64T_BINDING *D = &C->Bind[B];
        int Cd = D->Cdev, Cur = C->Request[B], Step, To;
        long long Mine;

        if (Own[B]) {
            continue;               /* (its request stays 0: released) */
        }
        Mine = RestWeight > 0 ? Rest * D->Weight / RestWeight : 0;
        if (ByPower && Cd != W64T_CD_FCC) {
            Mine = Mine * 100 / (gW64tEstLoad[Cd] < 20 ? 20 : gW64tEstLoad[Cd]);   /* at the load it had */
        }
        Mine = Mine > gW64tCdPower[Cd][0] ? gW64tCdPower[Cd][0] : Mine < 0 ? 0 : Mine;
        if (D->ReleaseStep != W64T_ANY_STEP) {                  /* no faster release than its step */
            Step = D->ReleaseStep;
            while (Cur - Step > D->Limit[Sev] && Cur - Step > 0 &&
                   gW64tCdPower[Cd][Cur - Step] == gW64tCdPower[Cd][Cur]) {
                Step++;
            }
            To = Cur - Step > 0 ? Cur - Step : 0;
            Mine = Mine < gW64tCdPower[Cd][To] ? Mine : gW64tCdPower[Cd][To];
        }
        if (D->ThrottleStep != W64T_ANY_STEP) {                 /* no faster throttling than its step */
            Step = D->ThrottleStep;
            while (Cur + Step < D->Ceiling[Sev] && gW64tCdPower[Cd][Cur + Step] == gW64tCdPower[Cd][Cur]) {
                Step++;
            }
            To = Cur + Step < D->Ceiling[Sev] ? Cur + Step : D->Ceiling[Sev];
            Mine = Mine > gW64tCdPower[Cd][To] ? Mine : gW64tCdPower[Cd][To];
        }
        C->Request[B] = W64tStateForPower(Cd, Mine);
    }
}

#define W64T_STEP_CHANGED       1   /* a cooling device's state changed */
#define W64T_STEP_LEVEL         2   /* a controller's severity changed */

/*
 * One look (every 2 s): skin and charge skin in millidegrees, the time in ms. Returns W64T_STEP_* bits; the result is
 * in gW64tState. Each device takes the most throttling request (max of the PID's and the hard limit, no more than the
 * ceiling).
 */
static __inline int W64tStep(int SkinMc, int ChargeMc, unsigned long long NowMs)
{
    int i, B, D, LevelChanged = 0, Any = 0, Changed = 0;
    int Next[W64T_NCDEV] = { 0, 0, 0, 0, 0 };

    for (i = 0; i < W64T_NCTLS; i++) {
        int T = gW64tCtls[i].Source ? ChargeMc : SkinMc;
        int Sev = W64tSeverityOf(&gW64tCtls[i], T);

        if (Sev != gW64tCtls[i].Severity) {
            gW64tCtls[i].Severity = Sev;
            LevelChanged = 1;
        }
        Any |= Sev > 0;
    }
    if (!LevelChanged && (!Any || (gW64tPidRan && NowMs < gW64tPidLastMs + 7000))) {
        return 0;
    }
    gW64tPidLastMs = NowMs;
    gW64tPidRan = 1;
    if (gW64tEstLooks > 0) {
        for (D = 0; D < W64T_NCDEV; D++) {
            gW64tEstMw[D] = (int)(gW64tEstMwAcc[D] / gW64tEstLooks);
            gW64tEstLoad[D] = (int)(gW64tEstLoadAcc[D] / gW64tEstLooks);
            gW64tEstMwAcc[D] = gW64tEstLoadAcc[D] = 0;
        }
        gW64tEstLooks = 0;
        gW64tEstKnown = 1;
    }
    for (i = 0; i < W64T_NCTLS; i++) {
        W64T_CONTROLLER *C = &gW64tCtls[i];

        W64tPidUpdate(C, C->Source ? ChargeMc : SkinMc);
        for (B = 0; B < C->NBind; B++) {
            int Want = C->Request[B] > C->Bind[B].Limit[C->Severity] ? C->Request[B] : C->Bind[B].Limit[C->Severity];

            Want = Want < C->Bind[B].Ceiling[C->Severity] ? Want : C->Bind[B].Ceiling[C->Severity];
            Next[C->Bind[B].Cdev] = Want > Next[C->Bind[B].Cdev] ? Want : Next[C->Bind[B].Cdev];
        }
    }
    for (D = 0; D < W64T_NCDEV; D++) {
        Changed |= Next[D] != gW64tState[D];
        gW64tState[D] = Next[D];
    }
    return (Changed ? W64T_STEP_CHANGED : 0) | (LevelChanged ? W64T_STEP_LEVEL : 0);
}

/* the highest severity among the controllers on one source (0 skin, 1 charge skin) */
static __inline int W64tMaxSeverity(int Source)
{
    int i, M = 0;

    for (i = 0; i < W64T_NCTLS; i++) {
        if (gW64tCtls[i].Source == Source && gW64tCtls[i].Severity > M) {
            M = gW64tCtls[i].Severity;
        }
    }
    return M;
}

/* fcc's state as the charger limit message: 0 none, W64T_CHARGE_OFF stopped, else mA */
#define W64T_CHARGE_OFF 0xffff
static __inline unsigned W64tChargeLimitMa(void)
{
    int S = gW64tState[W64T_CD_FCC];

    if (S <= 0) {
        return 0;
    }
    if (S >= W64T_FCC_OFF_STATE) {
        return W64T_CHARGE_OFF;
    }
    return (unsigned)(gW64tFccUa[S] / 1000);
}

#endif

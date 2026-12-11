/*
 * Woa64Jeita.h: the battery's charging limits by its own temperature and voltage, as Android sets them on the Pixel 8a
 * (akita), for Woa64Battery.
 *
 * Android's google_battery charges by a table from the device tree (read from this phone on 2026-12-10):
 *
 *   google,chg-temp-limits (0.1 C):  0, 100, 200, 420, 460, 480, 550   -> six zones; below 0 C and from 55 C no charging
 *   google,chg-cv-limits (uV):       4200000, 4250000, 4300000, 4350000, 4480000   -> five voltage tiers
 *   google,chg-cc-limits (percent of the capacity, i.e. C-rate x 100; zone rows, tier columns):
 *         0 -  10 C:  30  10  10   0   0
 *        10 -  20 C:  50  30  30  30  30
 *        20 -  42 C: 100  70  70  50  50
 *        42 -  46 C:  80  50  50  50  50
 *        46 -  48 C:  50  50  50  50   0
 *        48 -  55 C:  30  30   0   0   0
 *
 * A tier applies while the cell is under its voltage (charging up to it); 0 = no charging in that zone and tier. The
 * tier only goes up during a charge session (as google_battery steps through them), so the limit does not flap when
 * the voltage sags under a smaller current; it starts over when the cable goes.
 *
 * Zones change at once towards the stricter side and with a hysteresis towards the 20-42 C zone (1 C; 2 C to leave the
 * 55 C cut-off), so a temperature on a boundary does not flap either.
 *
 * No kernel or CRT dependency: included by Woa64Battery.c and by the PC test (re/thermal/pctest).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef WOA64_JEITA_H
#define WOA64_JEITA_H

#define JEITA_NZONES        6
#define JEITA_NTIERS        5
#define JEITA_COLD_OFF      (-1)    /* below 0 C */
#define JEITA_HOT_OFF       6       /* 55 C and up */
#define JEITA_BEST_ZONE     2       /* 20-42 C */
#define JEITA_HYST_DC       10
#define JEITA_HOT_HYST_DC   20
#define JEITA_CHARGER_MAX_MA 4000   /* CHGCC's top */

static const int gJeitaTempDc[JEITA_NZONES + 1] = { 0, 100, 200, 420, 460, 480, 550 };
static const int gJeitaCvMv[JEITA_NTIERS] = { 4200, 4250, 4300, 4350, 4480 };
static const unsigned char gJeitaCcPct[JEITA_NZONES][JEITA_NTIERS] = {
    { 30, 10, 10, 0, 0 },
    { 50, 30, 30, 30, 30 },
    { 100, 70, 70, 50, 50 },
    { 80, 50, 50, 50, 50 },
    { 50, 50, 50, 50, 0 },
    { 30, 30, 0, 0, 0 },
};

typedef struct {
    int Zone;                       /* JEITA_COLD_OFF, 0..5, JEITA_HOT_OFF */
    int Tier;                       /* 0..4; only up during a session */
    int Started;                    /* Zone/Tier valid */
} JEITA_STATE;

/* the zone a temperature is in, without hysteresis */
static __inline int JeitaZoneOf(int TempDc)
{
    int z;

    if (TempDc < gJeitaTempDc[0]) {
        return JEITA_COLD_OFF;
    }
    if (TempDc >= gJeitaTempDc[JEITA_NZONES]) {
        return JEITA_HOT_OFF;
    }
    for (z = JEITA_NZONES - 1; z > 0 && TempDc < gJeitaTempDc[z]; z--) {
    }
    return z;
}

static __inline int JeitaTierOf(int VbatMv)
{
    int t = 0;

    while (t < JEITA_NTIERS - 1 && VbatMv >= gJeitaCvMv[t]) {
        t++;
    }
    return t;
}

/* a new cable (or none): the tier starts over at the next look */
static __inline void JeitaSessionEnd(JEITA_STATE *S)
{
    S->Tier = 0;
}

/*
 * The charge current the battery may take now, in mA (0: no charging), from its temperature (0.1 C), voltage (mV) and
 * capacity (mAh); S keeps the zone and tier between looks.
 */
static __inline int JeitaLimitMa(JEITA_STATE *S, int TempDc, int VbatMv, int CapacityMah)
{
    int Want = JeitaZoneOf(TempDc), Tier = JeitaTierOf(VbatMv), Ma;

    if (!S->Started) {
        S->Zone = Want;
        S->Tier = Tier;
        S->Started = 1;
    } else if (Want != S->Zone) {
        int Relax = (S->Zone > JEITA_BEST_ZONE && Want < S->Zone && Want >= JEITA_BEST_ZONE) ||
                    (S->Zone < JEITA_BEST_ZONE && Want > S->Zone && Want <= JEITA_BEST_ZONE);

        if (!Relax) {
            S->Zone = Want;                     /* stricter (or across the best zone): at once */
        } else if (S->Zone > JEITA_BEST_ZONE) {
            int Z = JeitaZoneOf(TempDc + (S->Zone == JEITA_HOT_OFF ? JEITA_HOT_HYST_DC : JEITA_HYST_DC));

            S->Zone = Z < S->Zone ? Z : S->Zone;
        } else {
            int Z = JeitaZoneOf(TempDc - JEITA_HYST_DC);

            S->Zone = Z > S->Zone ? Z : S->Zone;
        }
    }
    S->Tier = Tier > S->Tier ? Tier : S->Tier;
    if (S->Zone == JEITA_COLD_OFF || S->Zone == JEITA_HOT_OFF || CapacityMah <= 0) {
        return 0;
    }
    Ma = (int)gJeitaCcPct[S->Zone][S->Tier] * CapacityMah / 100;
    return Ma > JEITA_CHARGER_MAX_MA ? JEITA_CHARGER_MAX_MA : Ma;
}

#endif

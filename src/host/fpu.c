/*
 * fpu.c - host side of the lifted x87 control-word writes.
 *
 * run_lift.py rewrites guest fldcw/finit/fldenv control-word stores to
 * recomp_fldcw().  The game's renderer/clipper flips the x87 RC field between
 * round-to-nearest, floor and ceil for pixel snapping; the lifted code runs
 * host double arithmetic, so the host fenv rounding mode must follow the
 * guest control word or spans come out a pixel off (full-width horizontal
 * seams in the 3D view).
 */
#include <fenv.h>
#include <stdint.h>

extern uint16_t g_fpu_cw;   /* defined by win32hle host_lite.c */

void recomp_fldcw(uint16_t cw) {
    g_fpu_cw = cw;
    switch ((cw >> 10) & 3) {
    case 0: fesetround(FE_TONEAREST); break;
    case 1: fesetround(FE_DOWNWARD); break;
    case 2: fesetround(FE_UPWARD); break;
    default: fesetround(FE_TOWARDZERO); break;
    }
}

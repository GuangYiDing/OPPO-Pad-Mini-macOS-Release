// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C geometry, 45-degree 3-pixel rounded-corner arc scanlines, multi-display shared-edge
// interval overlap, dwell + concentric arc-hysteresis state machine, and quiescent CoreDock
// reconnect helpers for opd-hotcorners.
// Zero macOS framework dependencies so Gate C compiles and tests production logic directly.
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    kOpdCornerTL = 0,
    kOpdCornerTR = 1,
    kOpdCornerBL = 2,
    kOpdCornerBR = 3,
    kOpdCornerCount = 4,
};

enum {
    OPD_HOTCORNER_PANEL_VENDOR  = 0x0610u,
    OPD_HOTCORNER_PANEL_PRODUCT = 0x2515u,
};

// Same background event mask Dock.app passes to CGSSetBackgroundEventMaskAndShape:
// kCGEventMouseEntered (1<<8) | kCGEventMouseExited (1<<9) | kCGEventLeftMouseDown (1<<1) -> 0x302
enum {
    kOpdHotCornerBgEventMask = 0x302u,
};

// kCGEventFlagMaskShift | kCGEventFlagMaskControl | kCGEventFlagMaskAlternate | kCGEventFlagMaskCommand
static const uint64_t kOpdHotCornerModifierMask = 0x1E0000ULL;

#define OPD_HOTCORNER_MAX_RADIUS              (250.0)
#define OPD_HOTCORNER_DEFAULT_SCALE           (2.0)
#define OPD_HOTCORNER_TRIGGER_THICKNESS_PX    (3.0)
#define OPD_HOTCORNER_HYSTERESIS_THICKNESS_PX (9.0)
#define OPD_HOTCORNER_COOLDOWN_NS             (300000000ULL)

// Empirical SkyLight continuous rounded-corner cursor barrier `(sqrt(dx) + sqrt(dy))^2 = 1.1585 * R`
// measured across live clamped cursor coordinates on OPD2515 (R = 58.72 pt -> apex at (17.0, 17.0) pt).
#define OPD_HOTCORNER_BEZIER_L_FACTOR         (1.1585)

// Exact 45-degree arc centered on the 45-degree corner diagonal: [22.5 deg, 67.5 deg]
// tan(22.5 deg) = sqrt(2) - 1, tan(67.5 deg) = sqrt(2) + 1.
#define OPD_HOTCORNER_ARC_TAN_MIN             (0.41421356237309505)
#define OPD_HOTCORNER_ARC_TAN_MAX             (2.41421356237309505)

// Concentric hysteresis arc angular bounds: [19.0 deg, 71.0 deg] for micro-rebound tolerance.
#define OPD_HOTCORNER_HYST_TAN_MIN            (0.34432761328966527)
#define OPD_HOTCORNER_HYST_TAN_MAX            (2.90421087767582260)

typedef struct {
    double x;
    double y;
    double w;
    double h;
} OpdCornerRect;

typedef struct {
    double x;
    double y;
} OpdCornerPoint;

typedef struct {
    uint32_t displayID;
    uint32_t vendorID;
    uint32_t productID;
    bool isBuiltin;
} OpdHotCornerDisplayDesc;

typedef struct {
    int dwellCorner;
    int lockedCorner;
    uint64_t lastTriggerNs[kOpdCornerCount];
    int32_t boundDockPid;
    bool coreDockEverConnected;
    bool pendingCoreDockRespawn;
} OpdHotCornerState;

static inline OpdCornerRect opdCornerRectMake(double x, double y, double w, double h) {
    OpdCornerRect r = {x, y, w, h};
    return r;
}

static inline OpdCornerPoint opdCornerPointMake(double x, double y) {
    OpdCornerPoint p = {x, y};
    return p;
}

static inline bool opdCornerRectIsValid(OpdCornerRect r) {
    return isfinite(r.x) && isfinite(r.y) && isfinite(r.w) && isfinite(r.h) &&
           r.w > 0.0 && r.h > 0.0 && r.w <= 1.0e6 && r.h <= 1.0e6 &&
           fabs(r.x) <= 1.0e6 && fabs(r.y) <= 1.0e6;
}

static inline bool opdCornerRectIntersects(OpdCornerRect a, OpdCornerRect b) {
    if (!opdCornerRectIsValid(a) || !opdCornerRectIsValid(b)) return false;
    return a.x < (b.x + b.w) && (a.x + a.w) > b.x &&
           a.y < (b.y + b.h) && (a.y + a.h) > b.y;
}

static inline bool opdHotCornerContainsPoint(OpdCornerRect r, OpdCornerPoint p) {
    if (!opdCornerRectIsValid(r) || !isfinite(p.x) || !isfinite(p.y)) return false;
    return p.x >= r.x && p.x < (r.x + r.w) && p.y >= r.y && p.y < (r.y + r.h);
}

static inline double opdHotCornerSanitizeRadius(double r) {
    if (!isfinite(r) || r <= 0.0) return 0.0;
    return (r > OPD_HOTCORNER_MAX_RADIUS) ? OPD_HOTCORNER_MAX_RADIUS : r;
}

static inline double opdHotCornerSanitizeScale(double scale) {
    if (!isfinite(scale) || scale < 1.0) return OPD_HOTCORNER_DEFAULT_SCALE;
    return (scale > 4.0) ? 4.0 : scale;
}

static inline uint32_t opdHotCornerSelectTargetDisplay(
    const OpdHotCornerDisplayDesc *displays,
    uint32_t count,
    bool *outIsOpdPanel
) {
    if (outIsOpdPanel) *outIsOpdPanel = false;
    if (!displays || count == 0u) return 0u;
    uint32_t bestID = 0u;
    int bestScore = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (displays[i].displayID == 0u) continue;
        int score = displays[i].isBuiltin ? 1 : 0;
        if (displays[i].vendorID == OPD_HOTCORNER_PANEL_VENDOR &&
            displays[i].productID == OPD_HOTCORNER_PANEL_PRODUCT) {
            score += 2;
        }
        if (score > bestScore) {
            bestScore = score;
            bestID = displays[i].displayID;
        }
    }
    if (bestID != 0u && outIsOpdPanel) {
        *outIsOpdPanel = true;
    }
    return bestID;
}

static inline void opdHotCornerNormalizeRadii(double r[4]) {
    if (!r) return;
    for (int i = 0; i < 4; ++i) {
        r[i] = opdHotCornerSanitizeRadius(r[i]);
    }
    double maxR = fmax(fmax(r[0], r[1]), fmax(r[2], r[3]));
    double minR = fmin(fmin(r[0], r[1]), fmin(r[2], r[3]));
    if (minR > 5.0 && fabs(maxR - minR) < 1.0) {
        for (int i = 0; i < 4; ++i) r[i] = maxR;
    }
}

static inline void opdHotCornerEffectiveRadii(
    bool isOpdPanel,
    bool querySucceeded,
    const double queried[4],
    double defaultBuiltinRadius,
    double outRadii[4]
) {
    if (!outRadii) return;
    if (querySucceeded && queried) {
        for (int i = 0; i < 4; ++i) outRadii[i] = queried[i];
        opdHotCornerNormalizeRadii(outRadii);
        const double maxQ = fmax(fmax(outRadii[0], outRadii[1]), fmax(outRadii[2], outRadii[3]));
        if (maxQ > 5.0 || !isOpdPanel) {
            return;
        }
    }
    const double fallback = isOpdPanel ? opdHotCornerSanitizeRadius(defaultBuiltinRadius) : 0.0;
    for (int i = 0; i < 4; ++i) outRadii[i] = fallback;
}

// Bounding envelope of the 45-degree corner arc used for multi-display shared-edge detection.
static inline OpdCornerRect opdHotCornerHysteresisBox(int corner, OpdCornerRect bounds, double rawRadius) {
    const double radius = opdHotCornerSanitizeRadius(rawRadius);
    if (corner < 0 || corner >= 4 || radius <= 5.0 || !opdCornerRectIsValid(bounds)) {
        return opdCornerRectMake(0.0, 0.0, 0.0, 0.0);
    }
    double box = fmax(24.0, ceil(0.72 * radius));
    double bw = fmin(box, bounds.w * 0.5);
    double bh = fmin(box, bounds.h * 0.5);
    double bx = (corner == kOpdCornerTL || corner == kOpdCornerBL) ? bounds.x : (bounds.x + bounds.w - bw);
    double by = (corner == kOpdCornerTL || corner == kOpdCornerTR) ? bounds.y : (bounds.y + bounds.h - bh);
    return opdCornerRectMake(bx, by, bw, bh);
}

static inline bool opdHotCornerIsSharedEdgeCorner(
    int corner,
    OpdCornerRect targetBounds,
    double rawRadius,
    const OpdCornerRect *otherDisplays,
    uint32_t otherCount
) {
    if (corner < 0 || corner >= 4 || !opdCornerRectIsValid(targetBounds)) return false;
    if (!otherDisplays || otherCount == 0) return false;

    const double effR = (opdHotCornerSanitizeRadius(rawRadius) > 5.0)
                            ? opdHotCornerSanitizeRadius(rawRadius)
                            : 58.72;
    const OpdCornerRect hbox = opdHotCornerHysteresisBox(corner, targetBounds, effR);
    if (!opdCornerRectIsValid(hbox)) return false;

    const bool isLeft = (corner == kOpdCornerTL || corner == kOpdCornerBL);
    const bool isTop = (corner == kOpdCornerTL || corner == kOpdCornerTR);
    const double stripH_X = isLeft ? (targetBounds.x - 4.0) : (targetBounds.x + targetBounds.w);
    const double stripV_Y = isTop ? (targetBounds.y - 4.0) : (targetBounds.y + targetBounds.h);

    const OpdCornerRect outerHorizEdge = opdCornerRectMake(stripH_X, hbox.y, 4.0, hbox.h);
    const OpdCornerRect outerVertEdge = opdCornerRectMake(hbox.x, stripV_Y, hbox.w, 4.0);
    const OpdCornerRect outerDiag = opdCornerRectMake(stripH_X, stripV_Y, 4.0, 4.0);

    for (uint32_t i = 0; i < otherCount; ++i) {
        if (!opdCornerRectIsValid(otherDisplays[i])) continue;
        if (opdCornerRectIntersects(otherDisplays[i], outerHorizEdge) ||
            opdCornerRectIntersects(otherDisplays[i], outerVertEdge) ||
            opdCornerRectIntersects(otherDisplays[i], outerDiag)) {
            return true;
        }
    }
    return false;
}

// 100% x<->y symmetric 1x1-pt cell predicate for the rounded-corner arc ribbon:
// - `expanded == false`: exact 45-degree arc [22.5 deg, 67.5 deg] with 3.0 physical pixel normal thickness.
// - `expanded == true`:  concentric hysteresis arc [19.0 deg, 71.0 deg] with 9.0 physical pixel normal thickness.
static inline bool opdHotCornerCellInArc(
    int dx,
    int dy,
    double radius,
    double backingScale,
    bool expanded
) {
    if (dx < 0 || dy < 0 || radius <= 5.0) return false;
    const double cx = (double)dx + 0.5;
    const double cy = (double)dy + 0.5;
    if (cx >= radius || cy >= radius) return false;

    const double rx = radius - cx;
    const double ry = radius - cy;
    const double tanLo = expanded ? OPD_HOTCORNER_HYST_TAN_MIN : OPD_HOTCORNER_ARC_TAN_MIN;
    const double tanHi = expanded ? OPD_HOTCORNER_HYST_TAN_MAX : OPD_HOTCORNER_ARC_TAN_MAX;
    if (ry < tanLo * rx || ry > tanHi * rx) return false;

    const double sqrtL = sqrt(OPD_HOTCORNER_BEZIER_L_FACTOR * radius);
    const double gx = 0.5 / sqrt(cx);
    const double gy = 0.5 / sqrt(cy);
    const double gnorm = hypot(gx, gy);
    if (gnorm <= 0.0) return false;

    const double dNorm = (sqrt(cx) + sqrt(cy) - sqrtL) / gnorm;
    const double pxThickness = expanded ? OPD_HOTCORNER_HYSTERESIS_THICKNESS_PX
                                        : OPD_HOTCORNER_TRIGGER_THICKNESS_PX;
    const double tPt = pxThickness / opdHotCornerSanitizeScale(backingScale);
    return dNorm >= -1.5 && dNorm <= tPt;
}

static inline int opdHotCornerMaxScanCoord(OpdCornerRect bounds, double radius) {
    double capD = ceil(radius);
    capD = fmin(capD, floor(bounds.w * 0.5));
    capD = fmin(capD, floor(bounds.h * 0.5));
    if (!isfinite(capD) || capD < 1.0) return 0;
    return (int)capD;
}

static inline uint32_t opdHotCornerAppendRectsEx(
    int corner,
    bool expanded,
    OpdCornerRect bounds,
    double rawRadius,
    double backingScale,
    OpdCornerRect *outRects,
    uint32_t maxRects
) {
    const double radius = opdHotCornerSanitizeRadius(rawRadius);
    if (corner < 0 || corner >= 4 || !outRects || maxRects == 0) return 0;
    if (radius <= 5.0 || !opdCornerRectIsValid(bounds)) return 0;

    const int maxCoord = opdHotCornerMaxScanCoord(bounds, radius);
    if (maxCoord <= 0) return 0;

    uint32_t count = 0;
    for (int dy = 0; dy < maxCoord && count < maxRects; ++dy) {
        int xStart = -1;
        int xEnd = -1;
        for (int dx = 0; dx < maxCoord; ++dx) {
            if (opdHotCornerCellInArc(dx, dy, radius, backingScale, expanded)) {
                if (xStart < 0) xStart = dx;
                xEnd = dx + 1;
            }
        }
        if (xStart < 0 || xEnd <= xStart) continue;

        const double spanW = (double)(xEnd - xStart);
        const double rx = (corner == kOpdCornerTL || corner == kOpdCornerBL)
                              ? (bounds.x + (double)xStart)
                              : (bounds.x + bounds.w - (double)xEnd);
        const double ry = (corner == kOpdCornerTL || corner == kOpdCornerTR)
                              ? (bounds.y + (double)dy)
                              : (bounds.y + bounds.h - (double)dy - 1.0);
        outRects[count++] = opdCornerRectMake(rx, ry, spanW, 1.0);
    }
    return count;
}

static inline uint32_t opdHotCornerAppendRects(
    int corner,
    bool expanded,
    OpdCornerRect bounds,
    double rawRadius,
    OpdCornerRect hysteresisBox,
    OpdCornerRect *outRects,
    uint32_t maxRects
) {
    (void)hysteresisBox;
    return opdHotCornerAppendRectsEx(corner, expanded, bounds, rawRadius,
                                     OPD_HOTCORNER_DEFAULT_SCALE, outRects, maxRects);
}

static inline bool opdHotCornerArcContainsInternal(
    int corner,
    OpdCornerRect bounds,
    double rawRadius,
    double backingScale,
    bool expanded,
    OpdCornerPoint pt
) {
    const double radius = opdHotCornerSanitizeRadius(rawRadius);
    if (corner < 0 || corner >= 4 || radius <= 5.0 || !opdCornerRectIsValid(bounds)) return false;
    if (!opdHotCornerContainsPoint(bounds, pt)) return false;

    const int maxCoord = opdHotCornerMaxScanCoord(bounds, radius);
    if (maxCoord <= 0) return false;

    double dxFloor = 0.0;
    if (corner == kOpdCornerTL || corner == kOpdCornerBL) {
        dxFloor = floor(pt.x - bounds.x);
    } else {
        const double distRight = (bounds.x + bounds.w) - pt.x;
        if (distRight <= 0.0) return false;
        dxFloor = ceil(distRight) - 1.0;
    }

    double dyFloor = 0.0;
    if (corner == kOpdCornerTL || corner == kOpdCornerTR) {
        dyFloor = floor(pt.y - bounds.y);
    } else {
        const double distBottom = (bounds.y + bounds.h) - pt.y;
        if (distBottom <= 0.0) return false;
        dyFloor = ceil(distBottom) - 1.0;
    }

    if (dxFloor < 0.0 || dxFloor >= (double)maxCoord ||
        dyFloor < 0.0 || dyFloor >= (double)maxCoord) {
        return false;
    }
    return opdHotCornerCellInArc((int)dxFloor, (int)dyFloor, radius, backingScale, expanded);
}

static inline bool opdHotCornerTightArcContainsEx(
    int corner,
    OpdCornerRect bounds,
    double rawRadius,
    double backingScale,
    OpdCornerPoint pt
) {
    return opdHotCornerArcContainsInternal(corner, bounds, rawRadius, backingScale, false, pt);
}

static inline bool opdHotCornerTightArcContains(
    int corner,
    OpdCornerRect bounds,
    double rawRadius,
    OpdCornerPoint pt
) {
    return opdHotCornerTightArcContainsEx(corner, bounds, rawRadius, OPD_HOTCORNER_DEFAULT_SCALE, pt);
}

static inline bool opdHotCornerHysteresisArcContainsEx(
    int corner,
    OpdCornerRect bounds,
    double rawRadius,
    double backingScale,
    OpdCornerPoint pt
) {
    return opdHotCornerArcContainsInternal(corner, bounds, rawRadius, backingScale, true, pt);
}

static inline int opdHotCornerClassifyEx(
    OpdCornerPoint entryPt,
    OpdCornerRect bounds,
    const double radii[4],
    double backingScale
) {
    if (!radii) return -1;
    for (int c = 0; c < 4; ++c) {
        if (opdHotCornerTightArcContainsEx(c, bounds, radii[c], backingScale, entryPt)) {
            return c;
        }
    }
    return -1;
}

static inline double opdHotCornerSanitizeDelay(double rawDelay) {
    return (isfinite(rawDelay) && rawDelay > 0.0 && rawDelay < 10.0) ? rawDelay : 0.0;
}

static inline double opdHotCornerComputeDwell(uint32_t action, double customDelay) {
    double dwell = fmax(0.025, opdHotCornerSanitizeDelay(customDelay));
    if (action == 5u || action == 10u) {
        dwell = fmax(dwell, 0.50);
    } else if (action == 13u) {
        dwell = fmax(dwell, 0.25);
    }
    return dwell;
}

static inline bool opdHotCornerModifiersMatch(uint64_t eventFlags, uint32_t requiredMods) {
    return (eventFlags & kOpdHotCornerModifierMask) == ((uint64_t)requiredMods & kOpdHotCornerModifierMask);
}

static inline void opdHotCornerStateInit(OpdHotCornerState *st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->dwellCorner = -1;
    st->lockedCorner = -1;
}

static inline void opdHotCornerResetActive(OpdHotCornerState *st) {
    if (!st) return;
    st->dwellCorner = -1;
    st->lockedCorner = -1;
}

static inline void opdHotCornerOnCoreDockResult(
    OpdHotCornerState *st,
    int32_t currentDockPid,
    int32_t status
) {
    if (!st) return;
    if (status == 0) {
        st->coreDockEverConnected = true;
        if (st->boundDockPid == 0 && currentDockPid > 0) {
            st->boundDockPid = currentDockPid;
        }
        if (st->boundDockPid > 0 && currentDockPid > 0 && currentDockPid != st->boundDockPid) {
            st->pendingCoreDockRespawn = true;
        } else {
            st->pendingCoreDockRespawn = false;
        }
        return;
    }
    if (st->coreDockEverConnected && currentDockPid > 0) {
        st->pendingCoreDockRespawn = true;
    }
}

static inline bool opdHotCornerCanRespawnQuiescent(
    const OpdHotCornerState *st,
    bool dwellTimerActive,
    bool disableSaverAssertionHeld
) {
    if (!st || !st->pendingCoreDockRespawn) return false;
    if (dwellTimerActive || disableSaverAssertionHeld ||
        st->dwellCorner != -1 || st->lockedCorner != -1) {
        return false;
    }
    return true;
}

static inline bool opdHotCornerReconcileStaleActiveEx(
    OpdHotCornerState *st,
    OpdCornerPoint livePt,
    OpdCornerRect bounds,
    const double radii[4],
    double backingScale,
    bool *outClearedDwell,
    bool *outClearedLock
) {
    if (outClearedDwell) *outClearedDwell = false;
    if (outClearedLock) *outClearedLock = false;
    if (!st || !radii) return false;

    bool changed = false;
    if (st->dwellCorner >= 0 && st->dwellCorner < 4) {
        if (!opdHotCornerHysteresisArcContainsEx(st->dwellCorner, bounds, radii[st->dwellCorner],
                                                 backingScale, livePt)) {
            st->dwellCorner = -1;
            if (outClearedDwell) *outClearedDwell = true;
            changed = true;
        }
    }
    if (st->lockedCorner >= 0 && st->lockedCorner < 4) {
        if (!opdHotCornerHysteresisArcContainsEx(st->lockedCorner, bounds, radii[st->lockedCorner],
                                                 backingScale, livePt)) {
            st->lockedCorner = -1;
            if (outClearedLock) *outClearedLock = true;
            changed = true;
        }
    }
    return changed;
}

static inline bool opdHotCornerCanEnterEx(
    OpdHotCornerState *st,
    int corner,
    OpdCornerPoint livePt,
    OpdCornerRect bounds,
    const double radii[4],
    double backingScale,
    bool *outClearedStaleActive
) {
    bool clearedDwell = false;
    bool clearedLock = false;
    const bool cleared = opdHotCornerReconcileStaleActiveEx(st, livePt, bounds, radii, backingScale,
                                                            &clearedDwell, &clearedLock);
    if (outClearedStaleActive) *outClearedStaleActive = cleared;
    if (!st || !radii || corner < 0 || corner >= 4) return false;

    if (corner == st->lockedCorner || corner == st->dwellCorner) return false;
    return opdHotCornerHysteresisArcContainsEx(corner, bounds, radii[corner], backingScale, livePt);
}

static inline void opdHotCornerBeginDwell(OpdHotCornerState *st, int corner) {
    if (!st || corner < 0 || corner >= 4) return;
    st->dwellCorner = corner;
}

static inline void opdHotCornerCancelDwell(OpdHotCornerState *st) {
    if (!st) return;
    st->dwellCorner = -1;
}

static inline bool opdHotCornerTryCommitTriggerEx(
    OpdHotCornerState *st,
    int corner,
    OpdCornerPoint nowPt,
    OpdCornerRect bounds,
    const double radii[4],
    double backingScale,
    uint64_t nowNs
) {
    if (!st || !radii || corner < 0 || corner >= 4) return false;
    st->dwellCorner = -1;
    if (corner == st->lockedCorner) return false;
    if (!opdHotCornerHysteresisArcContainsEx(corner, bounds, radii[corner], backingScale, nowPt)) {
        return false;
    }
    const uint64_t prev = st->lastTriggerNs[corner];
    if (prev != 0 && nowNs >= prev && (nowNs - prev) < OPD_HOTCORNER_COOLDOWN_NS) {
        return false;
    }
    st->lastTriggerNs[corner] = (nowNs == 0) ? 1ULL : nowNs;
    st->lockedCorner = corner;
    return true;
}

static inline bool opdHotCornerOnExitArcEx(
    OpdHotCornerState *st,
    OpdCornerPoint exitPt,
    bool hasLivePt,
    OpdCornerPoint livePt,
    OpdCornerRect bounds,
    const double radii[4],
    double backingScale,
    bool *outCancelledDwell,
    bool *outUnlockedCorner
) {
    if (outCancelledDwell) *outCancelledDwell = false;
    if (outUnlockedCorner) *outUnlockedCorner = false;
    if (!st || !radii) return false;

    bool restoreTight = false;

    if (st->dwellCorner >= 0 && st->dwellCorner < 4) {
        const int c = st->dwellCorner;
        const bool stillInside =
            opdHotCornerHysteresisArcContainsEx(c, bounds, radii[c], backingScale, exitPt) &&
            (!hasLivePt || opdHotCornerHysteresisArcContainsEx(c, bounds, radii[c], backingScale, livePt));
        if (!stillInside) {
            st->dwellCorner = -1;
            if (outCancelledDwell) *outCancelledDwell = true;
            if (st->lockedCorner < 0) restoreTight = true;
        }
    }

    if (st->lockedCorner >= 0 && st->lockedCorner < 4) {
        const int c = st->lockedCorner;
        const bool stillInside =
            opdHotCornerHysteresisArcContainsEx(c, bounds, radii[c], backingScale, exitPt) &&
            (!hasLivePt || opdHotCornerHysteresisArcContainsEx(c, bounds, radii[c], backingScale, livePt));
        if (!stillInside) {
            st->lockedCorner = -1;
            if (outUnlockedCorner) *outUnlockedCorner = true;
            if (st->dwellCorner < 0) restoreTight = true;
        }
    }

    return restoreTight;
}

#ifdef __cplusplus
}
#endif

// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Gate C host unit test (ASan+UBSan) for tools/tablet/opd-hotcorners/opd-hotcorners-core.h.

#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstdio>

#include "../tools/tablet/opd-hotcorners/opd-hotcorners-core.h"

namespace {

static bool rectListContains(const OpdCornerRect *rects, uint32_t count, OpdCornerPoint pt) {
    for (uint32_t i = 0; i < count; ++i) {
        if (opdHotCornerContainsPoint(rects[i], pt)) return true;
    }
    return false;
}

static void test45Degree3PixelArcSymmetryAndLiveCursorVectors() {
    const OpdCornerRect bounds = opdCornerRectMake(0.0, 0.0, 1260.0, 840.0);
    const double R = 58.72;
    const double scale = 2.0; // 2x HiDPI: 3 physical pixels = 1.50 pt perpendicular thickness
    const double radii[4] = {R, R, R, R};

    const OpdCornerRect stockDockTL = opdCornerRectMake(0.0, 0.0, 3.0, 3.0);
    assert(!opdHotCornerContainsPoint(stockDockTL, opdCornerPointMake(17.0, 17.0)));

    // 1. Exact x <-> y symmetry across the 45-degree corner arc:
    for (int dx = 0; dx < 60; ++dx) {
        for (int dy = 0; dy < 60; ++dy) {
            assert(opdHotCornerCellInArc(dx, dy, R, scale, false) ==
                   opdHotCornerCellInArc(dy, dx, R, scale, false));
            assert(opdHotCornerCellInArc(dx, dy, R, scale, true) ==
                   opdHotCornerCellInArc(dy, dx, R, scale, true));
            if (opdHotCornerCellInArc(dx, dy, R, scale, false)) {
                assert(opdHotCornerCellInArc(dx, dy, R, scale, true));
            }
        }
    }

    OpdCornerRect rects[1024];
    uint32_t total = 0;
    for (int c = 0; c < 4; ++c) {
        const uint32_t added = opdHotCornerAppendRectsEx(c, false, bounds, R, scale,
                                                         rects + total, 1024 - total);
        assert(added == 34u); // dy = 4..37 (100% x<->y symmetric 45-deg arc [22.5..67.5 deg])
        total += added;
    }
    assert(total == 136u);

    // 2. Real live SkyLight-clamped cursor vectors captured on OPD2515 (all 4 corners):
    const OpdCornerPoint tlApex = opdCornerPointMake(17.0, 17.0);
    const OpdCornerPoint trApex = opdCornerPointMake(1243.0, 17.0);
    const OpdCornerPoint blApex = opdCornerPointMake(17.0, 823.0);
    const OpdCornerPoint brApex = opdCornerPointMake(1243.0, 823.0);
    const OpdCornerPoint blWing = opdCornerPointMake(10.9, 815.6);
    const OpdCornerPoint trWing = opdCornerPointMake(1234.0, 9.9);
    const OpdCornerPoint brWing = opdCornerPointMake(1249.9, 814.3);

    assert(rectListContains(rects, total, tlApex) && opdHotCornerClassifyEx(tlApex, bounds, radii, scale) == kOpdCornerTL);
    assert(rectListContains(rects, total, trApex) && opdHotCornerClassifyEx(trApex, bounds, radii, scale) == kOpdCornerTR);
    assert(rectListContains(rects, total, blApex) && opdHotCornerClassifyEx(blApex, bounds, radii, scale) == kOpdCornerBL);
    assert(rectListContains(rects, total, brApex) && opdHotCornerClassifyEx(brApex, bounds, radii, scale) == kOpdCornerBR);
    assert(rectListContains(rects, total, blWing) && opdHotCornerClassifyEx(blWing, bounds, radii, scale) == kOpdCornerBL);
    assert(rectListContains(rects, total, trWing) && opdHotCornerClassifyEx(trWing, bounds, radii, scale) == kOpdCornerTR);
    assert(rectListContains(rects, total, brWing) && opdHotCornerClassifyEx(brWing, bounds, radii, scale) == kOpdCornerBR);

    // 3. Points outside the 3-pixel ribbon or outside the 45-degree [22.5, 67.5] angular span MUST NOT trigger:
    // - 4 pt inward from (17, 17) -> (20.5, 20.5): outside 3px trigger AND outside 9px hysteresis!
    assert(!opdHotCornerTightArcContainsEx(kOpdCornerTL, bounds, R, scale, opdCornerPointMake(20.5, 20.5)));
    assert(!opdHotCornerTightArcContainsEx(kOpdCornerTR, bounds, R, scale, opdCornerPointMake(1239.5, 20.5)));
    // - Top menu bar row y = 1.5 (> 67.5 deg) and left edge y = 45.0 (< 22.5 deg): excluded!
    assert(!opdHotCornerTightArcContainsEx(kOpdCornerTL, bounds, R, scale, opdCornerPointMake(50.0, 1.5)));
    assert(!opdHotCornerTightArcContainsEx(kOpdCornerTL, bounds, R, scale, opdCornerPointMake(2.0, 45.0)));
}

static void testPanelSelectionFallbackAndOffsetMultiMonitorSharedEdges() {
    const OpdHotCornerDisplayDesc extOnly = {10u, 0x10ac, 0x4000, false};
    bool isPanel = true;
    assert(opdHotCornerSelectTargetDisplay(&extOnly, 1u, &isPanel) == 0u && !isPanel);

    const OpdHotCornerDisplayDesc virtualAndExt[2] = {
        {10u, 0x10ac, 0x4000, false},
        {4u, OPD_HOTCORNER_PANEL_VENDOR, OPD_HOTCORNER_PANEL_PRODUCT, false},
    };
    assert(opdHotCornerSelectTargetDisplay(virtualAndExt, 2u, &isPanel) == 4u && isPanel);

    double radii[4] = {99.0, 99.0, 99.0, 99.0};
    opdHotCornerEffectiveRadii(/*isOpdPanel=*/false, /*querySucceeded=*/false, nullptr, 58.72, radii);
    for (int i = 0; i < 4; ++i) assert(radii[i] == 0.0);

    const double zeroQueried[4] = {0.0, 0.0, 0.0, 0.0};
    opdHotCornerEffectiveRadii(/*isOpdPanel=*/true, /*querySucceeded=*/true, zeroQueried, 58.72, radii);
    for (int i = 0; i < 4; ++i) assert(std::fabs(radii[i] - 58.72) < 1e-9);

    const OpdCornerRect builtin = opdCornerRectMake(0.0, 0.0, 1260.0, 840.0);
    const OpdCornerRect offsetRightExt = opdCornerRectMake(1260.0, 10.0, 1920.0, 1080.0);
    assert(!opdHotCornerIsSharedEdgeCorner(kOpdCornerTL, builtin, 58.72, &offsetRightExt, 1));
    assert(!opdHotCornerIsSharedEdgeCorner(kOpdCornerBL, builtin, 58.72, &offsetRightExt, 1));
    assert(opdHotCornerIsSharedEdgeCorner(kOpdCornerTR, builtin, 58.72, &offsetRightExt, 1));
    assert(opdHotCornerIsSharedEdgeCorner(kOpdCornerBR, builtin, 58.72, &offsetRightExt, 1));
}

static void testConcentricArcHysteresisQuickUnlockAndCoreDockLifecycle() {
    const OpdCornerRect bounds = opdCornerRectMake(0.0, 0.0, 1260.0, 840.0);
    const double radii[4] = {58.72, 58.72, 58.72, 58.72};
    const double scale = 2.0;

    OpdHotCornerState st{};
    opdHotCornerStateInit(&st);

    const OpdCornerPoint trArc = opdCornerPointMake(1243.0, 17.0);          // inside 3px tight trigger arc
    const OpdCornerPoint trMicroRebound = opdCornerPointMake(1240.2, 18.8); // outside 3px tight arc, inside 9px hysteresis arc
    const OpdCornerPoint trNearPullback = opdCornerPointMake(1235.0, 24.0); // only ~8 pt off arc (inside old 43x43 box!), MUST unlock now!
    const OpdCornerPoint blArc = opdCornerPointMake(17.0, 823.0);

    assert(opdHotCornerClassifyEx(trMicroRebound, bounds, radii, scale) == -1);
    assert(opdHotCornerHysteresisArcContainsEx(kOpdCornerTR, bounds, 58.72, scale, trMicroRebound));
    assert(!opdHotCornerHysteresisArcContainsEx(kOpdCornerTR, bounds, 58.72, scale, trNearPullback));

    // 1. Dwell micro-rebound survival inside the 9px concentric hysteresis arc:
    bool clearedStale = false;
    assert(opdHotCornerCanEnterEx(&st, kOpdCornerTR, trArc, bounds, radii, scale, &clearedStale));
    opdHotCornerBeginDwell(&st, kOpdCornerTR);
    bool cancelledDwell = false, unlockedCorner = false;
    assert(!opdHotCornerOnExitArcEx(&st, trMicroRebound, true, trMicroRebound, bounds, radii, scale,
                                    &cancelledDwell, &unlockedCorner));
    assert(!cancelledDwell && st.dwellCorner == kOpdCornerTR);
    assert(opdHotCornerTryCommitTriggerEx(&st, kOpdCornerTR, trMicroRebound, bounds, radii, scale, 1025000000ULL));
    assert(st.dwellCorner == -1 && st.lockedCorner == kOpdCornerTR);

    // 2. Parked-cursor invariance:
    assert(!opdHotCornerCanEnterEx(&st, kOpdCornerTR, trArc, bounds, radii, scale, &clearedStale));
    assert(!clearedStale && st.lockedCorner == kOpdCornerTR);

    // 3. Immediate unlock on small ~8 pt pullback (no longer trapped inside a 43x43 pt box!):
    assert(opdHotCornerOnExitArcEx(&st, trNearPullback, true, trNearPullback, bounds, radii, scale,
                                   &cancelledDwell, &unlockedCorner));
    assert(unlockedCorner && st.lockedCorner == -1);
    assert(opdHotCornerCanEnterEx(&st, kOpdCornerTR, trArc, bounds, radii, scale, &clearedStale));

    // 4. Cross-corner stale reconciliation:
    opdHotCornerBeginDwell(&st, kOpdCornerBL);
    bool clearedDwell = false, clearedLock = false;
    assert(opdHotCornerReconcileStaleActiveEx(&st, trNearPullback, bounds, radii, scale,
                                              &clearedDwell, &clearedLock));
    assert(clearedDwell && !clearedLock && st.dwellCorner == -1);
    assert(opdHotCornerTryCommitTriggerEx(&st, kOpdCornerTR, trArc, bounds, radii, scale, 2000000000ULL));
    assert(opdHotCornerCanEnterEx(&st, kOpdCornerBL, blArc, bounds, radii, scale, &clearedStale));
    assert(clearedStale && st.lockedCorner == -1);

    // 5. CoreDock cold-start vs post-connect respawn lifecycle:
    opdHotCornerOnCoreDockResult(&st, 500, -4959);
    assert(!st.coreDockEverConnected && !st.pendingCoreDockRespawn);
    opdHotCornerOnCoreDockResult(&st, 500, 0);
    assert(st.coreDockEverConnected && st.boundDockPid == 500);
    opdHotCornerOnCoreDockResult(&st, 612, -4959);
    assert(st.pendingCoreDockRespawn);
    assert(opdHotCornerCanRespawnQuiescent(&st, false, false));
}

static void testNonFiniteAndHugeRadiusUbsanSafety() {
    OpdCornerRect rects[1024];
    const OpdCornerRect nanBounds = opdCornerRectMake(NAN, 0.0, NAN, INFINITY);
    assert(opdHotCornerAppendRectsEx(kOpdCornerTL, false, nanBounds, 58.72, 2.0, rects, 1024) == 0u);
    assert(!opdHotCornerTightArcContainsEx(kOpdCornerTL, nanBounds, 58.72, 2.0, opdCornerPointMake(17.0, 17.0)));

    const OpdCornerRect largeDisplay = opdCornerRectMake(0.0, 0.0, 6016.0, 3384.0);
    uint32_t totalHuge = 0;
    for (int c = 0; c < 4; ++c) {
        const uint32_t n = opdHotCornerAppendRectsEx(c, false, largeDisplay, 1.0e12, 2.0,
                                                     rects + totalHuge, 1024 - totalHuge);
        assert(n > 0u && n <= 200u);
        totalHuge += n;
    }
    assert(totalHuge < 1024u);
}

} // namespace

int main() {
    test45Degree3PixelArcSymmetryAndLiveCursorVectors();
    testPanelSelectionFallbackAndOffsetMultiMonitorSharedEdges();
    testConcentricArcHysteresisQuickUnlockAndCoreDockLifecycle();
    testNonFiniteAndHugeRadiusUbsanSafety();
    std::printf("PASS: hotcorners_host_test (45-deg 3px rounded-corner arc, concentric hysteresis, and CoreDock tests green)\n");
    return 0;
}

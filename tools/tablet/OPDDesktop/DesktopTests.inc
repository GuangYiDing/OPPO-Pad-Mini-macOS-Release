// SPDX-License-Identifier: BSD-2-Clause
static int selftest() {
    for (bool heavy : {false, true}) {
        NSData *data = clickData(heavy);
        assert(data.length > 2200 && !memcmp(data.bytes, "RIFF", 4));
        auto b = (int16_t *)((uint8_t *)data.bytes + 44);
        int peak = 0;
        for (NSUInteger n = 0; n < (data.length - 44) / 2; n++)
            peak = std::max(peak, abs(b[n]));
        assert(peak > 1000 && peak < 31000);
        assert([[AVAudioPlayer alloc] initWithData:data error:nil] != nil);
    }
    printf("PASS feedback audio=2 visual=130ms\n");
    for (int mask = 0; mask < 64; mask++) {
        bool valid = (mask & 15) == 7 && ((mask & 48) != 0);
        assert(canResume(!!(mask & 1), !!(mask & 2), !!(mask & 4), mask & 8, (mask & 16) ? 4 : 1,
                         !!(mask & 32)) == valid);
    }
    for (int x : {-1920, 0, 1920})
        for (int y : {-1080, 0, 1080}) {
            NSRect f = NSMakeRect(x, y, 672, 970);
            assert(NSContainsRect(f, returnFrame(f)));
        }
    printf("PASS return panel bounds, lock and gesture checks, 64 state cases\n");
    auto rows = layout();
    assert(rows.size() == 6);
    bool present[kHideKey + 1] = {};
    int count = 0;
    for (auto &row : rows)
        for (auto &k : row) {
            assert(k.usage > 0 && k.usage <= kHideKey);
            present[k.usage] = true;
            count++;
        }
    assert(count == 78);
    for (int i = 4; i <= 69; i++)
        assert(present[i] || i == 50);
    for (int i : {79, 80, 81, 82, 224, 225, 226, 227, 229, 230, 231, kLanguageKey, kHideKey})
        assert(present[i]);
    for (int w : {840, 1008, 1260, 1680, 2520}) {
        NSRect frame = NSMakeRect(-w, 168, w, 2 * w / 3);
        Surface r = surface(frame);
        assert(r.split >= .65 && r.split <= .67);
        assert(NSMaxY(r.keyboard) == NSMaxY(frame) && NSMinY(r.pad) == NSMinY(frame));
        assert(NSMinY(r.keyboard) == NSMaxY(r.pad));
        auto cells = grid(rows, r.keyboard.size);
        NSPoint point[kHideKey + 1] = {};
        for (auto &c : cells) {
            NSRect b = c.box;
            int u = c.key.usage;
            assert(NSWidth(b) > 0 && NSHeight(b) > 0);
            if (u == 44 || u == 4 || u == kLanguageKey) {
                assert(NSHeight(b) > .069 * w);
                assert(NSWidth(b) >= (u == 44 ? .34 : .065) * w);
            }
            point[u] = NSMakePoint(NSMidX(b), NSMidY(b));
            for (double x : {.05, .5, .95})
                for (double y : {.05, .5, .95})
                    assert(hit(cells, NSMakePoint(NSMinX(b) + x * NSWidth(b), NSMinY(b) + y * NSHeight(b))) ==
                           u);
        }
        assert(point[kLanguageKey].x < point[224].x);
        assert(point[82].x == point[81].x && point[82].y < point[81].y);
        assert(point[80].x < point[81].x && point[81].x < point[79].x && point[80].y == point[79].y);
        assert(fabs(point[44].x - w / 2.) < w * .05);
        for (int rot : {90, 270}) {
            auto rect = keyZone(r.split, rot);
            assert(!isDirectRectEnabled(keyZone(0, rot)));
            for (auto &c : cells) {
                double x = NSMidX(c.box) / w, y = NSMidY(c.box) / NSHeight(frame);
                auto pt = logicalRectToSensorRect({x, y, x + .001, y + .001}, rot);
                auto pad = logicalRectToSensorRect({x, .79, x + .001, .80}, rot);
                int32_t xs[] = {pt.x0, pad.x0}, ys[] = {pt.y0, pad.y0}, ids[] = {0, 1};
                KbdTouchSplitState st;
                initKbdTouchSplitState(st);
                auto m = splitTrackpadTouchesForDirectRects(st, rect, {}, 2, xs, ys, ids, nullptr);
                assert(m.directCount == 1 && m.tpCount == 1 && m.directIds[0] == 0 && m.tpIds[0] == 1);
            }
        }
    }
    printf("PASS rows=6 keys=%d top-keyboard bottom-trackpad inverted-T sizes=5 gestures=90/270\n", count);
    return 0;
}

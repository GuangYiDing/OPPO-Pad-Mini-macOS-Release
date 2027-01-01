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
    CGRect outside = CGRectMake(0,0,1920,1080);
    for (double x : {-1260.,1920.}) {
        Screens pair={1,2,CGRectMake(x,120,1260,840),outside,CGRectMake(0,25,1920,1000)};
        CGRect r=CGRectMake(x+330,340,600,400);
        assert(covered(r,pair.inside));
        assert(CGPointEqualToPoint(destination(r,pair),CGPointMake(660,325)));
        assert(!covered(CGRectMake(55,50,800,420),pair.inside));
        assert(!covered(CGRectMake(x,130,32,14),pair.inside));
        assert(CGPointEqualToPoint(limit({-25,400},{2100,1400},pair.usable),CGPointMake(0,25)));
    }
    assert(CGRectEqualToRect(workspace(outside,CGRectMake(100,150,1920,1080),CGRectMake(105,200,1915,1005)),
                             CGRectMake(5,25,1915,1005)));
    CGRect win=CGRectMake(110,110,600,400);
    NSArray *one = @[ [NSValue valueWithRect:win] ];
    NSArray *two = @[ one.firstObject, [NSValue valueWithRect:CGRectOffset(win, 1, 0)] ];
    bool unambiguous = uniqueMatch(win, one, one) && !uniqueMatch(win, one, two) &&
                       !uniqueMatch(win, two, one) && !uniqueMatch(win, @[], one);
    NSString *journal = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
    NSData *damaged = [@"invalid" dataUsingEncoding:NSUTF8StringEncoding];
    assert([damaged writeToFile:journal options:NSDataWritingWithoutOverwriting error:nil]);
    bool preserved = !beginSnapshot(@{@"mode": @4}, journal) &&
                     [damaged isEqual:[NSData dataWithContentsOfFile:journal]];
    assert([NSFileManager.defaultManager removeItemAtPath:journal error:nil]);
    assert(beginSnapshot(@{@"mode": @1}, journal));
    assert([[[NSDictionary dictionaryWithContentsOfFile:journal] objectForKey:@"mode"] isEqual:@1]);
    assert([NSFileManager.defaultManager removeItemAtPath:journal error:nil]);
    fprintf(stderr,"unique AX match=%d preserved invalid journal=%d\n",unambiguous,preserved);
    assert(unambiguous && preserved);
    assert(titleHit(win,{300,122},@"AXWindow"));
    assert(!titleHit(win,{130,122},@"AXWindow"));
    assert(!titleHit(win,{300,122},@"AXButton"));
    assert(!titleHit(win,{300,178},@"AXGroup"));
    assert(dragAction(win,win,{300,122},{305,122},.2)==Drag::Wait);
    assert(dragAction(win,win,{300,122},{340,142},.05)==Drag::Wait);
    assert(dragAction(win,CGRectOffset(win,4,0),{300,122},{340,142},.12)==Drag::Native);
    assert(dragAction(win,win,{300,122},{340,142},.12)==Drag::Assist);
    printf("PASS external window placement, title hit exclusions, drag handoff\n");
    CGRect strip=wpsTarget(win,{300,122},@"AXGroup");
    assert(CGRectContainsPoint(strip,{300,122}) && !CGRectContainsPoint(strip,{325,122}));
    assert(CGRectIsEmpty(wpsTarget(win,{300,232},@"AXGroup")));
    assert(CGRectIsEmpty(wpsTarget(win,{134,122},@"AXWindow")));
    assert(CGRectIsEmpty(wpsTarget(win,{685,122},@"AXWindow")));
    for (NSString *role in @[@"AXButton",@"AXTextField",@"AXRadioButton",@"AXTabGroup"])
        assert(CGRectIsEmpty(wpsTarget(win,{300,122},role)));
    assert(CGRectGetMinY(wpsTarget(win,{300,111},@"AXUnknown")) == 110);
    assert(CGPointEqualToPoint(dragged(win,{300,122},{310,150},outside),CGPointMake(120,138)));
    assert(CGPointEqualToPoint(dragged(win,{300,122},{1919,1079},outside),CGPointMake(1320,680)));
    printf("PASS WPS title target, drag delta, edge clamp and control exclusions\n");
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

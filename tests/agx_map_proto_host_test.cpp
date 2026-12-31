// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host C++17 unit test (ASan+UBSan) for AGX BO_MAP import coherency probes.
// Directly #includes production header board/opd2515/package/Opd2515AgxMapProto.h.
#include <cassert>
#include <cstdio>
#include "../board/opd2515/package/Opd2515AgxMapProto.h"

int main() {
    // 1. ABI bit positions must match rust/backend-xnu-adreno/src/abi.rs:82-86, 151-154
    //    and stay strictly disjoint from private bits (1<<24, 1<<25, 1<<26).
    assert(kAGXParamsImportRwCoherent == 128u);
    assert(kAGXParamsImportUncachedProbe == 256u);
    assert(kAGXMapRequireUncached == 1u);

    // 2. mQuery flag gating:
    //    - Non-A840: never advertises either flag.
    assert(agx_query_import_flags(false, true, 7u) == 0u);
    //    - A840 without rwsnoop (bit 2 == 0) or without owned_coherent: advertises UNCACHED_PROBE only.
    assert(agx_query_import_flags(true, true, 3u) == kAGXParamsImportUncachedProbe);
    assert(agx_query_import_flags(true, false, 7u) == kAGXParamsImportUncachedProbe);
    //    - A840 with owned_coherent + rwsnoop (bit 2 set): advertises BOTH.
    assert(agx_query_import_flags(true, true, 4u) == (kAGXParamsImportRwCoherent | kAGXParamsImportUncachedProbe));
    assert(agx_query_import_flags(true, true, 7u) == (kAGXParamsImportRwCoherent | kAGXParamsImportUncachedProbe));

    // 3. Request syntax & pre-walk BO validation:
    assert(agx_map_validate_request(1u, 0u, 2u, 0u));
    assert(agx_map_validate_request(3u, 0u, 2u, 1u));   // REQUIRE_UNCACHED allowed with wb=0, sh=2
    assert(agx_map_validate_request(3u, 1u, 3u, 0u));   // RW coherent request allowed
    assert(!agx_map_validate_request(0u, 0u, 2u, 0u));  // missing READ bit
    assert(!agx_map_validate_request(4u, 0u, 2u, 0u));  // unknown permission bit
    assert(!agx_map_validate_request(3u, 2u, 2u, 0u));  // invalid writeback
    assert(!agx_map_validate_request(3u, 0u, 1u, 0u));  // invalid shareability
    assert(!agx_map_validate_request(3u, 0u, 2u, 2u));  // unknown reserved bit
    assert(!agx_map_validate_request(3u, 0u, 2u, 3u));  // unknown reserved bit mixed with bit 0
    assert(!agx_map_validate_request(3u, 1u, 2u, 1u));  // REQUIRE_UNCACHED + wb=1 invalid
    assert(!agx_map_validate_request(3u, 0u, 3u, 1u));  // REQUIRE_UNCACHED + sh=3 invalid
    // Pre-walk BO check rejects owned BO with reserved=1 (preserves agx_selftest2 "BoMap reserved")
    assert(!agx_map_validate_for_bo(false, 3u, 0u, 2u, 1u));
    assert(agx_map_validate_for_bo(true, 3u, 0u, 2u, 1u));
    assert(agx_map_validate_for_bo(false, 3u, 1u, 3u, 0u));

    // 4. REQUIRE_UNCACHED (reserved=1) strict pmap proof:
    //    - Valid RW import where every page is CPU-NC (VM_WIMG_WCOMB / VM_WIMG_IO / VM_WIMG_RT): OK.
    assert(agx_map_check_import_contract(true, false, 0u, 2u, 1u, true, 7u, false, true) == kAGXMapContractOk);
    assert(agx_map_check_import_contract(true, false, 0u, 2u, 1u, true, 0u, false, true) == kAGXMapContractOk);
    //    - Non-NC (cached WB or mixed WIMG) import MUST fail with Unsupported (0xe00002c7) so userspace
    //      retries reserved=0 and keeps full safe dc cvac (HostImportExplicitMaint).
    assert(agx_map_check_import_contract(true, false, 0u, 2u, 1u, true, 7u, true, false) == kAGXMapContractUnsupported);
    assert(agx_map_check_import_contract(true, false, 0u, 2u, 1u, true, 7u, false, false) == kAGXMapContractUnsupported);
    //    - RO import or non-A840 with REQUIRE_UNCACHED: Unsupported.
    assert(agx_map_check_import_contract(true, true, 0u, 2u, 1u, true, 7u, false, true) == kAGXMapContractUnsupported);
    assert(agx_map_check_import_contract(true, false, 0u, 2u, 1u, false, 7u, false, true) == kAGXMapContractUnsupported);
    //    - Target/syntax-invalid REQUIRE_UNCACHED (owned BO / wb=1 / sh=3): BadArg (matches agx_selftest2).
    assert(agx_map_check_import_contract(false, false, 0u, 2u, 1u, true, 7u, false, true) == kAGXMapContractBadArg);
    assert(agx_map_check_import_contract(true, false, 1u, 2u, 1u, true, 7u, false, true) == kAGXMapContractBadArg);
    assert(agx_map_check_import_contract(true, false, 0u, 3u, 1u, true, 7u, false, true) == kAGXMapContractBadArg);

    // 5. IMPORT_RW_COHERENT (imported + writeback=1) strict pmap proof & exact BadArgument fallback:
    //    - Valid RW WB import on A840 with rwsnoop (cc_now & 4): OK.
    assert(agx_map_check_import_contract(true, false, 1u, 3u, 0u, true, 4u, true, false) == kAGXMapContractOk);
    assert(agx_map_check_import_contract(true, false, 1u, 3u, 0u, true, 7u, true, false) == kAGXMapContractOk);
    //    - WC/RT or mixed import requesting writeback=1 MUST return BadArgument (NOT Unsupported!)
    //      so backend-xnu-adreno falls back to REQUIRE_UNCACHED probe (lib.rs:4485, 5392).
    assert(agx_map_check_import_contract(true, false, 1u, 3u, 0u, true, 7u, false, true) == kAGXMapContractBadArg);
    assert(agx_map_check_import_contract(true, false, 1u, 3u, 0u, true, 7u, false, false) == kAGXMapContractBadArg);
    //    - Missing rwsnoop, wrong shareability, RO import, or non-A840: BadArgument.
    assert(agx_map_check_import_contract(true, false, 1u, 3u, 0u, true, 3u, true, false) == kAGXMapContractBadArg);
    assert(agx_map_check_import_contract(true, false, 1u, 2u, 0u, true, 7u, true, false) == kAGXMapContractBadArg);
    assert(agx_map_check_import_contract(true, true, 1u, 3u, 0u, true, 7u, true, false) == kAGXMapContractBadArg);
    assert(agx_map_check_import_contract(true, false, 1u, 3u, 0u, false, 7u, true, false) == kAGXMapContractBadArg);

    // 6. Owned BO preservation: !imported with writeback=1, shareability=3 MUST ALWAYS stay OK
    //    even when cc_now==0 or !all_wb (backend-xnu-adreno always passes wb=1,sh=3 for owned BOs).
    assert(agx_map_check_import_contract(false, false, 1u, 3u, 0u, true, 0u, false, false) == kAGXMapContractOk);
    assert(agx_map_check_import_contract(false, true, 1u, 3u, 0u, true, 0u, false, false) == kAGXMapContractOk);
    assert(agx_map_check_import_contract(false, false, 1u, 3u, 0u, false, 0u, false, false) == kAGXMapContractOk);

    // 7. Plain fallback import (writeback=0, reserved=0) always stays OK regardless of page WIMG.
    assert(agx_map_check_import_contract(true, false, 0u, 2u, 0u, true, 0u, false, false) == kAGXMapContractOk);
    assert(agx_map_check_import_contract(true, true, 0u, 2u, 0u, true, 0u, false, false) == kAGXMapContractOk);
    assert(agx_map_check_import_contract(true, false, 0u, 2u, 2u, true, 7u, false, true) == kAGXMapContractBadArg);

    std::puts("agx_map_proto_host_test: OK");
    return 0;
}

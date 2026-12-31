/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Pure zero-kernel-dependency AGX BO_MAP import coherency probe & mQuery ABI contract
 * (Opd2515AgxAccelerator.cpp; shared with tests/agx_map_proto_host_test.cpp).
 *
 * Matches NativeMetal rust/backend-xnu-adreno/src/{abi.rs,lib.rs}:
 *   - kAGXParamsImportRwCoherent (128, bit 7): RW WB imports may request writeback=1, shareability=3.
 *   - kAGXParamsImportUncachedProbe (256, bit 8): BO_MAP accepts reserved=kAGXMapRequireUncached (1)
 *     on RW imports (writeback=0, shareability=2) and succeeds iff every physical page is CPU
 *     non-cacheable (WC/IO/RT), else kIOReturnUnsupported.
 */
#ifndef OPD2515_AGX_MAP_PROTO_H
#define OPD2515_AGX_MAP_PROTO_H

#include <stdbool.h>
#include <stdint.h>

enum {
	kAGXParamsImportRwCoherent = 128u,    /* bit 7: rust/backend-xnu-adreno abi::params_flags::IMPORT_RW_COHERENT */
	kAGXParamsImportUncachedProbe = 256u, /* bit 8: rust/backend-xnu-adreno abi::params_flags::IMPORT_UNCACHED_PROBE */
	kAGXMapRequireUncached = 1u           /* BO_MAP reserved bit 0: abi::map_flag::REQUIRE_UNCACHED */
};

enum {
	kAGXMapContractOk = 0,
	kAGXMapContractBadArg = 1,       /* kIOReturnBadArgument (0xe00002c2) */
	kAGXMapContractUnsupported = 2   /* kIOReturnUnsupported (0xe00002c7) */
};

static inline uint32_t
agx_query_import_flags(bool is_a840, bool owned_coherent, uint32_t cc_now)
{
	uint32_t flags = 0u;
	if (!is_a840) {
		return 0u;
	}
	flags |= kAGXParamsImportUncachedProbe;
	if (owned_coherent && (cc_now & 4u) != 0u) {
		flags |= kAGXParamsImportRwCoherent;
	}
	return flags;
}

static inline bool
agx_map_validate_request(uint32_t permissions, uint32_t writeback, uint32_t shareability, uint32_t reserved)
{
	if ((permissions & 1u) == 0u || (permissions & ~3u) != 0u) {
		return false;
	}
	if (writeback > 1u || (shareability != 2u && shareability != 3u)) {
		return false;
	}
	if ((reserved & ~kAGXMapRequireUncached) != 0u) {
		return false;
	}
	if ((reserved & kAGXMapRequireUncached) != 0u && (writeback != 0u || shareability != 2u)) {
		return false;
	}
	return true;
}

/*
 * Fast pre-walk BO validation (before allocating physical-segment arrays):
 * REQUIRE_UNCACHED (reserved=1) is only syntactically valid for imported BOs with wb=0, sh=2;
 * rejecting owned BOs (!imported) with BadArg also preserves agx_selftest2 "BoMap reserved".
 */
static inline bool
agx_map_validate_for_bo(bool imported, uint32_t permissions, uint32_t writeback,
                        uint32_t shareability, uint32_t reserved)
{
	if (!agx_map_validate_request(permissions, writeback, shareability, reserved)) {
		return false;
	}
	if ((reserved & kAGXMapRequireUncached) != 0u && !imported) {
		return false;
	}
	return true;
}

/*
 * Verify per-page pmap coherency contract for BO_MAP probes BEFORE cleaning/mapping SMMU PTEs:
 *   1. Invalid reserved bits or target-invalid REQUIRE_UNCACHED (!imported / wb!=0 / sh!=2): BadArg.
 *   2. Valid imported REQUIRE_UNCACHED (reserved=1): requires RW imported BO on A840 with every
 *      page verified CPU non-cacheable (all_cpu_nc); else Unsupported (0xe00002c7).
 *   3. imported && writeback == 1: requires RW imported BO on A840 with reserved=0, shareability=3,
 *      rwsnoop live (cc_now & 4), and every page verified WB RAM (all_wb); else BadArg so
 *      backend-xnu-adreno falls back to REQUIRE_UNCACHED / explicit maintenance.
 *   4. Owned BOs (!imported) keep writeback=1 allowed unconditionally (backend-xnu-adreno passes
 *      writeback=1, shareability=3 whenever OWNED_COHERENT is advertised).
 */
static inline int
agx_map_check_import_contract(bool imported, bool ro, uint32_t writeback, uint32_t shareability,
                              uint32_t reserved, bool is_a840, uint32_t cc_now, bool all_wb,
                              bool all_cpu_nc)
{
	if ((reserved & ~kAGXMapRequireUncached) != 0u) {
		return kAGXMapContractBadArg;
	}
	if ((reserved & kAGXMapRequireUncached) != 0u) {
		if (!imported || writeback != 0u || shareability != 2u) {
			return kAGXMapContractBadArg;
		}
		if (ro || !is_a840 || !all_cpu_nc) {
			return kAGXMapContractUnsupported;
		}
		return kAGXMapContractOk;
	}
	if (imported && writeback == 1u) {
		if (ro || shareability != 3u || !is_a840 || (cc_now & 4u) == 0u || !all_wb) {
			return kAGXMapContractBadArg;
		}
		return kAGXMapContractOk;
	}
	return kAGXMapContractOk;
}

#endif /* OPD2515_AGX_MAP_PROTO_H */

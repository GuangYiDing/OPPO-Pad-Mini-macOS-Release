#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
cd "$(dirname "$0")"
out="$(mktemp -d)"
trap 'rm -f "$out/opd-ane-check"; rmdir "$out"' EXIT
OPD_NPU_SIMULATOR=1 bash build-model-check.sh "$out"
bash with-sim.sh "$out/opd-ane-check"

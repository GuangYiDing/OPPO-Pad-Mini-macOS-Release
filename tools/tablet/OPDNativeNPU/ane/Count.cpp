// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bring up the production service, but never allocate or submit a test graph.
// Any observed jobs must come from other clients, not this diagnostic.
#include "../client/Diagnostics.h"
#include "../dsp/opd_npu_ops.h"
#include <cstdio>
#include <unistd.h>

int main() {
    opd_npu_client *client = nullptr;
    opd_npu_client_info info{};
    const uint64_t deadline = now() + 30 * NSEC_PER_SEC;
    int rc = 0;
    for (;;) {
        rc = client ? 0 : opd_npu_client_open(&client);
        if (!rc) rc = opd_npu_client_get_info(client, &info);
        if (rc && rc != EAGAIN) break;
        if (!rc && info.state != OPD_NPU_STARTING) break;
        if (now() >= deadline) break;
        usleep(100000);
    }
    npud::Counters counts{};
    bool ready = !rc && info.state == OPD_NPU_READY && !info.simulated &&
                 info.module_abi == OPD_NPU_ABI_VERSION && npud::counters(counts);
    opd_npu_client_close(client);
    if (!ready) {
        fprintf(stderr, "NPU unavailable rc=%d state=%u module=%#x sim=%u\n",
                rc, info.state, info.module_abi, info.simulated);
        return 1;
    }
    printf("NPU finished=%u errors=%u started=%u hmx=%u module=%#x sim=%u\n",
           counts.finished, counts.errors, counts.started, info.hmx, info.module_abi, info.simulated);
}

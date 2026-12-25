#ifndef PQC_WORKER_H
#define PQC_WORKER_H

#include <cstddef>
#include <cstdint>

// Dedicated ML-DSA worker (docs/PQC.md "Suite 2").
//
// PQClean's ML-DSA-65 implementation needs ~59.7 KiB for keygen, ~78.3 KiB
// for signing and ~56.4 KiB for verification (measured with -fstack-usage).
// The task stack is therefore allocated from PSRAM. A PSRAM stack must never
// perform flash/NVS operations (esp_task_stack_is_sane_cache_disabled()), so
// this worker only does CPU crypto: callers keep NVS access on their internal
// RAM stacks.
namespace toothpaste {

// Create the worker task. Call once at boot before identity setup.
bool pqcWorkerInit();

// ML-DSA-65 operations. Return 0 on success (or for verify: 0 = valid).
int pqcWorkerMldsaKeypair(uint8_t* pk, uint8_t* sk);
int pqcWorkerMldsaSign(uint8_t* sig, size_t* sigLen,
                       const uint8_t* msg, size_t msgLen,
                       const uint8_t* sk);
int pqcWorkerMldsaVerify(const uint8_t* sig, size_t sigLen,
                         const uint8_t* msg, size_t msgLen,
                         const uint8_t* pk);

}  // namespace toothpaste

#endif  // PQC_WORKER_H

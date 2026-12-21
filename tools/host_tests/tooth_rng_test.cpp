// Host tests for components/toothRng.
//
// Two binaries are built from this file:
//   * TEST_SOFTWARE_BACKEND: toothRng_soft.cpp + the deterministic ESP RNG stub.
//   * default: toothRng_atecc.cpp + a controllable fake cryptoauthlib backend.
//
// The ATECC fake checks every atcab_random() call, injects failures and test
// patterns, and detects overlapping calls so the recursive bus lock can be
// verified without an ATECC608B.

#include "toothRng.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <mutex>
#include <thread>
#include <vector>

#ifdef TEST_SOFTWARE_BACKEND

#include "esp_random.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,     \
                         #cond);                                             \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

void testSoftwareBackend()
{
    CHECK(toothRngInit() == TOOTH_RNG_OK);
    CHECK(std::strcmp(toothRngStatusName(TOOTH_RNG_OK), "ok") == 0);

    uint8_t buf[4];
    CHECK(toothRngFill(buf, 0) == TOOTH_RNG_OK);
    CHECK(toothRngFill(nullptr, 0) == TOOTH_RNG_OK);
    CHECK(toothRngFill(nullptr, 1) == TOOTH_RNG_INVALID_ARGUMENT);
    CHECK(toothRngFill(buf, 1) == TOOTH_RNG_OK);

    // Every size must produce exactly the bytes esp_fill_random() would
    // produce from the same RNG state.
    const size_t sizes[] = {1, 12, 31, 32, 33, 64, 96};
    for (size_t size : sizes) {
        std::vector<uint8_t> want(size, 0xAA);
        std::vector<uint8_t> got(size, 0x55);

        host_random::counter() = 0x12345678u;
        esp_fill_random(want.data(), want.size());
        const uint32_t state_after_reference = host_random::counter();

        host_random::counter() = 0x12345678u;
        CHECK(toothRngFill(got.data(), got.size()) == TOOTH_RNG_OK);
        CHECK(host_random::counter() == state_after_reference);
        CHECK(std::memcmp(want.data(), got.data(), size) == 0);
    }

    toothAteccLock();
    toothAteccLock();
    toothAteccUnlock();
    toothAteccUnlock();
}

}  // namespace

int main()
{
    testSoftwareBackend();
    if (g_failures != 0) {
        std::fprintf(stderr, "toothRng software backend: %d failure(s)\n",
                     g_failures);
        return 1;
    }
    std::printf("toothRng software backend: PASS\n");
    return 0;
}

#else  // ATECC backend

#include "cryptoauthlib.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,     \
                         #cond);                                             \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

struct Sample {
    ATCA_STATUS status = ATCA_SUCCESS;
    uint8_t bytes[32] = {};
};

Sample normalSample(uint8_t seed)
{
    Sample s;
    s.status = ATCA_SUCCESS;
    for (size_t i = 0; i < sizeof(s.bytes); ++i) {
        s.bytes[i] = static_cast<uint8_t>((seed * 53u + i * 11u + 7u) & 0xffu);
    }
    return s;
}

Sample zeroSample()
{
    Sample s;
    s.status = ATCA_SUCCESS;
    return s;
}

Sample fixedPatternSample()
{
    Sample s;
    s.status = ATCA_SUCCESS;
    for (size_t i = 0; i < sizeof(s.bytes); i += 4) {
        s.bytes[i] = 0xFF;
        s.bytes[i + 1] = 0xFF;
        s.bytes[i + 2] = 0x00;
        s.bytes[i + 3] = 0x00;
    }
    return s;
}

Sample failingSample()
{
    Sample s;
    s.status = -1;
    return s;
}

struct FakeAtec {
    std::mutex mutex;
    ATCA_STATUS lock_status = ATCA_SUCCESS;
    bool config_locked = true;
    std::deque<Sample> script;
    int calls = 0;
    int fail_at_call = -1;
    int delay_ms = 0;
    std::atomic<bool> in_call{false};
    std::atomic<bool> overlap{false};
};

FakeAtec g_fake;

void resetFake()
{
    std::lock_guard<std::mutex> lock(g_fake.mutex);
    g_fake.lock_status = ATCA_SUCCESS;
    g_fake.config_locked = true;
    g_fake.script.clear();
    g_fake.calls = 0;
    g_fake.fail_at_call = -1;
    g_fake.delay_ms = 0;
    g_fake.in_call.store(false);
    g_fake.overlap.store(false);
}

void scriptSamples(std::initializer_list<Sample> samples)
{
    std::lock_guard<std::mutex> lock(g_fake.mutex);
    g_fake.script.assign(samples.begin(), samples.end());
}

uint8_t expectedByte(int block_index, size_t offset)
{
    return static_cast<uint8_t>(
        ((block_index + 1) * 53u + offset * 11u + 7u) & 0xffu);
}

void testNotInitializedAndArguments()
{
    resetFake();
    uint8_t buf[4] = {1, 2, 3, 4};
    CHECK(toothRngFill(buf, 0) == TOOTH_RNG_OK);
    CHECK(toothRngFill(buf, 1) == TOOTH_RNG_NOT_INITIALIZED);
    CHECK(toothRngFill(nullptr, 1) == TOOTH_RNG_INVALID_ARGUMENT);
    CHECK(toothRngFill(nullptr, 0) == TOOTH_RNG_OK);
}

void expectInitFailure(ATCA_STATUS lock_status, bool config_locked,
                       std::initializer_list<Sample> samples,
                       tooth_rng_status_t expected)
{
    resetFake();
    {
        std::lock_guard<std::mutex> lock(g_fake.mutex);
        g_fake.lock_status = lock_status;
        g_fake.config_locked = config_locked;
        g_fake.script.assign(samples.begin(), samples.end());
    }
    CHECK(toothRngInit() == expected);

    // A failed self-test must leave the RNG unusable, never falling back to
    // another entropy source.
    uint8_t probe[32];
    std::memset(probe, 0xA5, sizeof(probe));
    CHECK(toothRngFill(probe, sizeof(probe)) == TOOTH_RNG_NOT_INITIALIZED);
    for (uint8_t b : probe) CHECK(b == 0xA5);
}

void testInitFailures()
{
    expectInitFailure(ATCA_SUCCESS, false, {}, TOOTH_RNG_CONFIG_UNLOCKED);
    expectInitFailure(-7, true, {}, TOOTH_RNG_IO_ERROR);
    expectInitFailure(ATCA_SUCCESS, true, {failingSample(), normalSample(2)},
                      TOOTH_RNG_IO_ERROR);
    expectInitFailure(ATCA_SUCCESS, true, {normalSample(1), failingSample()},
                      TOOTH_RNG_IO_ERROR);
    expectInitFailure(ATCA_SUCCESS, true, {zeroSample(), normalSample(2)},
                      TOOTH_RNG_ALL_ZERO);
    expectInitFailure(ATCA_SUCCESS, true, {normalSample(1), zeroSample()},
                      TOOTH_RNG_ALL_ZERO);
    expectInitFailure(ATCA_SUCCESS, true,
                      {fixedPatternSample(), normalSample(2)},
                      TOOTH_RNG_TEST_PATTERN);
    expectInitFailure(ATCA_SUCCESS, true,
                      {normalSample(1), fixedPatternSample()},
                      TOOTH_RNG_TEST_PATTERN);
    const Sample repeated = normalSample(9);
    expectInitFailure(ATCA_SUCCESS, true, {repeated, repeated},
                      TOOTH_RNG_TEST_PATTERN);
}

void testInitSuccess()
{
    resetFake();
    CHECK(toothRngInit() == TOOTH_RNG_OK);
    {
        std::lock_guard<std::mutex> lock(g_fake.mutex);
        CHECK(g_fake.calls == 2);
    }
    CHECK(std::strcmp(toothRngStatusName(TOOTH_RNG_OK), "ok") == 0);
    CHECK(std::strcmp(toothRngStatusName(TOOTH_RNG_NOT_INITIALIZED),
                      "RNG not initialized") == 0);
    CHECK(std::strcmp(toothRngStatusName(TOOTH_RNG_INVALID_ARGUMENT),
                      "invalid RNG argument") == 0);
    CHECK(std::strcmp(toothRngStatusName(TOOTH_RNG_CONFIG_UNLOCKED),
                      "ATECC configuration zone unlocked") == 0);
    CHECK(std::strcmp(toothRngStatusName(TOOTH_RNG_TEST_PATTERN),
                      "ATECC RNG test pattern or repeated sample") == 0);
    CHECK(std::strcmp(toothRngStatusName(TOOTH_RNG_ALL_ZERO),
                      "ATECC RNG returned all zero") == 0);
    CHECK(std::strcmp(toothRngStatusName(TOOTH_RNG_IO_ERROR),
                      "ATECC RNG I/O error") == 0);
}

void testFillSlicing()
{
    const size_t sizes[] = {1, 12, 31, 32, 33, 64, 96};
    for (size_t size : sizes) {
        resetFake();
        std::vector<uint8_t> got(size, 0);
        CHECK(toothRngFill(got.data(), got.size()) == TOOTH_RNG_OK);

        const int expected_calls = static_cast<int>((size + 31) / 32);
        {
            std::lock_guard<std::mutex> lock(g_fake.mutex);
            CHECK(g_fake.calls == expected_calls);
        }
        for (size_t i = 0; i < size; ++i) {
            const int block = static_cast<int>(i / 32);
            const size_t offset = i % 32;
            CHECK(got[i] == expectedByte(block, offset));
        }
    }
}

void testFillChunkFailureZeroesAll()
{
    // 96 bytes = 3 chunks. Fail on chunk 1 (the second atcab_random call)
    // after chunk 0 has already been copied to the output.
    resetFake();
    {
        std::lock_guard<std::mutex> lock(g_fake.mutex);
        g_fake.fail_at_call = 1;
    }
    uint8_t out[96];
    std::memset(out, 0xAA, sizeof(out));
    CHECK(toothRngFill(out, sizeof(out)) == TOOTH_RNG_IO_ERROR);
    for (uint8_t b : out) CHECK(b == 0);
    {
        std::lock_guard<std::mutex> lock(g_fake.mutex);
        CHECK(g_fake.calls == 2);
    }

    // First-call failure must also leave no bytes.
    resetFake();
    {
        std::lock_guard<std::mutex> lock(g_fake.mutex);
        g_fake.fail_at_call = 0;
    }
    std::memset(out, 0xAA, sizeof(out));
    CHECK(toothRngFill(out, sizeof(out)) == TOOTH_RNG_IO_ERROR);
    for (uint8_t b : out) CHECK(b == 0);

    // A bad second chunk (all zero / fixed test pattern) is treated the same.
    resetFake();
    scriptSamples({normalSample(1), zeroSample()});
    std::memset(out, 0xAA, sizeof(out));
    CHECK(toothRngFill(out, 64) == TOOTH_RNG_ALL_ZERO);
    for (size_t i = 0; i < 64; ++i) CHECK(out[i] == 0);

    resetFake();
    scriptSamples({normalSample(1), fixedPatternSample()});
    std::memset(out, 0xAA, sizeof(out));
    CHECK(toothRngFill(out, 64) == TOOTH_RNG_TEST_PATTERN);
    for (size_t i = 0; i < 64; ++i) CHECK(out[i] == 0);
}

void testConcurrentFillSerializesAtecCalls()
{
    resetFake();
    {
        std::lock_guard<std::mutex> lock(g_fake.mutex);
        g_fake.delay_ms = 2;
    }

    constexpr int kThreads = 4;
    constexpr int kIterations = 8;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&failures]() {
            for (int i = 0; i < kIterations; ++i) {
                uint8_t out[48];
                if (toothRngFill(out, sizeof(out)) != TOOTH_RNG_OK) {
                    failures.fetch_add(1);
                }
            }
        });
    }
    for (auto& th : threads) th.join();

    CHECK(failures.load() == 0);
    CHECK(!g_fake.overlap.load());
    {
        std::lock_guard<std::mutex> lock(g_fake.mutex);
        CHECK(g_fake.calls == kThreads * kIterations * 2);
    }
}

void testRecursiveLockDoesNotDeadlock()
{
    resetFake();
    toothAteccLock();
    toothAteccLock();
    uint8_t out[12];
    CHECK(toothRngFill(out, sizeof(out)) == TOOTH_RNG_OK);
    toothAteccUnlock();
    toothAteccUnlock();

    // A guard held across a fill call is the same pattern used by SecureSession.
    {
        AteccGuard guard;
        uint8_t again[32];
        CHECK(toothRngFill(again, sizeof(again)) == TOOTH_RNG_OK);
    }
}

}  // namespace

extern "C" ATCA_STATUS atcab_is_locked(uint8_t zone, bool* is_locked)
{
    if (zone != LOCK_ZONE_CONFIG || is_locked == nullptr) return -2;
    std::lock_guard<std::mutex> lock(g_fake.mutex);
    const ATCA_STATUS status = g_fake.lock_status;
    if (status == ATCA_SUCCESS) *is_locked = g_fake.config_locked;
    return status;
}

extern "C" ATCA_STATUS atcab_random(uint8_t* rand_out)
{
    if (rand_out == nullptr) return -2;

    // If two tasks enter the chip call at once, the bus lock is missing.
    bool expected = false;
    if (!g_fake.in_call.compare_exchange_strong(expected, true)) {
        g_fake.overlap.store(true);
    }

    int delay_ms = 0;
    {
        std::lock_guard<std::mutex> lock(g_fake.mutex);
        delay_ms = g_fake.delay_ms;
    }
    if (delay_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    }

    Sample sample;
    {
        std::lock_guard<std::mutex> lock(g_fake.mutex);
        const int index = g_fake.calls++;
        if (!g_fake.script.empty()) {
            sample = g_fake.script.front();
            g_fake.script.pop_front();
        } else if (g_fake.fail_at_call == index) {
            sample = failingSample();
        } else {
            sample.status = ATCA_SUCCESS;
            for (size_t i = 0; i < sizeof(sample.bytes); ++i) {
                sample.bytes[i] = expectedByte(index, i);
            }
        }
    }

    if (sample.status == ATCA_SUCCESS) {
        std::memcpy(rand_out, sample.bytes, sizeof(sample.bytes));
    } else {
        std::memset(rand_out, 0xCC, sizeof(sample.bytes));
    }
    g_fake.in_call.store(false);
    return sample.status;
}

int main()
{
    testNotInitializedAndArguments();
    testInitFailures();
    testInitSuccess();
    testFillSlicing();
    testFillChunkFailureZeroesAll();
    testConcurrentFillSerializesAtecCalls();
    testRecursiveLockDoesNotDeadlock();

    if (g_failures != 0) {
        std::fprintf(stderr, "toothRng ATECC backend: %d failure(s)\n",
                     g_failures);
        return 1;
    }
    std::printf("toothRng ATECC backend: PASS\n");
    return 0;
}

#endif  // TEST_SOFTWARE_BACKEND

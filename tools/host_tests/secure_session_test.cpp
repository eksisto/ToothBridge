// Host tests for SecureSession HKDF, connection-epoch gating, and LRU updates.
//
// Runs the real SecureSession.cpp and SlotManager.cpp against the host stubs
// (mbedTLS backed by OpenSSL with failure hooks, in-memory Preferences,
// no ESP-IDF). Covers:
//   * RFC 5869 HKDF-SHA256 vector (a known-good baseline)
//   * every mbedtls_md_* failure path returns an error and clears okm
//   * the RFC 5869 n <= 255 block bound
//   * a handshake finishing after disconnect/reconnect cannot install its key
//   * stale enrollment rolls back to the exact prior slot table
//   * commitDeferredPairing() rejects a stale connection epoch
//   * LRU updates happen only through touch()

#include "SecureSession.h"

#include <Preferences.h>

#include "NeoPixelRMT.h"
#include "StateManager.h"
#include "espHID.h"
#include "mbedtls/md.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

NeoPixelRMT led;
StateManager* stateManager = nullptr;

void sendString(const char*, bool) {}
void sendString(const char*, uint8_t, bool) {}
void ateccRunBootDiagnostics() {}

namespace {

int failures = 0;

void check(bool cond, const std::string& what)
{
    if (!cond) {
        failures++;
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    }
}

std::string hex(const uint8_t* data, size_t len)
{
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; i++) {
        out.push_back(digits[data[i] >> 4]);
        out.push_back(digits[data[i] & 0x0f]);
    }
    return out;
}

void testHkdfVector()
{
    // RFC 5869 Appendix A.1 (SHA-256).
    uint8_t ikm[22];
    memset(ikm, 0x0b, sizeof(ikm));
    const uint8_t salt[13] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
                              0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c};
    const uint8_t info[] = {0xf0, 0xf1, 0xf2, 0xf3, 0xf4,
                            0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0x00};
    const char* info_cstr = reinterpret_cast<const char*>(info);

    SecureSession session;
    uint8_t okm[42] = {};
    const int ret = session.hkdfSha256(salt, sizeof(salt), ikm, sizeof(ikm),
                                       info_cstr, okm, sizeof(okm));
    check(ret == 0, "HKDF RFC 5869 vector derives");
    const std::string got = hex(okm, sizeof(okm));
    const std::string expected =
        "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf"
        "34007208d5b887185865";
    check(got == expected, "HKDF RFC 5869 OKM matches (got " + got + ")");
}

void testHkdfBlockBound()
{
    SecureSession session;
    uint8_t salt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint8_t ikm[8] = {9, 8, 7, 6, 5, 4, 3, 2};

    // n = 255 (255 * 32 bytes) is the last valid RFC 5869 length.
    std::vector<uint8_t> max_okm(255 * 32, 0);
    check(session.hkdfSha256(salt, sizeof(salt), ikm, sizeof(ikm), "info",
                             max_okm.data(), max_okm.size()) == 0,
          "HKDF accepts n=255 blocks");

    std::vector<uint8_t> too_long(255 * 32 + 1, 0xA5);
    check(session.hkdfSha256(salt, sizeof(salt), ikm, sizeof(ikm), "info",
                             too_long.data(), too_long.size()) != 0,
          "HKDF rejects n=256 blocks (one-byte counter would wrap)");
}

void expectFailure(int* counter, const char* what)
{
    SecureSession session;
    uint8_t salt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint8_t ikm[8] = {9, 8, 7, 6, 5, 4, 3, 2};
    std::vector<uint8_t> okm(40, 0xAA);

    host_mbedtls_md::reset();
    *counter = 1;
    const int ret = session.hkdfSha256(salt, sizeof(salt), ikm, sizeof(ikm),
                                       "info", okm.data(), okm.size());
    host_mbedtls_md::reset();

    check(ret != 0, std::string("HKDF reports failure when ") + what);
    bool all_zero = true;
    for (uint8_t b : okm) {
        if (b != 0) {
            all_zero = false;
            break;
        }
    }
    check(all_zero, std::string("HKDF clears okm on failure at ") + what);
}

void testHkdfFailurePaths()
{
    expectFailure(&host_mbedtls_md::fail_info, "md_info is unavailable");
    expectFailure(&host_mbedtls_md::fail_hmac, "HKDF-Extract HMAC fails");
    expectFailure(&host_mbedtls_md::fail_setup, "md_setup fails");
    expectFailure(&host_mbedtls_md::fail_starts, "hmac_starts fails");
    expectFailure(&host_mbedtls_md::fail_update, "hmac_update fails");
    expectFailure(&host_mbedtls_md::fail_finish, "hmac_finish fails");

    // Fail on the second block after the first block was copied into okm: the
    // partial output must be wiped too, not returned as a key.
    SecureSession session;
    uint8_t salt[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint8_t ikm[8] = {9, 8, 7, 6, 5, 4, 3, 2};
    std::vector<uint8_t> okm(40, 0xAA);
    host_mbedtls_md::reset();
    host_mbedtls_md::fail_update = 3;  // first block has 2 update calls
    const int ret = session.hkdfSha256(salt, sizeof(salt), ikm, sizeof(ikm),
                                       "info", okm.data(), okm.size());
    host_mbedtls_md::reset();
    check(ret != 0, "HKDF reports failure in the second expand block");
    bool all_zero = true;
    for (uint8_t b : okm) {
        if (b != 0) {
            all_zero = false;
            break;
        }
    }
    check(all_zero, "HKDF clears partially written okm when a later block fails");
}

void testConnectionGenerationRace()
{
    SecureSession session;
    const uint8_t key[SecureSession::ENC_KEYSIZE] = {1, 2, 3, 4};

    // Generation 0 means no connection has ever been announced.
    check(session.connectionGeneration() == 0, "fresh session starts at epoch 0");
    check(!session.isConnectionGenerationCurrent(0),
          "epoch 0 is never current");
    check(session.setSessionKeyForConnection(0, key) != 0,
          "epoch 0 cannot install a key");
    check(!session.hasSessionKey(), "rejected install leaves no key");

    const uint32_t connected = session.bumpConnectionGeneration();
    check(connected == 1, "connect bumps the epoch");
    check(session.isConnectionGenerationCurrent(connected),
          "current connection epoch matches");
    check(session.setSessionKeyForConnection(connected, key) == 0,
          "matching epoch installs the key");
    check(session.hasSessionKey(), "installed key is marked ready");
    check(!session.sessionVerified(), "installed key starts unverified");
    session.clearSessionKey();
    check(!session.hasSessionKey(), "clearSessionKey drops the key");

    // Cross-task race: packetTask captured `connected` before a slow ML-DSA
    // verify; the NimBLE host task bumps the epoch on disconnect while the
    // verify is still running. The stale result must not install its key.
    uint32_t afterDisconnect = connected;
    std::atomic<bool> bumped{false};
    std::thread host_task([&] {
        afterDisconnect = session.bumpConnectionGeneration();
        bumped.store(true, std::memory_order_release);
    });
    while (!bumped.load(std::memory_order_acquire)) std::this_thread::yield();
    host_task.join();

    check(afterDisconnect == connected + 1, "disconnect bumps the epoch");
    check(!session.isConnectionGenerationCurrent(connected),
          "epoch captured before disconnect is stale");
    check(session.setSessionKeyForConnection(connected, key) != 0,
          "stale handshake result cannot install its key");
    check(!session.hasSessionKey(), "no key is installed after the race");

    check(session.setSessionKeyForConnection(afterDisconnect, key) == 0,
          "new connection epoch installs its own key");
    check(session.hasSessionKey(), "new connection key is ready");
}

void testConnectionMutationRace()
{
    host_prefs::resetAll();
    SecureSession session;
    const uint8_t key[SecureSession::ENC_KEYSIZE] = {1, 2, 3, 4};
    const uint32_t connected = session.bumpConnectionGeneration();

    SecureSession::connectionMutationHook = [](SecureSession* s) {
        s->bumpConnectionGeneration();
    };
    check(session.setSessionKeyForConnection(connected, key) != 0,
          "epoch bump during install rejects the stale key");
    check(!session.hasSessionKey(), "stale install leaves no key");
    SecureSession::connectionMutationHook = nullptr;
}

void testConnectionEnrollmentRollback()
{
    host_prefs::resetAll();
    SecureSession session;
    const char* label = "0123456789abcdef0123456789abcdef";
    const uint32_t connected = session.bumpConnectionGeneration();

    SecureSession::connectionMutationHook = [](SecureSession* s) {
        s->bumpConnectionGeneration();
    };
    check(session.enrollPeerLabelForConnection(connected, label) != 0,
          "epoch bump during enrollment rejects the stale pairing");
    check(!session.isLabelEnrolled(label), "stale enrollment is rolled back");
    SecureSession::connectionMutationHook = nullptr;

    const uint32_t fresh = session.connectionGeneration();
    check(session.enrollPeerLabelForConnection(fresh, label) == 0,
          "current epoch enrolls the label");
    check(session.isLabelEnrolled(label), "current epoch enrollment persists");

    // Re-pairing an already enrolled label: a stale epoch must restore the
    // existing entry instead of deleting it.
    SecureSession::connectionMutationHook = [](SecureSession* s) {
        s->bumpConnectionGeneration();
    };
    check(session.enrollPeerLabelForConnection(fresh, label) != 0,
          "epoch bump during re-pair rejects the stale update");
    check(session.isLabelEnrolled(label),
          "stale re-pair keeps the existing enrollment");
    SecureSession::connectionMutationHook = nullptr;
}

void testEnrollmentRollbackRestoresEvicted()
{
    host_prefs::resetAll();
    SecureSession session;
    const uint32_t generation = session.bumpConnectionGeneration();
    std::string labels[9];
    for (int i = 0; i < 9; i++) {
        labels[i] = std::string(31, '0') + static_cast<char>('a' + i);
    }
    for (int i = 0; i < 8; i++) {
        check(session.enrollPeerLabelForConnection(generation, labels[i].c_str()) == 0,
              "enroll label " + std::to_string(i));
    }

    // The table is full and the new label would evict labels[0]. If the
    // connection goes stale after the assignment, the snapshot must bring the
    // evicted entry back instead of leaving the table short one label.
    SecureSession::connectionMutationHook = [](SecureSession* s) {
        s->bumpConnectionGeneration();
    };
    check(session.enrollPeerLabelForConnection(generation, labels[8].c_str()) != 0,
          "epoch bump during full-table enrollment is rejected");
    SecureSession::connectionMutationHook = nullptr;
    check(!session.isLabelEnrolled(labels[8].c_str()),
          "rolled-back label is absent");
    for (int i = 0; i < 8; i++) {
        check(session.isLabelEnrolled(labels[i].c_str()),
              "evicted label " + std::to_string(i) + " is restored");
    }
}

void testDeferredPairingGenerationGate()
{
    host_prefs::resetAll();
    SecureSession session;
    check(!session.commitDeferredPairing(0),
          "stale epoch is rejected even when nothing is deferred");
    const uint32_t generation = session.bumpConnectionGeneration();
    check(session.commitDeferredPairing(generation),
          "current epoch with nothing deferred succeeds");
    check(!session.commitDeferredPairing(generation + 1),
          "non-current epoch is rejected even when nothing is deferred");
}

void testTouchEnrolledLabelLRU()
{
    host_prefs::resetAll();
    SecureSession session;
    const uint32_t generation = session.bumpConnectionGeneration();
    std::string labels[9];
    for (int i = 0; i < 9; i++) {
        labels[i] = std::string(31, '0') + static_cast<char>('a' + i);
    }
    for (int i = 0; i < 8; i++) {
        check(session.enrollPeerLabelForConnection(generation, labels[i].c_str()) == 0,
              "enroll label " + std::to_string(i));
    }
    session.touchEnrolledLabel(labels[0].c_str());
    check(session.enrollPeerLabelForConnection(generation, labels[8].c_str()) == 0,
          "ninth label enrolls by evicting");
    check(session.isLabelEnrolled(labels[0].c_str()),
          "touched label survives eviction");
    check(!session.isLabelEnrolled(labels[1].c_str()),
          "least-recently-used label is evicted");
}

}  // namespace

int main()
{
    testHkdfVector();
    testHkdfBlockBound();
    testHkdfFailurePaths();
    testConnectionGenerationRace();
    testConnectionMutationRace();
    testConnectionEnrollmentRollback();
    testEnrollmentRollbackRestoresEvicted();
    testDeferredPairingGenerationGate();
    testTouchEnrolledLabelLRU();

    if (failures != 0) {
        std::fprintf(stderr, "SecureSession: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("SecureSession: PASS (HKDF vector/failures, connection epoch race, enrollment rollback, LRU)");
    return 0;
}

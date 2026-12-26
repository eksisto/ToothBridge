// Host tests for SecureSession connection-epoch gating.
//
// Runs the real SecureSession.cpp and SlotManager.cpp against the host stubs
// (mbedTLS backed by OpenSSL, in-memory Preferences, no ESP-IDF). Covers:
//   * a handshake finishing after disconnect/reconnect cannot install its key
//   * stale enrollment rolls back to the exact prior slot table
//   * commitDeferredPairing() rejects a stale connection epoch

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
    std::puts("SecureSession: PASS (connection epoch race, enrollment rollback)");
    return 0;
}

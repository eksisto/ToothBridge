// Host test for SlotManager (docs/PQC.md "配对身份标签").
//
// Covers the LRU table behaviour that the migration must not regress, plus the
// v1 -> v2 label-table migration. Preferences is replaced by an in-memory
// stub (tools/host_tests/stubs/Preferences.h), so the real SlotManager.cpp
// runs natively with ASan + UBSan.

#include "SlotManager.h"

#include <Preferences.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int failures = 0;

#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, msg);       \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static std::string label(int n)
{
    std::string s(SlotManager::LABEL_LEN, '0');
    s[SlotManager::LABEL_LEN - 1] = static_cast<char>('0' + (n % 10));
    s[SlotManager::LABEL_LEN - 2] = static_cast<char>('0' + (n / 10) % 10);
    return s;
}

int main()
{
    // --- fresh device -----------------------------------------------------
    host_prefs::resetAll();
    {
        SlotManager m;
        m.load();
        CHECK(!m.tookLegacyLabelMigration(), "fresh load must not report migration");
        CHECK(m.findSlot(label(0).c_str()) == SlotManager::INVALID_SLOT,
              "fresh table has no labels");
    }

    // --- LRU order and slot allocation -----------------------------------
    host_prefs::resetAll();
    {
        SlotManager m;
        m.load();

        for (int i = 0; i < SlotManager::CAPACITY; i++) {
            char evicted[SlotManager::LABEL_LEN + 1] = {};
            uint8_t evictedSlot = SlotManager::INVALID_SLOT;
            bool isNew = false;
            const uint8_t slot = m.assign(label(i).c_str(), &isNew, evicted, &evictedSlot);
            CHECK(isNew, "each new label allocates a fresh entry");
            CHECK(slot == SlotManager::ATECC_SLOTS[i], "slot follows ATECC_SLOTS");
            CHECK(evicted[0] == '\0', "no eviction while free slots remain");
            CHECK(evictedSlot == SlotManager::INVALID_SLOT, "no evicted slot reported");
        }

        // findSlot() is read-only: it must not write NVS or change the LRU.
        const auto savedTable = host_prefs::store()["slotmgr"].values;
        CHECK(m.findSlot(label(0).c_str()) == 0, "findSlot finds the first label");
        CHECK(m.findSlot(label(99).c_str()) == SlotManager::INVALID_SLOT,
              "findSlot misses unknown labels");
        CHECK(host_prefs::store()["slotmgr"].values == savedTable,
              "findSlot does not touch NVS");

        // touch() is the authenticated path: it bumps the oldest entry, then a
        // ninth label evicts the second entry rather than the first.
        m.touch(label(0).c_str());
        CHECK(host_prefs::store()["slotmgr"].values != savedTable,
              "touch persists the updated LRU");
        m.touch(label(99).c_str());
        const auto afterTouch = host_prefs::store()["slotmgr"].values;
        m.touch(label(99).c_str());
        CHECK(host_prefs::store()["slotmgr"].values == afterTouch,
              "touching an unknown label does not write NVS");

        char evicted[SlotManager::LABEL_LEN + 1] = {};
        uint8_t evictedSlot = SlotManager::INVALID_SLOT;
        bool isNew = false;
        const uint8_t slot = m.assign(label(8).c_str(), &isNew, evicted, &evictedSlot);
        CHECK(isNew, "ninth label is new");
        CHECK(slot == 1, "ninth label reuses the evicted entry");
        CHECK(std::string(evicted) == label(1), "least-recently-used label is evicted");
        CHECK(evictedSlot == 1, "evicted physical slot is reported");
        CHECK(m.findSlot(label(1).c_str()) == SlotManager::INVALID_SLOT,
              "evicted label is gone");
        CHECK(m.findSlot(label(0).c_str()) == 0, "recently used label survives");

        // Re-assigning an existing label updates LRU without allocating.
        char noEvict[SlotManager::LABEL_LEN + 1] = {};
        uint8_t noEvictSlot = SlotManager::INVALID_SLOT;
        bool isNewAgain = true;
        CHECK(m.assign(label(0).c_str(), &isNewAgain, noEvict, &noEvictSlot) == 0,
              "existing label keeps its slot");
        CHECK(!isNewAgain, "existing label is not reported as new");
        CHECK(noEvict[0] == '\0', "existing label does not evict");

        // Freeing an entry leaves it available for the next allocation.
        m.remove(label(2).c_str());
        CHECK(m.findSlot(label(2).c_str()) == SlotManager::INVALID_SLOT,
              "removed label is gone");
        char freeEvict[SlotManager::LABEL_LEN + 1] = {};
        uint8_t freeEvictSlot = SlotManager::INVALID_SLOT;
        bool freeIsNew = false;
        CHECK(m.assign(label(9).c_str(), &freeIsNew, freeEvict, &freeEvictSlot) == 2,
              "freed entry is reused before eviction");
        CHECK(freeIsNew, "label after remove is new");
        CHECK(freeEvict[0] == '\0', "no eviction when a free entry exists");
    }

    // --- table round-trips across a reboot ---------------------------------
    {
        SlotManager m;
        m.load();
        CHECK(!m.tookLegacyLabelMigration(), "current-format table loads without migration");
        CHECK(m.findSlot(label(0).c_str()) == 0, "label 0 persisted");
        CHECK(m.findSlot(label(8).c_str()) == 1, "label 8 persisted");
        CHECK(m.findSlot(label(2).c_str()) == SlotManager::INVALID_SLOT,
              "removed label stays removed");
        CHECK(m.findSlot(label(9).c_str()) == 2, "label 9 persisted");
    }

    // --- a pending reservation is not handed to another label (PH-04) -----
    // computeSharedSecret() reserves a slot before the peer label is known;
    // another AUTH arriving in that window must not take the same entry, or
    // the deferred commit overwrites a live registration.
    host_prefs::resetAll();
    {
        SlotManager m;
        m.load();
        const uint8_t reserved = m.reserve();
        CHECK(reserved == SlotManager::ATECC_SLOTS[0], "first reservation takes slot 0");

        bool otherIsNew = false;
        const uint8_t other = m.assign(label(1).c_str(), &otherIsNew);
        CHECK(otherIsNew, "second label is new");
        CHECK(other != reserved, "assign skips the reserved entry");

        char evicted[SlotManager::LABEL_LEN + 1] = {};
        uint8_t evictedSlot = SlotManager::INVALID_SLOT;
        const uint8_t committed = m.commit(label(0).c_str(), evicted, &evictedSlot);
        CHECK(committed == reserved, "commit uses the reserved slot");
        CHECK(evicted[0] == '\0', "commit did not displace the other label");
        CHECK(m.findSlot(label(0).c_str()) == reserved, "committed label resolves");
        CHECK(m.findSlot(label(1).c_str()) == other, "concurrent label survives");
    }

    // --- a full table reports the committed slot as the evicted one -------
    // commitPeerKey() must not delete a key at that slot: it was written there
    // just before the commit. Pinning the SlotManager side keeps the guard in
    // SecureSession.cpp honest.
    host_prefs::resetAll();
    {
        SlotManager m;
        m.load();
        for (int i = 0; i < SlotManager::CAPACITY; i++) {
            m.assign(label(i).c_str());
        }
        const uint8_t reserved = m.reserve();
        char evicted[SlotManager::LABEL_LEN + 1] = {};
        uint8_t evictedSlot = SlotManager::INVALID_SLOT;
        const uint8_t committed = m.commit(label(9).c_str(), evicted, &evictedSlot);
        CHECK(committed == reserved, "commit keeps the reserved slot");
        CHECK(evictedSlot == committed,
              "full table reports the new slot as the evicted slot");
        CHECK(std::string(evicted) == label(0), "the LRU label is reported as evicted");
    }

    // --- v1 (pre-migration) table is dropped ------------------------------
    host_prefs::resetAll();
    {
        Preferences prefs;
        prefs.begin("slotmgr", false);
        // The old Entry was label[13] + uint8 + padding + uint32 = 20 bytes,
        // 8 entries = 160 bytes, and the namespace had no labelver key.
        std::vector<uint8_t> legacy(8 * 20, 0x5a);
        prefs.putBytes("entries", legacy.data(), legacy.size());
        prefs.putUInt("counter", 42);
        prefs.end();
    }
    {
        SlotManager m;
        m.load();
        CHECK(m.tookLegacyLabelMigration(), "pre-v2 table reports migration");
        CHECK(m.findSlot(label(0).c_str()) == SlotManager::INVALID_SLOT,
              "legacy labels are not addressable after migration");

        Preferences prefs;
        prefs.begin("slotmgr", true);
        CHECK(prefs.getUInt("labelver", 0) == SlotManager::LABEL_VERSION,
              "migration writes the current label version");
        CHECK(prefs.getBytesLength("entries") != 8 * 20,
              "legacy blob is replaced by the current layout");
        prefs.end();

        // The reset table still works for new pairings.
        bool isNew = false;
        CHECK(m.assign(label(0).c_str(), &isNew) == 0, "new label works after migration");
        CHECK(isNew, "label after migration is new");
    }

    // A second boot must not re-run the migration.
    {
        SlotManager m;
        m.load();
        CHECK(!m.tookLegacyLabelMigration(), "migration only runs once");
        CHECK(m.findSlot(label(0).c_str()) == 0, "post-migration label persists");
    }

    if (failures != 0) {
        std::fprintf(stderr, "slot manager: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("slot manager: PASS (LRU order, slot reuse, v1 table migration)");
    return 0;
}

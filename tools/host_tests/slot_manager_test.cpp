// Host test for SlotManager (PQC_PLAN.md batch 3).
//
// Covers the LRU table behaviour that the batch must not regress, plus the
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
        CHECK(m.lookup(label(0).c_str()) == SlotManager::INVALID_SLOT,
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

        // Touch the oldest entry, then add a ninth label: the new LRU is the
        // second entry, not the first.
        CHECK(m.lookup(label(0).c_str()) == 0, "lookup finds the first label");

        char evicted[SlotManager::LABEL_LEN + 1] = {};
        uint8_t evictedSlot = SlotManager::INVALID_SLOT;
        bool isNew = false;
        const uint8_t slot = m.assign(label(8).c_str(), &isNew, evicted, &evictedSlot);
        CHECK(isNew, "ninth label is new");
        CHECK(slot == 1, "ninth label reuses the evicted entry");
        CHECK(std::string(evicted) == label(1), "least-recently-used label is evicted");
        CHECK(evictedSlot == 1, "evicted physical slot is reported");
        CHECK(m.lookup(label(1).c_str()) == SlotManager::INVALID_SLOT,
              "evicted label is gone");
        CHECK(m.lookup(label(0).c_str()) == 0, "recently used label survives");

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
        CHECK(m.lookup(label(2).c_str()) == SlotManager::INVALID_SLOT,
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
        CHECK(m.lookup(label(0).c_str()) == 0, "label 0 persisted");
        CHECK(m.lookup(label(8).c_str()) == 1, "label 8 persisted");
        CHECK(m.lookup(label(2).c_str()) == SlotManager::INVALID_SLOT,
              "removed label stays removed");
        CHECK(m.lookup(label(9).c_str()) == 2, "label 9 persisted");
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
        CHECK(m.lookup(label(0).c_str()) == SlotManager::INVALID_SLOT,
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
        CHECK(m.lookup(label(0).c_str()) == 0, "post-migration label persists");
    }

    if (failures != 0) {
        std::fprintf(stderr, "slot manager: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("slot manager: PASS (LRU order, slot reuse, v1 table migration)");
    return 0;
}

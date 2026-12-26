#include "SlotManager.h"
#include <Preferences.h>
#include <string.h>
#include <esp_log.h>

static const char* TAG = "SLOTMGR";

constexpr uint8_t SlotManager::ATECC_SLOTS[SlotManager::CAPACITY];

SlotManager::SlotManager() : counter_(0), pending_idx_(-1), migrated_(false) {
    memset(entries_, 0, sizeof(entries_));
}

// Load slot mapping and LRU counter from NVS.
//
// The table carries a format version. A firmware upgrade that changes the
// label algorithm or the Entry layout must bump LABEL_VERSION: the old table
// is dropped instead of being misinterpreted. Old labels cannot be recomputed
// (the 48-bit legacy scheme is gone), so those transmitters have to re-pair.
void SlotManager::load() {
    memset(entries_, 0, sizeof(entries_));
    counter_ = 0;
    pending_idx_ = -1;
    migrated_ = false;

    Preferences prefs;
    prefs.begin("slotmgr", true);
    const uint32_t version = prefs.getUInt("labelver", 0);
    const uint32_t storedCounter = prefs.getUInt("counter", 0);
    const size_t n = prefs.getBytesLength("entries");
    Entry loaded[CAPACITY];
    bool haveCurrent = false;
    if (version == LABEL_VERSION && n == sizeof(loaded) &&
        prefs.getBytes("entries", loaded, sizeof(loaded)) == sizeof(loaded)) {
        memcpy(entries_, loaded, sizeof(entries_));
        counter_ = storedCounter;
        haveCurrent = true;
    }
    prefs.end();

    if (haveCurrent) return;

    // Anything else is either a pre-v2 table or a corrupt/partial write. Keep
    // the old bytes out of the live table; a fresh device simply has no table.
    if (n > 0) {
        migrated_ = true;
        ESP_LOGW(TAG, "Dropping %u-byte pre-v2 pairing table (now SHA-256/128 labels)",
                 (unsigned)n);
    } else {
        ESP_LOGD(TAG, "No stored pairing table; starting empty");
    }

    memset(entries_, 0, sizeof(entries_));
    counter_ = 0;
    save();  // rewrite in the current format so the next boot loads cleanly
}

void SlotManager::save() {
    Preferences prefs;
    prefs.begin("slotmgr", false);
    prefs.putUInt("labelver", LABEL_VERSION);
    prefs.putUInt("counter", counter_);
    prefs.putBytes("entries", entries_, sizeof(entries_));
    prefs.end();
}

// Returns ATECC slot index for label, -1 if not found.
int SlotManager::find_label(const char* label) const {
    for (int i = 0; i < CAPACITY; i++)
        if (entries_[i].label[0] != '\0' &&
            strncmp(entries_[i].label, label, LABEL_LEN) == 0)
            return i;
    return -1;
}

int SlotManager::find_free(int skip) const {
    for (int i = 0; i < CAPACITY; i++)
        if (i != skip && entries_[i].label[0] == '\0')
            return i;
    return -1;
}

int SlotManager::find_lru(int skip) const {
    int      best    = -1;
    uint32_t min_seq = UINT32_MAX;
    for (int i = 0; i < CAPACITY; i++)
        if (i != skip && entries_[i].label[0] != '\0' && entries_[i].seq < min_seq) {
            min_seq = entries_[i].seq;
            best    = i;
        }
    return best;
}

// Picks an entry index to use for a new label: free slot first, then LRU.
// skip = an index held by reserve() must not be handed out again (or a second
// label could claim the slot before the pending pairing is committed).
// Fills evicted_label_out / evicted_slot_out if an active entry is displaced.
int SlotManager::pick_slot_idx(char* evicted_label_out, uint8_t* evicted_slot_out,
                               int skip) {
    int i = find_free(skip);
    if (i >= 0) return i;

    i = find_lru(skip);
    if (i < 0) return -1;
    ESP_LOGW(TAG, "Evicting '%s' from ATECC slot %u", entries_[i].label, entries_[i].slot);
    if (evicted_label_out)
        strncpy(evicted_label_out, entries_[i].label, LABEL_LEN + 1);
    if (evicted_slot_out)
        *evicted_slot_out = entries_[i].slot;
    return i;
}

// Returns ATECC slot for label, INVALID_SLOT if not found. Read-only: no LRU
// update and no NVS write.
uint8_t SlotManager::findSlot(const char* label) const {
    if (label == nullptr) return INVALID_SLOT;
    int i = find_label(label);
    return i < 0 ? INVALID_SLOT : entries_[i].slot;
}

// Bumps LRU and persists after an authenticated session proved this label.
void SlotManager::touch(const char* label) {
    if (label == nullptr) return;
    int i = find_label(label);
    if (i < 0) return;
    entries_[i].seq = ++counter_;
    save();
}

uint8_t SlotManager::assign(const char* label, bool* out_is_new,
                            char* evicted_label_out, uint8_t* evicted_slot_out) {
    if (evicted_label_out) evicted_label_out[0] = '\0';
    if (evicted_slot_out) *evicted_slot_out = INVALID_SLOT;

    int i = find_label(label);
    if (i >= 0) {
        entries_[i].seq = ++counter_;
        save();
        if (out_is_new) *out_is_new = false;
        return entries_[i].slot;
    }

    i = pick_slot_idx(evicted_label_out, evicted_slot_out, pending_idx_);
    if (i < 0) return INVALID_SLOT;

    strncpy(entries_[i].label, label, LABEL_LEN);
    entries_[i].label[LABEL_LEN] = '\0';
    entries_[i].slot = ATECC_SLOTS[i];
    entries_[i].seq  = ++counter_;
    save();

    if (out_is_new) *out_is_new = true;
    return entries_[i].slot;
}

// Reserve a slot before the peer label is known (call at keypair generation time).
// The slot is held in RAM only — not persisted — until commit() or release() is called.
// Only one reservation can be active at a time; calling reserve() again returns the same slot
uint8_t SlotManager::reserve() {
    if (pending_idx_ >= 0)
        return ATECC_SLOTS[pending_idx_];  // idempotent

    int i = pick_slot_idx(nullptr);
    if (i < 0) return INVALID_SLOT;

    pending_idx_ = i;
    ESP_LOGD(TAG, "Reserved ATECC slot %u", ATECC_SLOTS[i]);
    return ATECC_SLOTS[i];
}

// Finalize a pending reservation with the now-known label. Persists to NVS.
// Returns the reserved slot, or INVALID_SLOT if no reservation is pending.
uint8_t SlotManager::commit(const char* label, char* evicted_label_out,
                            uint8_t* evicted_slot_out) {
    if (evicted_label_out) evicted_label_out[0] = '\0';
    if (evicted_slot_out) *evicted_slot_out = INVALID_SLOT;

    if (pending_idx_ < 0) {
        ESP_LOGW(TAG, "commit() called with no pending reservation");
        return INVALID_SLOT;
    }

    int i = pending_idx_;
    pending_idx_ = -1;

    // Capture the evicted label and slot now, before overwriting the entry
    if (entries_[i].label[0] != '\0') {
        if (evicted_label_out)
            strncpy(evicted_label_out, entries_[i].label, LABEL_LEN + 1);
        if (evicted_slot_out)
            *evicted_slot_out = entries_[i].slot;
    }

    strncpy(entries_[i].label, label, LABEL_LEN);
    entries_[i].label[LABEL_LEN] = '\0';
    entries_[i].slot = ATECC_SLOTS[i];
    entries_[i].seq  = ++counter_;
    save();

    ESP_LOGD(TAG, "Committed label='%s' to ATECC slot %u", label, entries_[i].slot);
    return entries_[i].slot;
}

// Cancel a pending reservation, freeing the slot. No NVS write.
void SlotManager::release() {
    if (pending_idx_ < 0) return;
    pending_idx_ = -1;
    ESP_LOGD(TAG, "Released pending reservation");
}

// Remove a label and free its slot. Persists to NVS.
void SlotManager::remove(const char* label) {
    int i = find_label(label);
    if (i >= 0) {
        memset(&entries_[i], 0, sizeof(Entry));
        save();
    }
}

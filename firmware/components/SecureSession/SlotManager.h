#pragma once
#include <stdint.h>

/// @brief LRU manager for mapping transmitter labels to ATECC608B key storage slots. 
/// @details Stores data in NVS and manages eviction of old entries when capacity is exceeded.
class SlotManager {
public:
    static constexpr uint8_t INVALID_SLOT = 0xFF;
    // 128-bit SHA-256 fingerprint, lowercase hex (docs/PQC.md "配对身份标签").
    // The previous 12-char legacy label is not addressable anymore.
    static constexpr uint8_t LABEL_LEN = 32;
    static constexpr uint8_t CAPACITY = 8;
    // Bumped when the stored Entry layout or the label algorithm changes.
    // Tables from an older version are dropped during load().
    static constexpr uint32_t LABEL_VERSION = 2;

    // Physical ATECC slot numbers usable for ECC key storage — adjust to match chip config
    static constexpr uint8_t ATECC_SLOTS[CAPACITY] = { 0, 1, 2, 3, 4, 5, 6, 7 };

    SlotManager();
    void load();
    void save();

    // True when load() dropped a pre-v2 label table. The caller must also
    // discard any key material that was addressed by those labels.
    bool tookLegacyLabelMigration() const { return migrated_; }

    // Returns ATECC slot for label, INVALID_SLOT if not found.
    // Read-only: does not update the LRU or write NVS, so pre-auth paths
    // (AUTH / CLIENT_IDENTITY) cannot cause flash wear or manipulate eviction.
    uint8_t findSlot(const char* label) const;

    // Records a successful authentication: bumps LRU and persists. Call only
    // after VERIFY or CLIENT_SIG verification has passed.
    void touch(const char* label);

    // Returns ATECC slot for label, allocating a free slot or evicting LRU.
    // out_is_new: set to true if a new slot was allocated (caller must call atcab_genkey)
    // evicted_label_out: if non-null, filled with the evicted label (LABEL_LEN+1 bytes) or '\0' if no eviction
    // evicted_slot_out: if non-null and an entry was evicted, receives its physical slot
    uint8_t assign(const char* label, bool* out_is_new = nullptr,
                   char* evicted_label_out = nullptr, uint8_t* evicted_slot_out = nullptr);

    // Reserve a slot before the peer label is known (call at keypair generation time).
    // The slot is held in RAM only — not persisted — until commit() or release() is called.
    // Only one reservation can be active at a time; calling reserve() again returns the same slot.
    uint8_t reserve();

    // Finalize a pending reservation with the now-known label. Persists to NVS.
    // Returns the reserved slot, or INVALID_SLOT if no reservation is pending.
    uint8_t commit(const char* label, char* evicted_label_out = nullptr,
                   uint8_t* evicted_slot_out = nullptr);

    // Cancel a pending reservation, freeing the slot. No NVS write.
    void release();

    void remove(const char* label);

private:
    struct Entry {
        char label[LABEL_LEN + 1];  // label[0] == '\0' means free
        uint8_t slot;
        uint32_t seq;
    };

    Entry entries_[CAPACITY];
    uint32_t counter_;
    int pending_idx_;  // index chosen by reserve(), or -1
    bool migrated_;    // load() dropped a pre-v2 table

    int find_label(const char* label) const;
    // skip: index held by reserve(); it must not be handed to another label.
    int find_free(int skip = -1) const;
    int find_lru(int skip = -1)  const;
    int pick_slot_idx(char* evicted_label_out, uint8_t* evicted_slot_out = nullptr,
                      int skip = -1);
};

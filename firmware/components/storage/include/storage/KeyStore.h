#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>

#include "storage/StorageCrypto.h"

namespace storage {

// Where the device master key comes from.
//
// The source is a build-time Kconfig choice (ToothBridge storage -> KeyStore).
// kNvsPlaintext is the development default. kEfuseHmac derives the master key
// from a 32-byte eFuse key whose purpose is HMAC_UP, so a flash dump yields no
// readable key material.
enum class KeyStoreSource {
  kNvsPlaintext = 0,
  kEfuseHmac = 1,
};

// NVS location of the stored key. Exposed because a factory reset or a
// provisioning tool has to name the same entry.
inline constexpr char kKeyStoreNvsNamespace[] = "storage";
inline constexpr char kKeyStoreNvsEntry[] = "masterkey";

// HMAC input that turns the eFuse key into the master key. The string is part
// of the on-device key hierarchy: changing it re-keys every volume.
inline constexpr char kMasterKeyHmacLabel[] = "ToothBridge storage master key v1";

// Outcome of ensureMasterKey().
//
// The values are separate on purpose:
//
//   kNoKey            nothing is stored yet, minting a key is safe
//   kReadFailed       the stored blob could not be read, a key may well exist
//   kCorrupt          an entry exists but is not a master key this build accepts
//   kWriteFailed      the key did not reach NVS, so it is not handed out
//   kHmacUnavailable  the eFuse HMAC block is empty, unreadable, or not HMAC_UP
//   kNoEntropy        the RNG or HMAC produced an unusable key
//   kInvalidArgument  the caller passed a null buffer
//
// Collapsing kReadFailed into kNoKey is how a transient NVS read error turns
// into a fresh master key, and a fresh master key makes every existing volume
// permanently undecryptable.
enum class KeyStoreStatus {
  kOk,
  kNoKey,
  kReadFailed,
  kCorrupt,
  kWriteFailed,
  kHmacUnavailable,
  kNoEntropy,
  kInvalidArgument,
};

// Stable text for logs, tests and error strings.
const char* KeyStoreStatusName(KeyStoreStatus status);

// Fills len bytes from the build's RNG (toothRngFill()). Returns false on
// failure; the caller must not use the buffer then.
bool FillRandom(void* out, size_t len);

// Reads or creates the one device master key.
//
// The master key is the root of the key hierarchy: a volume's wrapped key is
// opened with KEK = HKDF-SHA256(master_key, salt, ...), so losing the master key
// loses every volume on the device. This class therefore never generates a key
// to recover from an error it did not diagnose, and never hands out a key that
// did not survive a read-back from NVS.
//
// "Generate exactly once" is enforced by a process-wide lock that covers the
// whole read-generate-cache sequence, not by a per-object one: two instances
// that both find an empty NVS would otherwise mint two keys and leave whichever
// landed last in NVS. The lock is shared, so a second instance is a wasted NVS
// read and a second copy of the key in RAM, never a second key.
//
// With kNvsPlaintext the key sits in NVS in the clear. That protects a stolen
// card, which carries no usable key, but not a stolen device: dumping the flash
// yields the master key. The warning is printed when the key is generated,
// which happens once per device because the key is cached in NVS and in this
// instance. With kEfuseHmac the key never leaves the eFuse peripheral, and the
// derived master key is recomputed on every boot instead of being stored.
class KeyStore {
 public:
  // On-medium form of the stored blob:
  //
  //   offset 0   4   magic "TBMK"
  //   offset 4   2   version, little endian
  //   offset 6   2   key bytes, little endian
  //   offset 8  32   the key
  //
  // The magic and version keep a blob written by a future format, or by an
  // unrelated tool, from being mistaken for a key. NVS checksums each entry, so
  // there is no second checksum here.
  static constexpr uint8_t kBlobMagic[4] = {'T', 'B', 'M', 'K'};
  static constexpr uint16_t kBlobVersion = 1;
  static constexpr size_t kBlobKeyOffset = 8;
  static constexpr size_t kBlobBytes = kBlobKeyOffset + kMasterKeyBytes;

  KeyStore() = default;
  ~KeyStore();
  KeyStore(const KeyStore&) = delete;
  KeyStore& operator=(const KeyStore&) = delete;

  // Process-wide instance. Every volume asking for the key shares one copy.
  //
  // Callers should use this rather than a local instance: a local instance is
  // correct, but it pays another NVS read and keeps another copy of the master
  // key in RAM, and `generated()` is only ever true on the instance that minted
  // the key.
  static KeyStore& instance();

  // Returns the master key, generating and storing one when none exists.
  // `out` is zeroed unless this returns kOk.
  //
  // This is the only accessor on purpose. A "load without generating" variant
  // cannot tell a missing NVS namespace from an unreadable NVS, because NVS
  // answers both with ESP_ERR_NVS_NOT_FOUND, and a caller would have no safe
  // action to take on the ambiguous answer. Here the ambiguity is resolved the
  // only safe way: an unreadable entry is an error, never a fresh device.
  KeyStoreStatus ensureMasterKey(uint8_t out[kMasterKeyBytes]);

  // The source this build was compiled with. A runtime query rather than a
  // header constant so the Kconfig choice stays private to the component's
  // sources and a consumer cannot disagree with the compiled path.
  KeyStoreSource source() const;

  // True when this instance minted the key it currently holds.
  bool generated() const;

  // True when a key is cached, so the next call does not touch NVS.
  bool hasKey() const;

  // Drops the cached key and the generated flag. The next call reads NVS again.
  void clear();

#ifdef STORAGE_KEYSTORE_TEST_HOOKS
  using RandomFiller = bool (*)(void* out, size_t len);

  // Test hook: replaces the RNG. Refused once this instance has a key cached,
  // so a test cannot swap the entropy source out from under a key it already
  // trusts.
  //
  // Compiled out unless the build defines STORAGE_KEYSTORE_TEST_HOOKS. The
  // filler is process-wide (FillRandom() is a free function), so in a
  // production image an always-present hook would let any code that runs before
  // the first ensureMasterKey() pin the device master key to a known value.
  bool setRandomFillerForTest(RandomFiller filler);
#endif

 private:
  // The one lock "generate exactly once" depends on. Private so the global does
  // not leak into the public namespace.
  static std::mutex& mutex();

  KeyStoreStatus readLocked(uint8_t key_out[kMasterKeyBytes]);
  KeyStoreStatus deriveFromEfuseLocked(uint8_t key_out[kMasterKeyBytes]);
  KeyStoreStatus generateLocked(uint8_t key_out[kMasterKeyBytes]);
  void cacheLocked(const uint8_t key[kMasterKeyBytes]);

  uint8_t key_[kMasterKeyBytes] = {};
  bool loaded_ = false;
  bool generated_ = false;
};

}  // namespace storage

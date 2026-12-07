#include "storage/KeyStore.h"

#include <cstring>

#include <Preferences.h>
#include <esp_log.h>
#include <esp_random.h>

namespace storage {
namespace {

const char* TAG = "STORAGE_KEY";

void defaultFiller(void* out, size_t len)
{
  esp_fill_random(out, len);
}

// Replaced by setRandomFillerForTest(). File scope rather than a member because
// FillRandom() is a free function, and process-wide because there is one RNG.
#ifdef STORAGE_KEYSTORE_TEST_HOOKS
KeyStore::RandomFiller g_filler = defaultFiller;
#endif

}  // namespace

const char* KeyStoreStatusName(KeyStoreStatus status)
{
  switch (status) {
    case KeyStoreStatus::kOk:
      return "ok";
    case KeyStoreStatus::kNoKey:
      return "no key stored";
    case KeyStoreStatus::kReadFailed:
      return "nvs read failed";
    case KeyStoreStatus::kCorrupt:
      return "stored key is not a master key";
    case KeyStoreStatus::kWriteFailed:
      return "nvs write failed";
    case KeyStoreStatus::kNoEntropy:
      return "entropy source returned an unusable key";
    case KeyStoreStatus::kInvalidArgument:
      return "invalid argument";
  }
  return "unknown";
}

void FillRandom(void* out, size_t len)
{
#ifdef STORAGE_KEYSTORE_TEST_HOOKS
  // g_filler is replaced only under the store lock (see
  // setRandomFillerForTest), so this read is not racing a swap in practice.
  g_filler(out, len);
#else
  defaultFiller(out, len);
#endif
}

std::mutex& KeyStore::mutex()
{
  // One lock for every instance. The sequence it protects - read NVS, generate
  // if empty, write, read back, cache - is only "generate exactly once" if it
  // is serialized across instances, not just within one.
  static std::mutex instance_mutex;
  return instance_mutex;
}

KeyStore::~KeyStore()
{
  clear();
}

KeyStore& KeyStore::instance()
{
  static KeyStore store;
  return store;
}

#ifdef STORAGE_KEYSTORE_TEST_HOOKS
bool KeyStore::setRandomFillerForTest(RandomFiller filler)
{
  std::lock_guard<std::mutex> lock(mutex());
  if (loaded_) {
    return false;
  }
  g_filler = filler != nullptr ? filler : defaultFiller;
  return true;
}
#endif

bool KeyStore::generated() const
{
  std::lock_guard<std::mutex> lock(mutex());
  return generated_;
}

bool KeyStore::hasKey() const
{
  std::lock_guard<std::mutex> lock(mutex());
  return loaded_;
}

void KeyStore::clear()
{
  std::lock_guard<std::mutex> lock(mutex());
  secureZero(key_, sizeof(key_));
  loaded_ = false;
  generated_ = false;
}

KeyStoreStatus KeyStore::ensureMasterKey(uint8_t out[kMasterKeyBytes])
{
  if (out == nullptr) {
    return KeyStoreStatus::kInvalidArgument;
  }
  std::lock_guard<std::mutex> lock(mutex());
  secureZero(out, kMasterKeyBytes);

  if (loaded_) {
    std::memcpy(out, key_, kMasterKeyBytes);
    return KeyStoreStatus::kOk;
  }

  uint8_t key[kMasterKeyBytes] = {};
  KeyStoreStatus status = readLocked(key);
  if (status == KeyStoreStatus::kNoKey) {
    status = generateLocked(key);
  }
  if (status != KeyStoreStatus::kOk) {
    secureZero(key, sizeof(key));
    return status;
  }

  cacheLocked(key);
  std::memcpy(out, key, kMasterKeyBytes);
  secureZero(key, sizeof(key));
  return KeyStoreStatus::kOk;
}

KeyStoreStatus KeyStore::readLocked(uint8_t key_out[kMasterKeyBytes])
{
  uint8_t blob[kBlobBytes] = {};
  size_t written = 0;
  bool present = false;

  {
    Preferences prefs;
    if (!prefs.begin(kKeyStoreNvsNamespace, /*readOnly=*/true)) {
      // NVS reports ESP_ERR_NVS_NOT_FOUND both for a namespace that was never
      // created and for a partition it cannot open. The two cases differ in
      // what the next step may do: a pristine partition means "generate", an
      // unreadable one means "stop, the user's key is probably still there".
      //
      // Opening the namespace for writing tells them apart, because creating
      // an absent namespace succeeds while a broken NVS still fails. The probe
      // does write the namespace entry itself (NVS creates it on open), so it
      // is not read-only - but it never writes the key, which is what matters:
      // generateLocked() only runs after this function answered kNoKey.
      if (prefs.begin(kKeyStoreNvsNamespace, /*readOnly=*/false)) {
        prefs.end();
        secureZero(blob, sizeof(blob));
        return KeyStoreStatus::kNoKey;
      }
      ESP_LOGE(TAG, "cannot open NVS namespace '%s'", kKeyStoreNvsNamespace);
      secureZero(blob, sizeof(blob));
      return KeyStoreStatus::kReadFailed;
    }

    present = prefs.isKey(kKeyStoreNvsEntry);
    if (present) {
      written = prefs.getBytes(kKeyStoreNvsEntry, blob, sizeof(blob));
    }
    prefs.end();
  }

  if (!present) {
    // A namespace with no key entry, e.g. a factory reset that cleared it.
    // Nothing to protect yet, so generating is safe.
    secureZero(blob, sizeof(blob));
    return KeyStoreStatus::kNoKey;
  }
  if (written != kBlobBytes) {
    // The entry exists but did not come back whole. This is a data problem, not
    // a first boot: reporting kNoKey here would overwrite the only copy of a
    // master key that may still be recoverable by other means.
    ESP_LOGE(TAG, "master key blob is %u bytes, expected %u", (unsigned)written,
             (unsigned)kBlobBytes);
    secureZero(blob, sizeof(blob));
    return KeyStoreStatus::kReadFailed;
  }

  const uint16_t version =
      static_cast<uint16_t>(blob[4] | (static_cast<uint16_t>(blob[5]) << 8));
  const uint16_t key_bytes =
      static_cast<uint16_t>(blob[6] | (static_cast<uint16_t>(blob[7]) << 8));
  const bool magic_ok = std::memcmp(blob, kBlobMagic, sizeof(kBlobMagic)) == 0;

  if (!magic_ok || version != kBlobVersion || key_bytes != kMasterKeyBytes) {
    ESP_LOGE(TAG, "master key blob rejected: magic %s, version %u, key bytes %u",
             magic_ok ? "ok" : "mismatch", (unsigned)version,
             (unsigned)key_bytes);
    secureZero(blob, sizeof(blob));
    return KeyStoreStatus::kCorrupt;
  }

  std::memcpy(key_out, blob + kBlobKeyOffset, kMasterKeyBytes);
  secureZero(blob, sizeof(blob));
  return KeyStoreStatus::kOk;
}

KeyStoreStatus KeyStore::generateLocked(uint8_t key_out[kMasterKeyBytes])
{
  uint8_t key[kMasterKeyBytes] = {};
  FillRandom(key, sizeof(key));

  // All-zero output means the RNG is not seeded or not wired up. Storing that
  // key would give every device the same KEK, so every card written by one
  // device would open on any other.
  bool all_zero = true;
  for (size_t i = 0; i < sizeof(key); i++) {
    if (key[i] != 0) {
      all_zero = false;
      break;
    }
  }
  if (all_zero) {
    ESP_LOGE(TAG, "refusing to store an all-zero master key; RNG not ready");
    secureZero(key, sizeof(key));
    return KeyStoreStatus::kNoEntropy;
  }

  uint8_t blob[kBlobBytes] = {};
  std::memcpy(blob, kBlobMagic, sizeof(kBlobMagic));
  blob[4] = static_cast<uint8_t>(kBlobVersion & 0xFF);
  blob[5] = static_cast<uint8_t>(kBlobVersion >> 8);
  blob[6] = static_cast<uint8_t>(kMasterKeyBytes & 0xFF);
  blob[7] = static_cast<uint8_t>(kMasterKeyBytes >> 8);
  std::memcpy(blob + kBlobKeyOffset, key, kMasterKeyBytes);

  size_t stored = 0;
  {
    Preferences prefs;
    if (!prefs.begin(kKeyStoreNvsNamespace, /*readOnly=*/false)) {
      ESP_LOGE(TAG, "cannot open NVS namespace '%s' for writing",
               kKeyStoreNvsNamespace);
      secureZero(key, sizeof(key));
      secureZero(blob, sizeof(blob));
      return KeyStoreStatus::kWriteFailed;
    }
    stored = prefs.putBytes(kKeyStoreNvsEntry, blob, kBlobBytes);
    prefs.end();
  }
  secureZero(blob, sizeof(blob));

  if (stored != kBlobBytes) {
    ESP_LOGE(TAG, "failed to store the master key in NVS");
    secureZero(key, sizeof(key));
    return KeyStoreStatus::kWriteFailed;
  }

  // Read the blob back instead of trusting putBytes: a write that reported
  // success but did not land would otherwise hand out a key that no longer
  // exists after the next reboot, and the volume written with it would be
  // unreadable.
  uint8_t check[kMasterKeyBytes] = {};
  if (readLocked(check) != KeyStoreStatus::kOk ||
      std::memcmp(check, key, kMasterKeyBytes) != 0) {
    ESP_LOGE(TAG, "master key did not survive the write-back read");
    secureZero(check, sizeof(check));
    secureZero(key, sizeof(key));
    return KeyStoreStatus::kWriteFailed;
  }
  secureZero(check, sizeof(check));

  // Only now is the key durable, so this is the only place `generated_` is set.
  generated_ = true;

  ESP_LOGW(TAG, "generated a device master key and stored it in NVS in plaintext");
  ESP_LOGW(TAG, "protects a stolen card, not a stolen device: a flash dump yields it");
  ESP_LOGW(TAG, "enable NVS encryption or an eFuse HMAC key before deployment;");
  ESP_LOGW(TAG, "doing it later makes every existing volume unreadable");

  std::memcpy(key_out, key, kMasterKeyBytes);
  secureZero(key, sizeof(key));
  return KeyStoreStatus::kOk;
}

void KeyStore::cacheLocked(const uint8_t key[kMasterKeyBytes])
{
  std::memcpy(key_, key, kMasterKeyBytes);
  loaded_ = true;
}

}  // namespace storage

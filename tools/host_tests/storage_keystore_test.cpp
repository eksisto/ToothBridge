// Host tests for KeyStore: the device master key that unwraps every volume key.
//
// Runs the real firmware source against the in-memory Preferences stub, so the
// rules that protect the root of the key hierarchy - "generate once", "a read
// failure is not a fresh device", "never hand out a key that did not survive a
// read-back" - are checked without an ESP32.
//
// docs/SD_STORAGE_PLAN.md 5.8 defines the
// behaviour.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "Preferences.h"
#include "storage/CryptoVectors.h"
#include "storage/KeyStore.h"
#include "storage/VolumeHeader.h"
#include "storage_crypto_openssl.h"
#include "storage_fake_device.h"

namespace {

int failures = 0;
const char* test_name = "";

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "FAIL [%s] %s:%d: %s\n", test_name, __FILE__,     \
                   __LINE__, #cond);                                         \
      failures++;                                                            \
    }                                                                        \
  } while (0)

#define RUN(fn)                                                              \
  do {                                                                       \
    test_name = #fn;                                                         \
    fn();                                                                    \
  } while (0)

using storage::KeyStore;
using storage::KeyStoreStatus;

constexpr size_t kKeyBytes = storage::kMasterKeyBytes;

// Deterministic filler: byte i of the key is seed + i. A fixture that wants a
// different key changes the seed, which keeps "two devices differ" obvious in
// the assertion instead of hiding inside a random comparison.
uint8_t g_seed = 0x40;
bool seededFiller(void* out, size_t len)
{
  auto* p = static_cast<uint8_t*>(out);
  for (size_t i = 0; i < len; i++) {
    p[i] = static_cast<uint8_t>(g_seed + i);
  }
  return true;
}

bool zeroFiller(void* out, size_t len)
{
  std::memset(out, 0, len);
  return true;
}

bool failingFiller(void*, size_t)
{
  return false;
}

// Counts how often the RNG was asked for a key. Generation is the only caller,
// so this measures "how many master keys were minted" directly.
std::atomic<int> g_filler_calls{0};
bool countingFiller(void* out, size_t len)
{
  g_filler_calls++;
  return seededFiller(out, len);
}

// Holds the first caller inside the RNG for a moment to see whether a second one
// shows up. A correct implementation serializes generation, so the second entry
// never happens and this waits out its short timeout; a per-object lock lets both
// callers in, and they immediately release each other and mint two keys. That
// makes the two-instance test fail deterministically instead of depending on how
// the scheduler happened to interleave a sub-millisecond window.
class RendezvousFiller {
 public:
  bool operator()(void* out, size_t len)
  {
    seededFiller(out, len);
    const int arrived = calls_.fetch_add(1) + 1;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (arrived > 1) {
        cv_.notify_all();
        return true;
      }
      cv_.wait_for(lock, std::chrono::milliseconds(150),
                   [this] { return calls_.load() > 1; });
    }
    return true;
  }

  int calls() const { return calls_.load(); }

 private:
  std::atomic<int> calls_{0};
  std::mutex mutex_;
  std::condition_variable cv_;
};

// Only one rendezvous may be installed at a time, and the filler is a plain
// function pointer, so the active run is reached through a file-scope pointer.
RendezvousFiller* g_rendezvous = nullptr;
bool rendezvousFiller(void* out, size_t len)
{
  return (*g_rendezvous)(out, len);
}

// Every test starts from an empty NVS and a cold KeyStore, which is what a
// freshly flashed device looks like.
struct Fixture {
  Fixture()
  {
    host_prefs::resetAll();
    store.clear();
    g_seed = 0x40;
    store.setRandomFillerForTest(seededFiller);
  }
  ~Fixture() { host_prefs::resetAll(); }

  KeyStore store;
  uint8_t key[kKeyBytes] = {};
};

bool allZero(const uint8_t* buf, size_t len)
{
  for (size_t i = 0; i < len; i++) {
    if (buf[i] != 0) {
      return false;
    }
  }
  return true;
}

bool keyIsSeeded(const uint8_t* key, uint8_t seed)
{
  for (size_t i = 0; i < kKeyBytes; i++) {
    if (key[i] != static_cast<uint8_t>(seed + i)) {
      return false;
    }
  }
  return true;
}

void testFirstBootGeneratesAndStores()
{
  Fixture f;
  CHECK(!f.store.hasKey());

  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);
  CHECK(f.store.generated());
  CHECK(f.store.hasKey());
  CHECK(keyIsSeeded(f.key, g_seed));

  // The key reached NVS, not just the cache: a fresh instance on the next
  // boot has to find the same bytes.
  KeyStore next_boot;
  uint8_t reloaded[kKeyBytes] = {};
  CHECK(next_boot.ensureMasterKey(reloaded) == KeyStoreStatus::kOk);
  CHECK(std::memcmp(reloaded, f.key, kKeyBytes) == 0);

  // "Only once" means the second boot did not mint anything.
  CHECK(!next_boot.generated());
  CHECK(host_prefs::store().count(storage::kKeyStoreNvsNamespace) == 1);
  CHECK(host_prefs::store()[storage::kKeyStoreNvsNamespace]
            .values.count(storage::kKeyStoreNvsEntry) == 1);
}

void testSecondCallIsServedFromCache()
{
  Fixture f;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);

  // Change the entropy source behind the store's back: if the second call
  // generated a new key this would return different bytes.
  g_seed = 0x99;
  uint8_t again[kKeyBytes] = {};
  CHECK(f.store.ensureMasterKey(again) == KeyStoreStatus::kOk);
  CHECK(std::memcmp(again, f.key, kKeyBytes) == 0);
  CHECK(!keyIsSeeded(again, 0x99));

  // A cold instance that finds the stored key must not mint one either, even
  // though its own cache is empty.
  KeyStore next_boot;
  uint8_t from_nvs[kKeyBytes] = {};
  CHECK(next_boot.ensureMasterKey(from_nvs) == KeyStoreStatus::kOk);
  CHECK(std::memcmp(from_nvs, f.key, kKeyBytes) == 0);
  CHECK(!next_boot.generated());
}

// A pristine partition: the namespace does not exist yet. NVS answers both this
// and "cannot open NVS" with NOT_FOUND on a read-only open, so KeyStore has to
// probe with a writable open. The probe must not store anything, so the key
// entry appears only because generateLocked() wrote it.
void testFirstBootIsReportedAsOkNotNoKey()
{
  Fixture f;
  CHECK(host_prefs::store().empty());

  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);
  CHECK(f.store.generated());
  CHECK(keyIsSeeded(f.key, g_seed));
}

// The distinction docs/SD_STORAGE_PLAN.md 5.8 calls out: an NVS read that
// fails must not be answered with a new key, because the old one is probably
// still there and every volume on the device is wrapped with it.
void testUnreadableNvsIsNotAFreshDevice()
{
  Fixture f;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);

  uint8_t original[kKeyBytes] = {};
  std::memcpy(original, f.key, kKeyBytes);

  // Next boot: NVS cannot be opened at all.
  KeyStore next_boot;
  host_prefs::broken() = true;
  g_seed = 0x99;
  CHECK(next_boot.ensureMasterKey(f.key) == KeyStoreStatus::kReadFailed);
  CHECK(allZero(f.key, kKeyBytes));
  CHECK(!next_boot.hasKey());
  CHECK(!next_boot.generated());

  // The stored key is untouched: the next successful open still sees the
  // original, not the one the failed attempt would have generated.
  host_prefs::broken() = false;
  KeyStore third_boot;
  uint8_t reloaded[kKeyBytes] = {};
  CHECK(third_boot.ensureMasterKey(reloaded) == KeyStoreStatus::kOk);
  CHECK(std::memcmp(reloaded, original, kKeyBytes) == 0);
  CHECK(!third_boot.generated());
}

void testShortBlobIsAnErrorNotANewDevice()
{
  Fixture f;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);

  // A namespace whose key entry is truncated: NVS lost a blob, or something
  // else wrote to the entry. Either way this is a data problem, not a first
  // boot. Reporting kNoKey would overwrite the surviving fragment, and that
  // fragment may be all a recovery attempt has to work with.
  auto& values = host_prefs::store()[storage::kKeyStoreNvsNamespace].values;
  values[storage::kKeyStoreNvsEntry].resize(20);

  KeyStore next_boot;
  CHECK(next_boot.ensureMasterKey(f.key) == KeyStoreStatus::kReadFailed);
  CHECK(allZero(f.key, kKeyBytes));
  CHECK(!next_boot.hasKey());
  CHECK(!next_boot.generated());

  // Retried, and still not overwritten.
  KeyStore third_boot;
  CHECK(third_boot.ensureMasterKey(f.key) == KeyStoreStatus::kReadFailed);
  CHECK(values[storage::kKeyStoreNvsEntry].size() == 20);
}

void testForeignBlobIsRejected()
{
  Fixture f;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);

  // Right length, wrong magic: another tool's entry, or a future format.
  auto& blob =
      host_prefs::store()[storage::kKeyStoreNvsNamespace].values[
          storage::kKeyStoreNvsEntry];
  blob[0] = 'X';

  KeyStore next_boot;
  CHECK(next_boot.ensureMasterKey(f.key) == KeyStoreStatus::kCorrupt);
  CHECK(!next_boot.generated());

  // Wrong version with a valid magic is rejected too.
  blob[0] = storage::KeyStore::kBlobMagic[0];
  blob[4] = static_cast<uint8_t>(storage::KeyStore::kBlobVersion + 1);
  KeyStore third_boot;
  CHECK(third_boot.ensureMasterKey(f.key) == KeyStoreStatus::kCorrupt);
}

void testStoredKeyIsNotAllZero()
{
  Fixture f;
  // An RNG that is not seeded returns zeros. Storing that would give every
  // device the same KEK, so generation has to fail instead.
  f.store.setRandomFillerForTest(zeroFiller);
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kNoEntropy);
  CHECK(allZero(f.key, kKeyBytes));
  CHECK(!f.store.generated());
  CHECK(!host_prefs::store().count(storage::kKeyStoreNvsNamespace) ||
        host_prefs::store()[storage::kKeyStoreNvsNamespace]
                .values.count(storage::kKeyStoreNvsEntry) == 0);
}

void testRngFailureDoesNotStoreKey()
{
  Fixture f;
  // A failing toothRngFill() must stop generation before NVS is touched.
  CHECK(f.store.setRandomFillerForTest(failingFiller));
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kNoEntropy);
  CHECK(allZero(f.key, kKeyBytes));
  CHECK(!f.store.hasKey());
  CHECK(!f.store.generated());
  CHECK(!host_prefs::store().count(storage::kKeyStoreNvsNamespace) ||
        host_prefs::store()[storage::kKeyStoreNvsNamespace]
                .values.count(storage::kKeyStoreNvsEntry) == 0);
}

// The namespace exists, the write is refused. The key exists only in a local
// variable at that point, so the caller must get an error rather than a key that
// will not be there after the next reboot.
void testRefusedWriteDoesNotProduceAKey()
{
  Fixture f;
  host_prefs::writeBlocked() = true;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kWriteFailed);
  CHECK(allZero(f.key, kKeyBytes));
  CHECK(!f.store.hasKey());
  CHECK(!f.store.generated());

  // A retry once NVS accepts writes works and the key is durable.
  host_prefs::writeBlocked() = false;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);
  CHECK(f.store.generated());
  KeyStore next_boot;
  uint8_t reloaded[kKeyBytes] = {};
  CHECK(next_boot.ensureMasterKey(reloaded) == KeyStoreStatus::kOk);
  CHECK(std::memcmp(reloaded, f.key, kKeyBytes) == 0);
}

// A write that reports success but does not land. The read-back is the only
// thing that catches this; without it the caller would get a key that is gone
// after the next reboot, and every volume wrapped with it would be lost.
void testWriteThatDoesNotLandIsRejected()
{
  Fixture f;
  host_prefs::writeDropped() = true;

  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kWriteFailed);
  CHECK(allZero(f.key, kKeyBytes));
  CHECK(!f.store.hasKey());
  CHECK(!f.store.generated());
  CHECK(host_prefs::store()[storage::kKeyStoreNvsNamespace]
            .values.count(storage::kKeyStoreNvsEntry) == 0);

  // Once writes land again the store recovers and the key is durable.
  host_prefs::writeDropped() = false;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);
  KeyStore next_boot;
  uint8_t reloaded[kKeyBytes] = {};
  CHECK(next_boot.ensureMasterKey(reloaded) == KeyStoreStatus::kOk);
  CHECK(std::memcmp(reloaded, f.key, kKeyBytes) == 0);
}

// A read-only NVS partition with an existing, empty namespace: the read-only
// open succeeds, there is no key yet, and the write is refused. Nothing may be
// handed out, and the next boot on a writable partition still generates exactly
// one key.
void testReadOnlyNvsPartitionFailsClosed()
{
  Fixture f;
  // The namespace exists (a factory reset cleared the entry) but the partition
  // itself refuses write opens.
  host_prefs::store()[storage::kKeyStoreNvsNamespace];
  host_prefs::readOnlyNvs() = true;

  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kWriteFailed);
  CHECK(allZero(f.key, kKeyBytes));
  CHECK(!f.store.hasKey());
  CHECK(!f.store.generated());
  CHECK(host_prefs::store()[storage::kKeyStoreNvsNamespace]
            .values.count(storage::kKeyStoreNvsEntry) == 0);

  host_prefs::readOnlyNvs() = false;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);
  CHECK(f.store.generated());
}

// A null buffer is a caller bug, not an NVS read failure. Returning kReadFailed
// would make a log line, or a retry policy keyed on that status, lie.
void testNullBufferIsAnArgumentError()
{
  Fixture f;
  CHECK(f.store.ensureMasterKey(nullptr) == KeyStoreStatus::kInvalidArgument);
  CHECK(!f.store.hasKey());
  CHECK(!f.store.generated());
  // The store still works afterwards.
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);
}

void testGeneratedKeyOpensAVolume()
{
  Fixture f;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);

  // The point of the master key: a volume header written with it unwraps with
  // it, and a second device cannot open the volume. Uses a fake backend so no
  // storage medium is involved.
  storage::test::FakeBlockDevice dev(128);
  storage::host::OpenSslKeyWrapper wrapper(f.key);
  storage::VolumeHeaderStore headers(&dev, &wrapper);

  storage::HeaderSecrets secrets;
  std::memcpy(secrets.volume_key, storage::vectors::kVolumeKey,
              sizeof(secrets.volume_key));
  std::memcpy(secrets.volume_id, storage::vectors::kVolumeId,
              sizeof(secrets.volume_id));
  std::memcpy(secrets.hkdf_salt, storage::vectors::kHkdfSalt,
              sizeof(secrets.hkdf_salt));
  const storage::VolumeGeometry geometry{storage::VolumeSectors(128), 0};
  CHECK(headers.store(secrets, geometry, 0));

  storage::VolumeHeader header;
  CHECK(headers.load(&header) == storage::HeaderLoad::kOk);

  uint8_t unwrapped[storage::kXtsKeyBytes] = {};
  CHECK(storage::UnwrapVolumeKey(header, wrapper, unwrapped));
  CHECK(std::memcmp(unwrapped, secrets.volume_key, sizeof(unwrapped)) == 0);

  // Another device: the same NVS layout, a different master key.
  KeyStore other_device;
  host_prefs::resetAll();
  g_seed = 0x80;
  uint8_t other_key[kKeyBytes] = {};
  CHECK(other_device.ensureMasterKey(other_key) == KeyStoreStatus::kOk);
  CHECK(std::memcmp(other_key, f.key, kKeyBytes) != 0);

  storage::host::OpenSslKeyWrapper other_wrapper(other_key);
  CHECK(!storage::UnwrapVolumeKey(header, other_wrapper, unwrapped));
}

// StorageManager will ask for the key while mounting, and nothing guarantees it
// is one task. Two threads that both find an empty NVS must still produce one
// key: two keys mean whichever write landed last is the one the volumes were
// not wrapped with.
void testConcurrentCallsGenerateOnce()
{
  Fixture f;
  g_filler_calls = 0;
  f.store.setRandomFillerForTest(countingFiller);

  constexpr int kThreads = 4;
  std::vector<uint8_t> keys(kThreads * kKeyBytes, 0);
  std::atomic<int> failures_seen{0};

  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int i = 0; i < kThreads; i++) {
    threads.emplace_back([&, i]() {
      uint8_t key[kKeyBytes] = {};
      if (f.store.ensureMasterKey(key) != KeyStoreStatus::kOk) {
        failures_seen++;
        return;
      }
      std::memcpy(keys.data() + i * kKeyBytes, key, kKeyBytes);
    });
  }
  for (auto& t : threads) {
    t.join();
  }

  CHECK(failures_seen == 0);
  CHECK(g_filler_calls == 1);
  for (int i = 1; i < kThreads; i++) {
    CHECK(std::memcmp(keys.data(), keys.data() + i * kKeyBytes, kKeyBytes) == 0);
  }
  CHECK(f.store.generated());
}

// The sharper version of the test above: two *different* instances, each with
// its own cache, both finding an empty NVS. "Generate exactly once" has to hold
// across objects, not just across tasks sharing one object. With a per-object
// lock both threads return kOk, the RNG is called twice, and whichever key was
// written last is the only one that survives the reboot - so one caller walks
// away holding a key that will not exist next boot.
//
// The rendezvous filler makes this deterministic in both directions: a correct
// implementation never lets a second caller into generation, so the wait times
// out; a per-object lock lets both in every time.
void testTwoInstancesGenerateOnce()
{
  Fixture f;
  RendezvousFiller rendezvous;
  g_rendezvous = &rendezvous;
  CHECK(f.store.setRandomFillerForTest(rendezvousFiller));

  KeyStore second;
  uint8_t first_key[kKeyBytes] = {};
  uint8_t second_key[kKeyBytes] = {};
  KeyStoreStatus first_status = KeyStoreStatus::kOk;
  KeyStoreStatus second_status = KeyStoreStatus::kOk;

  std::thread t1([&] { first_status = f.store.ensureMasterKey(first_key); });
  std::thread t2([&] { second_status = second.ensureMasterKey(second_key); });
  t1.join();
  t2.join();

  CHECK(first_status == KeyStoreStatus::kOk);
  CHECK(second_status == KeyStoreStatus::kOk);
  CHECK(rendezvous.calls() == 1);
  CHECK(std::memcmp(first_key, second_key, kKeyBytes) == 0);

  // And the surviving key is the one both callers were given, not a third one
  // written by whoever lost the race.
  KeyStore next_boot;
  uint8_t reloaded[kKeyBytes] = {};
  CHECK(next_boot.ensureMasterKey(reloaded) == KeyStoreStatus::kOk);
  CHECK(std::memcmp(reloaded, first_key, kKeyBytes) == 0);

  g_rendezvous = nullptr;
}

void testClearForcesAReload()
{
  Fixture f;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);
  CHECK(f.store.generated());

  f.store.clear();
  CHECK(!f.store.hasKey());
  CHECK(!f.store.generated());

  // After a clear the store reads NVS again and finds the same key, so a
  // reusable instance does not become a re-keying instance.
  uint8_t reloaded[kKeyBytes] = {};
  CHECK(f.store.ensureMasterKey(reloaded) == KeyStoreStatus::kOk);
  CHECK(std::memcmp(reloaded, f.key, kKeyBytes) == 0);
  CHECK(!f.store.generated());
}

void testStoredBlobLayout()
{
  Fixture f;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);

  const auto& blob =
      host_prefs::store()[storage::kKeyStoreNvsNamespace].values[
          storage::kKeyStoreNvsEntry];
  CHECK(blob.size() == storage::KeyStore::kBlobBytes);
  CHECK(std::memcmp(blob.data(), storage::KeyStore::kBlobMagic, 4) == 0);
  CHECK(blob[4] == (storage::KeyStore::kBlobVersion & 0xFF));
  CHECK(blob[5] == (storage::KeyStore::kBlobVersion >> 8));
  CHECK(blob[6] == (storage::kMasterKeyBytes & 0xFF));
  CHECK(blob[7] == (storage::kMasterKeyBytes >> 8));
  CHECK(std::memcmp(blob.data() + storage::KeyStore::kBlobKeyOffset, f.key,
                    kKeyBytes) == 0);
}

void testStatusNames()
{
  // Logs and error strings depend on these; a missing case returns "unknown".
  const KeyStoreStatus all[] = {
      KeyStoreStatus::kOk,        KeyStoreStatus::kNoKey,
      KeyStoreStatus::kReadFailed, KeyStoreStatus::kCorrupt,
      KeyStoreStatus::kWriteFailed, KeyStoreStatus::kHmacUnavailable,
      KeyStoreStatus::kNoEntropy, KeyStoreStatus::kInvalidArgument,
  };
  for (KeyStoreStatus status : all) {
    CHECK(std::strcmp(storage::KeyStoreStatusName(status), "unknown") != 0);
  }
}

void testFillerCannotChangeOnceAKeyIsCached()
{
  Fixture f;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);
  CHECK(!f.store.setRandomFillerForTest(zeroFiller));
}

// instance() has to hand out one object: callers are documented to share it, and
// a fresh object per call would mean a fresh NVS read and a fresh cached key
// every time.
void testInstanceIsASingleton()
{
  Fixture f;
  CHECK(&KeyStore::instance() == &KeyStore::instance());

  uint8_t first[kKeyBytes] = {};
  uint8_t second[kKeyBytes] = {};
  CHECK(KeyStore::instance().ensureMasterKey(first) == KeyStoreStatus::kOk);
  CHECK(KeyStore::instance().ensureMasterKey(second) == KeyStoreStatus::kOk);
  CHECK(std::memcmp(first, second, kKeyBytes) == 0);
  CHECK(KeyStore::instance().hasKey());
}

}  // namespace

int main()
{
  RUN(testFirstBootGeneratesAndStores);
  RUN(testSecondCallIsServedFromCache);
  RUN(testFirstBootIsReportedAsOkNotNoKey);
  RUN(testUnreadableNvsIsNotAFreshDevice);
  RUN(testShortBlobIsAnErrorNotANewDevice);
  RUN(testForeignBlobIsRejected);
  RUN(testStoredKeyIsNotAllZero);
  RUN(testRngFailureDoesNotStoreKey);
  RUN(testRefusedWriteDoesNotProduceAKey);
  RUN(testWriteThatDoesNotLandIsRejected);
  RUN(testReadOnlyNvsPartitionFailsClosed);
  RUN(testNullBufferIsAnArgumentError);
  RUN(testGeneratedKeyOpensAVolume);
  RUN(testConcurrentCallsGenerateOnce);
  RUN(testTwoInstancesGenerateOnce);
  RUN(testClearForcesAReload);
  RUN(testStoredBlobLayout);
  RUN(testStatusNames);
  RUN(testFillerCannotChangeOnceAKeyIsCached);
  RUN(testInstanceIsASingleton);

  if (failures != 0) {
    std::fprintf(stderr, "storage keystore: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("storage keystore: PASS\n");
  return 0;
}

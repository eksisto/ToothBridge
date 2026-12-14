// Host tests for the eFuse-HMAC key source.
//
// The same KeyStore.cpp is compiled here with TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC,
// so the branch that runs on a provisioned device is exercised natively. The
// fake HMAC peripheral in stubs_efuse/esp_hmac.h stands in for the hardware
// block whose key the CPU cannot read.
//
// docs/SD_STORAGE_PLAN.md 5.8 and docs/STORAGE_PROVISIONING.md define the
// behaviour.

#include <cstdio>
#include <cstring>

#include "Preferences.h"
#include "esp_hmac.h"
#include "storage/KeyStore.h"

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

bool allZero(const uint8_t* buf, size_t len)
{
  for (size_t i = 0; i < len; i++) {
    if (buf[i] != 0) {
      return false;
    }
  }
  return true;
}

struct Fixture {
  Fixture()
  {
    host_prefs::resetAll();
    host_hmac::reset();
    std::memset(efuse_key, 0x20, sizeof(efuse_key));
    std::memcpy(host_hmac::key, efuse_key, sizeof(efuse_key));
    host_hmac::has_key = true;
    store.clear();
  }
  ~Fixture() { host_prefs::resetAll(); }

  KeyStore store;
  uint8_t efuse_key[32] = {};
  uint8_t key[kKeyBytes] = {};
};

void testDerivesFromEfuse()
{
  Fixture f;
  CHECK(f.store.source() == storage::KeyStoreSource::kEfuseHmac);
  CHECK(!f.store.generated());

  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);
  CHECK(!f.store.generated());
  CHECK(f.store.hasKey());
  CHECK(host_hmac::calls == 1);
  CHECK(host_hmac::last_key_id == TOOTHBRIDGE_HMAC_KEY_ID);

  uint8_t expected[32] = {};
  host_hmac::digestFor(f.efuse_key, storage::kMasterKeyHmacLabel,
                       sizeof(storage::kMasterKeyHmacLabel) - 1, expected);
  CHECK(std::memcmp(f.key, expected, sizeof(expected)) == 0);

  // The label is the domain separator; a different string would derive a
  // different master key and every existing volume would stop opening.
  CHECK(host_hmac::last_message_len ==
        sizeof(storage::kMasterKeyHmacLabel) - 1);
  CHECK(std::memcmp(host_hmac::last_message, storage::kMasterKeyHmacLabel,
                    host_hmac::last_message_len) == 0);

  // No NVS is involved: a flash dump must not contain the master key.
  CHECK(host_prefs::store().empty());
}

void testCachesTheDerivedKey()
{
  Fixture f;
  uint8_t second[kKeyBytes] = {};
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);
  CHECK(f.store.ensureMasterKey(second) == KeyStoreStatus::kOk);
  CHECK(host_hmac::calls == 1);
  CHECK(std::memcmp(f.key, second, sizeof(second)) == 0);

  f.store.clear();
  CHECK(!f.store.hasKey());
  CHECK(f.store.ensureMasterKey(second) == KeyStoreStatus::kOk);
  CHECK(host_hmac::calls == 2);
  CHECK(std::memcmp(f.key, second, sizeof(second)) == 0);
}

void testDifferentEfuseKeyGivesDifferentMasterKey()
{
  Fixture f;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);

  host_hmac::key[0] ^= 0xFF;
  KeyStore other;
  uint8_t other_key[kKeyBytes] = {};
  CHECK(other.ensureMasterKey(other_key) == KeyStoreStatus::kOk);
  CHECK(std::memcmp(f.key, other_key, sizeof(f.key)) != 0);
}

void testHmacFailureIsNotAFreshDevice()
{
  Fixture f;
  host_hmac::fail = true;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kHmacUnavailable);
  CHECK(allZero(f.key, sizeof(f.key)));
  CHECK(!f.store.hasKey());

  // A transient peripheral failure must recover on the next call without
  // minting a key or writing anything.
  host_hmac::fail = false;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kOk);
  CHECK(!allZero(f.key, sizeof(f.key)));
  CHECK(host_prefs::store().empty());
}

void testZeroHmacIsRejected()
{
  Fixture f;
  host_hmac::all_zero = true;
  CHECK(f.store.ensureMasterKey(f.key) == KeyStoreStatus::kNoEntropy);
  CHECK(allZero(f.key, sizeof(f.key)));
  CHECK(!f.store.hasKey());
}

void testNullOutputIsRejected()
{
  Fixture f;
  CHECK(f.store.ensureMasterKey(nullptr) == KeyStoreStatus::kInvalidArgument);
  CHECK(host_hmac::calls == 0);
}

}  // namespace

int main()
{
  RUN(testDerivesFromEfuse);
  RUN(testCachesTheDerivedKey);
  RUN(testDifferentEfuseKeyGivesDifferentMasterKey);
  RUN(testHmacFailureIsNotAFreshDevice);
  RUN(testZeroHmacIsRejected);
  RUN(testNullOutputIsRejected);

  if (failures != 0) {
    std::fprintf(stderr, "%d eFuse keystore check(s) failed\n", failures);
    return 1;
  }
  std::printf("storage keystore efuse: PASS\n");
  return 0;
}

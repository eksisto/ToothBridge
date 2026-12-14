// Host tests for the SD backend and the boot-time volume selection.
//
// No board and no SDMMC driver: StoragePlatform gets a memory card and a
// scripted card-detect level, which is exactly the split the firmware uses
// (DeviceStoragePlatform reads a GPIO and calls sdmmc_*; StorageManager decides
// what to do). Covered:
//
//   * no card               -> kActive stays on the internal volume
//   * card present          -> kActive selects the card
//   * no detect pin         -> the card probe decides, not a GPIO
//   * foreign card          -> reported, internal volume not torn down
//   * blank card            -> kNeedsFormat, never formatted by open()
//   * init failure          -> reported, internal volume still usable
//   * format(kSd)           -> rewrites the header, does not erase the whole card
//   * secure erase          -> calls the erase hook for the whole card first and
//                              re-initializes the card before writing the header
//   * pull / reinsert       -> falls back to the internal volume and returns
//
// Debounce and the interrupt are tested separately in
// storage_card_watcher_test.cpp; this fixture has no clock and no card event.
// docs/SD_STORAGE_PLAN.md 6.2/6.3 and 9 define the behaviour.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "storage/StagingArea.h"
#include "storage/StorageManager.h"
#include "storage_crypto_openssl.h"
#include "storage_fake_flash.h"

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

using storage::StorageBackend;
using storage::StorageManager;
using storage::StoragePlatform;
using storage::StorageState;
using storage::StorageTarget;

constexpr uint32_t kInternalBytes = 1024 * 1024;
constexpr uint32_t kSdBytes = 1024 * 1024;
constexpr uint32_t kSectorBytes = storage::kSectorSize;

// ------------------------------------------------------------- fake card --

class FakeSdCard {
 public:
  explicit FakeSdCard(uint32_t bytes) : data(bytes, 0x00) {}

  std::vector<uint8_t> data;
  int init_error = storage::kStorageOk;
  uint32_t init_calls = 0;
  uint32_t read_calls = 0;
  uint32_t write_calls = 0;
  uint32_t written_sectors = 0;
  uint32_t erase_calls = 0;
  uint32_t erase_first = 0;
  uint32_t erase_count = 0;
  uint64_t erased_sectors = 0;

  bool read(uint32_t lba, void* dst, uint32_t count)
  {
    if (!rangeOk(lba, count)) return false;
    std::memcpy(dst, data.data() + static_cast<size_t>(lba) * kSectorBytes,
                static_cast<size_t>(count) * kSectorBytes);
    read_calls++;
    return true;
  }

  bool write(uint32_t lba, const void* src, uint32_t count)
  {
    if (!rangeOk(lba, count)) return false;
    std::memcpy(data.data() + static_cast<size_t>(lba) * kSectorBytes, src,
                static_cast<size_t>(count) * kSectorBytes);
    write_calls++;
    written_sectors += count;
    return true;
  }

  // A real erase leaves the sectors in an unspecified state; 0xFF makes the
  // difference from the pre-format pattern visible in the assertions.
  bool erase(uint32_t first, uint32_t count)
  {
    if (!rangeOk(first, count)) return false;
    std::fill(data.begin() + static_cast<size_t>(first) * kSectorBytes,
              data.begin() + static_cast<size_t>(first + count) * kSectorBytes,
              static_cast<uint8_t>(0xFF));
    erase_calls++;
    erase_first = first;
    erase_count = count;
    erased_sectors += count;
    return true;
  }

  bool contains(const void* needle, size_t len) const
  {
    const auto* n = static_cast<const uint8_t*>(needle);
    return std::search(data.begin(), data.end(), n, n + len) != data.end();
  }

  bool rangeOk(uint32_t lba, uint32_t count) const
  {
    if (count == 0) return true;
    const uint32_t sectors = static_cast<uint32_t>(data.size()) / kSectorBytes;
    return lba < sectors && count <= sectors - lba;
  }
};

// ---------------------------------------------------------------- platform --

struct PlatformState {
  storage::test::FakeFlashRegion* flash = nullptr;
  FakeSdCard* sd = nullptr;
  bool region_gone = false;
  bool raw_card_level = true;
  bool sd_hooks = true;
  bool detect_pin = true;
  bool erase_hook = true;
  uint32_t sd_release_calls = 0;
  // Sectors the platform reserves for staged transfers. 0 is the layout used
  // before docs/SD_STORAGE_PLAN.md phase 4; the staging tests set it.
  uint32_t staging_sectors = 0;
  // Whether the platform encrypts the internal partition below the storage
  // layer. The card is never covered by flash encryption.
  bool internal_data_encrypted_by_platform = false;
  uint8_t master_key[storage::kMasterKeyBytes] = {};
};

PlatformState g_platform;

// Non-owning FlashRegion view: the manager deletes what the factory returns, so
// the test keeps the fake and can inspect it afterwards.
class RegionView final : public storage::FlashRegion {
 public:
  explicit RegionView(storage::test::FakeFlashRegion* inner) : inner_(inner) {}
  uint32_t sizeBytes() const override { return inner_->sizeBytes(); }
  bool read(uint32_t offset, void* dst, uint32_t len) override
  {
    return inner_->read(offset, dst, len);
  }
  bool write(uint32_t offset, const void* src, uint32_t len) override
  {
    return inner_->write(offset, src, len);
  }
  bool erase(uint32_t offset) override { return inner_->erase(offset); }
  uint32_t eraseBlockBytes() const override
  {
    return inner_->eraseBlockBytes();
  }

 private:
  storage::test::FakeFlashRegion* inner_;
};

storage::FlashRegion* viewRegion(void*)
{
  if (g_platform.region_gone || g_platform.flash == nullptr) {
    return nullptr;
  }
  return new RegionView(g_platform.flash);
}

storage::XtsCipher* openSslCipher(void*)
{
  return new storage::host::OpenSslXtsCipher();
}

storage::KeyWrapper* openSslWrapper(
    void*, const uint8_t master_key[storage::kMasterKeyBytes])
{
  return new storage::host::OpenSslKeyWrapper(master_key);
}

storage::KeyStoreStatus fakeMasterKey(void*, uint8_t* out)
{
  std::memcpy(out, g_platform.master_key, storage::kMasterKeyBytes);
  return storage::KeyStoreStatus::kOk;
}

bool cardLevel(void*)
{
  return g_platform.raw_card_level;
}

int sdInit(void*)
{
  g_platform.sd->init_calls++;
  return g_platform.sd->init_error;
}

uint32_t sdSectorCount(void*)
{
  return static_cast<uint32_t>(g_platform.sd->data.size()) / kSectorBytes;
}

bool sdRead(void*, uint32_t lba, void* dst, uint32_t count)
{
  return g_platform.sd->read(lba, dst, count);
}

bool sdWrite(void*, uint32_t lba, const void* src, uint32_t count)
{
  return g_platform.sd->write(lba, src, count);
}

bool sdSync(void*)
{
  return true;
}

bool sdErase(void*, uint32_t first, uint32_t count)
{
  return g_platform.sd->erase(first, count);
}

void sdRelease(void*)
{
  g_platform.sd_release_calls++;
}

StoragePlatform fakePlatform()
{
  StoragePlatform platform;
  platform.ctx = &g_platform;
  platform.region = &viewRegion;
  platform.cipher = &openSslCipher;
  platform.wrapper = &openSslWrapper;
  platform.master_key = &fakeMasterKey;
  platform.staging_sectors = g_platform.staging_sectors;
  platform.internal_data_encrypted_by_platform =
      g_platform.internal_data_encrypted_by_platform;

  if (g_platform.sd_hooks) {
    platform.sd.ctx = &g_platform;
    platform.sd.init = &sdInit;
    platform.sd.sector_count = &sdSectorCount;
    platform.sd.read = &sdRead;
    platform.sd.write = &sdWrite;
    platform.sd.sync = &sdSync;
    platform.sd.release = &sdRelease;
    if (g_platform.erase_hook) {
      platform.sd.erase = &sdErase;
    }
  }
  if (g_platform.detect_pin) {
    platform.card_level = &cardLevel;
    platform.card_active_level = true;  // high = card inserted
  }
  return platform;
}

void setMasterKey(uint8_t seed)
{
  for (size_t i = 0; i < storage::kMasterKeyBytes; i++) {
    g_platform.master_key[i] = static_cast<uint8_t>(seed + i * 7);
  }
}

struct Fixture {
  explicit Fixture(bool detect_pin = true, bool sd_hooks = true,
                   bool erase_hook = true, uint32_t staging_sectors = 0,
                   bool internal_platform_encrypted = false)
  {
    flash = new storage::test::FakeFlashRegion(kInternalBytes);
    sd = new FakeSdCard(kSdBytes);
    g_platform.flash = flash;
    g_platform.sd = sd;
    g_platform.region_gone = false;
    g_platform.raw_card_level = true;
    g_platform.sd_hooks = sd_hooks;
    g_platform.detect_pin = detect_pin;
    g_platform.erase_hook = erase_hook;
    g_platform.sd_release_calls = 0;
    g_platform.staging_sectors = staging_sectors;
    g_platform.internal_data_encrypted_by_platform = internal_platform_encrypted;
    setMasterKey(0x51);
    manager = std::make_unique<StorageManager>(fakePlatform());
  }

  ~Fixture()
  {
    manager->close();
    manager.reset();
    g_platform.flash = nullptr;
    g_platform.sd = nullptr;
    delete flash;
    delete sd;
  }

  StorageManager& mgr() { return *manager; }

  // Throws the manager away and builds a new one over the same medium, the way
  // a firmware update does: the card keeps whatever the previous build wrote.
  void reopen(uint32_t new_staging_sectors)
  {
    manager->close();
    manager.reset();
    g_platform.staging_sectors = new_staging_sectors;
    manager = std::make_unique<StorageManager>(fakePlatform());
  }

  storage::test::FakeFlashRegion* flash;
  FakeSdCard* sd;
  std::unique_ptr<StorageManager> manager;
};

// ------------------------------------------------------------------ tests --

struct FailingMkfs {
  static bool hook(void*, StorageManager*) { return false; }
};

storage::SdCardOps cardOps()
{
  storage::SdCardOps ops;
  ops.ctx = &g_platform;
  ops.init = &sdInit;
  ops.sector_count = &sdSectorCount;
  ops.read = &sdRead;
  ops.write = &sdWrite;
  ops.sync = &sdSync;
  ops.release = &sdRelease;
  if (g_platform.erase_hook) {
    ops.erase = &sdErase;
  }
  return ops;
}

void testSdBackendRejectsIncompleteOps()
{
  storage::SdBackend missing{storage::SdCardOps{}};
  CHECK(missing.init() == storage::kStorageErrUnsupported);
  CHECK(!missing.ready());
  CHECK(missing.sectorCount() == 0);
  CHECK(!missing.read(0, nullptr, 0));
  CHECK(!missing.sync());
}

void testSdBackendPropagatesInitError()
{
  FakeSdCard card(kSdBytes);
  g_platform.sd = &card;
  card.init_error = storage::kStorageErrNoMedium;

  storage::SdBackend backend(cardOps());
  CHECK(backend.init() == storage::kStorageErrNoMedium);
  CHECK(!backend.ready());
  CHECK(backend.sectorCount() == 0);
  CHECK(card.init_calls == 1);
}

void testSdBackendRejectsTinyCard()
{
  // 16 sectors total leaves zero sectors after the 16-sector header area.
  FakeSdCard card(16 * kSectorBytes);
  g_platform.sd = &card;

  storage::SdBackend backend(cardOps());
  CHECK(backend.init() == storage::kStorageErrUnsupported);
  CHECK(!backend.ready());
  CHECK(backend.sectorCount() == 0);
}

void testSdBackendChecksRanges()
{
  FakeSdCard card(kSdBytes);
  g_platform.sd = &card;

  storage::SdBackend backend(cardOps());
  CHECK(backend.init() == storage::kStorageOk);
  const uint32_t sectors = backend.sectorCount();
  CHECK(sectors == kSdBytes / kSectorBytes);

  std::vector<uint8_t> one(kSectorBytes, 0xA5);
  std::vector<uint8_t> two(2 * kSectorBytes, 0x5A);
  CHECK(backend.read(0, one.data(), 1));
  CHECK(backend.write(sectors - 2, two.data(), 2));
  CHECK(backend.read(sectors - 1, one.data(), 1));

  // Out of range, not "partial": the caller must not treat a false as a count.
  CHECK(!backend.read(sectors - 1, one.data(), 2));
  CHECK(!backend.write(sectors, two.data(), 1));
  CHECK(!backend.read(sectors, one.data(), 1));
  CHECK(!backend.read(0, nullptr, 1));

  // Zero-length calls are no-ops, and a null sync is a normal card.
  CHECK(backend.read(sectors, nullptr, 0));
  CHECK(backend.write(sectors, nullptr, 0));
  CHECK(backend.sync());

  storage::SdCardOps no_sync = cardOps();
  no_sync.sync = nullptr;
  storage::SdBackend without_sync(no_sync);
  CHECK(without_sync.init() == storage::kStorageOk);
  CHECK(without_sync.sync());
}

void testSdBackendReleasesTheHostAroundInit()
{
  FakeSdCard card(kSdBytes);
  g_platform.sd = &card;
  g_platform.sd_release_calls = 0;

  {
    storage::SdBackend backend(cardOps());
    CHECK(backend.init() == storage::kStorageOk);
    // The first init drops whatever host state a previous holder left behind.
    CHECK(g_platform.sd_release_calls == 1);
    // Secure erase re-inits the same backend; the bus must stop first.
    CHECK(backend.init() == storage::kStorageOk);
    CHECK(g_platform.sd_release_calls == 2);
    CHECK(card.init_calls == 2);
  }
  // Close/fallback destroys the backend and must release the host so the next
  // card inserted into the slot starts from a stopped bus.
  CHECK(g_platform.sd_release_calls == 3);
}

void testBothVolumesPreferTheCard()
{
  Fixture f;
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().close();

  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kSd);
  CHECK(f.mgr().volumeSectors() ==
        kSdBytes / kSectorBytes - storage::kHeaderSectors);
}

void testNoCardStaysOnInternal()
{
  Fixture f(/*detect_pin=*/false, /*sd_hooks=*/false);  // no card slot
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().close();

  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kInternal);
  CHECK(f.mgr().status().sd_state == StorageState::kAbsent);
  CHECK(f.sd->init_calls == 0);
}

void testCardAbsentByDetectPinSkipsInit()
{
  Fixture f;
  g_platform.raw_card_level = false;  // a socket with no card

  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().close();

  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kInternal);
  CHECK(!f.mgr().status().sd_present);
  CHECK(f.mgr().status().sd_state == StorageState::kAbsent);
  // A low detect level must not power up the card interface.
  CHECK(f.sd->init_calls == 0);
}

void testPresentCardBecomesActive()
{
  Fixture f;

  // Both media are blank: kActive reports the internal verdict after the card
  // has nothing to mount.
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kSd);
  f.mgr().close();

  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kSd);
  CHECK(f.mgr().state() == StorageState::kReady);
  CHECK(f.mgr().status().sd_present);
  CHECK(f.mgr().status().sd_state == StorageState::kReady);
  CHECK(f.mgr().volumeSectors() > 0);
  CHECK(f.mgr().status().total_bytes ==
        static_cast<uint64_t>(f.mgr().volumeSectors()) * kSectorBytes);
}

void testNoDetectPinProbesTheCard()
{
  Fixture f(/*detect_pin=*/false);  // no CD wiring: init is the probe

  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  CHECK(f.sd->init_calls == 1);
  CHECK(f.mgr().status().sd_present);
  CHECK(f.mgr().status().sd_state == StorageState::kNeedsFormat);
  f.mgr().close();

  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().close();
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kSd);
}

void testNoCardWithoutDetectPinFallsBack()
{
  Fixture f(/*detect_pin=*/false);
  f.sd->init_error = storage::kStorageErrNoMedium;

  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().close();

  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kInternal);
  CHECK(!f.mgr().status().sd_present);
  CHECK(f.mgr().status().sd_state == StorageState::kAbsent);
}

void testCardPresentButNotAnsweringIsAnError()
{
  Fixture f;  // detect pin high, so the socket says a card is there
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().close();

  f.sd->init_error = storage::kStorageErrNoMedium;
  CHECK(f.mgr().open(StorageTarget::kSd) == storage::kStorageErrIo);
  CHECK(f.mgr().state() == StorageState::kError);

  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kInternal);
  CHECK(f.mgr().status().sd_present);
  CHECK(f.mgr().status().sd_state == StorageState::kError);
}

void testBlankCardNeedsFormatWithoutFormatting()
{
  Fixture f;
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().close();

  CHECK(f.mgr().open(StorageTarget::kSd) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().state() == StorageState::kNeedsFormat);
  CHECK(f.mgr().status().sd_state == StorageState::kNeedsFormat);
  CHECK(f.mgr().volumeSectors() == 0);

  // kActive falls back to the internal volume and keeps the card verdict.
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kInternal);
  CHECK(f.mgr().status().sd_state == StorageState::kNeedsFormat);
  // Opening a blank card must not have written a header or a filesystem.
  CHECK(f.sd->written_sectors == 0);
}

void testForeignCardKeepsInternalUsable()
{
  Fixture f;
  setMasterKey(0x11);
  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageOk);

  // A different device key: the card header now belongs to someone else.
  f.mgr().close();
  setMasterKey(0x77);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().close();

  const uint32_t writes_before = f.sd->write_calls;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kInternal);
  CHECK(f.mgr().state() == StorageState::kReady);
  CHECK(f.mgr().status().sd_present);
  CHECK(f.mgr().status().sd_state == StorageState::kForeign);
  // A failed card open is read-only: it must not rewrite the card header.
  CHECK(f.sd->write_calls == writes_before);
}

void testSdInitFailureIsReportedAndFallsBack()
{
  Fixture f;
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().close();

  f.sd->init_error = storage::kStorageErrIo;
  CHECK(f.mgr().open(StorageTarget::kSd) == storage::kStorageErrIo);
  CHECK(f.mgr().state() == StorageState::kError);

  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kInternal);
  CHECK(f.mgr().state() == StorageState::kReady);
  CHECK(f.mgr().status().sd_state == StorageState::kError);
}

void testFormatSdRewritesHeaderOnly()
{
  Fixture f;
  std::fill(f.sd->data.begin(), f.sd->data.end(), static_cast<uint8_t>(0xA5));

  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageOk);
  CHECK(f.mgr().state() == StorageState::kReady);
  CHECK(f.mgr().backend() == StorageBackend::kSd);

  // The FORMATTING header and the cleared header, two copies each: four
  // sectors. Erasing/rewriting the other ~2000 sectors would mean a full-card
  // wipe, which format(kSd) must not do.
  CHECK(f.sd->written_sectors == 4);
  CHECK(f.sd->data[0] == 0xA5);

  const char marker[] = "SD-PLAINTEXT-MARKER-0123456789";
  std::vector<uint8_t> sector(kSectorBytes);
  for (size_t i = 0; i < sector.size(); i++) {
    sector[i] = static_cast<uint8_t>(marker[i % (sizeof(marker) - 1)]);
  }
  CHECK(f.mgr().writeSectors(3, sector.data(), 1) == storage::kStorageOk);
  CHECK(f.mgr().flush() == storage::kStorageOk);

  // The data path is encrypted: the marker is not on the raw card.
  CHECK(!f.sd->contains(marker, sizeof(marker) - 1));

  std::vector<uint8_t> readback(kSectorBytes, 0);
  CHECK(f.mgr().readSectors(3, readback.data(), 1) == storage::kStorageOk);
  CHECK(std::memcmp(readback.data(), sector.data(), sector.size()) == 0);
}

void testCardKeepsSoftwareXtsWhenInternalIsHardwareEncrypted()
{
  // The internal volume is hardware-encrypted and skips the software layer;
  // the card is not covered by flash encryption and must keep XTS. Skipping
  // XTS for one backend must not leak into the other.
  Fixture f(/*detect_pin=*/true, /*sd_hooks=*/true, /*erase_hook=*/true,
            /*staging_sectors=*/0,
            /*internal_platform_encrypted=*/true);

  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageOk);
  CHECK(f.mgr().status().encrypted);

  const char marker[] = "CARD-PLAINTEXT-MARKER";
  std::vector<uint8_t> sector(kSectorBytes, 0x5C);
  std::memcpy(sector.data(), marker, sizeof(marker) - 1);
  CHECK(f.mgr().writeSectors(2, sector.data(), 1) == storage::kStorageOk);
  CHECK(f.mgr().flush() == storage::kStorageOk);

  CHECK(!f.sd->contains(marker, sizeof(marker) - 1));
  std::vector<uint8_t> got(kSectorBytes, 0);
  CHECK(f.mgr().readSectors(2, got.data(), 1) == storage::kStorageOk);
  CHECK(std::memcmp(got.data(), sector.data(), sector.size()) == 0);

  // The header must agree with the layer that encrypted these sectors. If it
  // recorded "no software XTS" while the bytes went through XTS, the next open
  // would reject the card as a layout mismatch.
  f.mgr().close();
  CHECK(f.mgr().open(StorageTarget::kSd) == storage::kStorageOk);
}

void testFormatSdNeedsConfirmation()
{
  Fixture f;
  CHECK(f.mgr().format(StorageTarget::kSd, false, nullptr, nullptr) ==
        storage::kStorageErrInvalid);
  CHECK(f.sd->init_calls == 0);
  CHECK(f.sd->written_sectors == 0);
}

void testFormatSdWithoutASlotKeepsTheOpenVolume()
{
  // A board with no card slot at all. The caller asked about a medium that is
  // not here, so the answer is "no medium" and the volume that is open must
  // keep working: state(), sectors() and the sector path must still agree.
  Fixture f(/*detect_pin=*/false, /*sd_hooks=*/false);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  const uint32_t sectors = f.mgr().volumeSectors();
  CHECK(sectors > 0);

  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageErrNoMedium);

  const storage::StorageStatus st = f.mgr().status();
  CHECK(st.state == StorageState::kReady);
  CHECK(st.backend == StorageBackend::kInternal);
  CHECK(st.volume_sectors == sectors);
  CHECK(st.sd_state == StorageState::kAbsent);
  CHECK(f.mgr().sectors() != nullptr);

  std::vector<uint8_t> sector(kSectorBytes, 0x3C);
  CHECK(f.mgr().writeSectors(1, sector.data(), 1) == storage::kStorageOk);
  std::vector<uint8_t> readback(kSectorBytes, 0);
  CHECK(f.mgr().readSectors(1, readback.data(), 1) == storage::kStorageOk);
  CHECK(std::memcmp(readback.data(), sector.data(), sector.size()) == 0);
}

void testFormatSdWithAnEmptySocketTouchesNothing()
{
  Fixture f;
  g_platform.raw_card_level = false;  // a socket with no card
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  const uint32_t sectors = f.mgr().volumeSectors();

  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageErrNoMedium);
  // A low detect level must not power up the interface, and the rejected
  // request must not disturb the internal volume.
  CHECK(f.sd->init_calls == 0);
  CHECK(f.sd->written_sectors == 0);
  CHECK(f.mgr().state() == StorageState::kReady);
  CHECK(f.mgr().volumeSectors() == sectors);
  CHECK(f.mgr().backend() == StorageBackend::kInternal);
  CHECK(f.mgr().status().sd_state == StorageState::kAbsent);
}

void testFormatActiveWithoutAnOpenVolumeIsRefused()
{
  // Nothing is open, so there is no active volume to resolve against. Guessing
  // would rebuild the internal partition (or format a card) behind the caller.
  Fixture f;
  CHECK(f.mgr().format(StorageTarget::kActive, true, nullptr, nullptr) ==
        storage::kStorageErrNotReady);
  CHECK(f.sd->init_calls == 0);
  CHECK(f.sd->written_sectors == 0);
  CHECK(f.flash->eraseCount() == 0);
}

void testOpenInternalKeepsTheCardVerdict()
{
  Fixture f;
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().close();

  CHECK(f.mgr().open(StorageTarget::kSd) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().status().sd_state == StorageState::kNeedsFormat);

  // Opening the internal volume does not touch the card, and close() must not
  // throw the verdict away either: the App has to learn the card needs a
  // format even though the device is running on its internal volume.
  CHECK(f.mgr().open(StorageTarget::kInternal) == storage::kStorageOk);
  CHECK(f.mgr().status().sd_state == StorageState::kNeedsFormat);
  f.mgr().close();
  CHECK(f.mgr().status().sd_state == StorageState::kNeedsFormat);

  // Pulling the card makes the verdict meaningless, and the pin says so.
  g_platform.raw_card_level = false;
  CHECK(f.mgr().open(StorageTarget::kInternal) == storage::kStorageOk);
  CHECK(!f.mgr().status().sd_present);
  CHECK(f.mgr().status().sd_state == StorageState::kAbsent);
}

void testFormatActiveFollowsTheOpenVolume()
{
  Fixture f;
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kSd);

  const uint32_t card_writes_before = f.sd->write_calls;
  const uint64_t flash_erases_before = f.flash->eraseCount();
  CHECK(f.mgr().format(StorageTarget::kActive, true, nullptr, nullptr) ==
        storage::kStorageOk);
  // kActive resolved while the card was open, so it must rewrite the card and
  // leave the internal partition alone.
  CHECK(f.sd->write_calls > card_writes_before);
  CHECK(f.flash->eraseCount() == flash_erases_before);
  CHECK(f.mgr().backend() == StorageBackend::kSd);
}

void testSecureEraseWipesTheCardBeforeTheHeader()
{
  Fixture f;
  std::fill(f.sd->data.begin(), f.sd->data.end(), static_cast<uint8_t>(0xA5));

  CHECK(f.mgr().supportsSecureErase());
  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr,
                       /*secure_erase=*/true) == storage::kStorageOk);

  // The whole card is erased, in two ranges: user data first, then the header
  // area (which holds the pre-erase FORMATTING marker). A power cut in either
  // stage leaves the marker or no header, so the next boot asks for a format.
  CHECK(f.sd->erase_calls == 2);
  CHECK(f.sd->erased_sectors == kSdBytes / kSectorBytes);
  CHECK(f.sd->erase_first == kSdBytes / kSectorBytes - storage::kHeaderSectors);
  CHECK(f.sd->erase_count == storage::kHeaderSectors);
  // docs/SD_STORAGE_PLAN.md 5.9: the card is re-initialized after the erase, so
  // the header and f_mkfs talk to a card that has run CMD0/CMD8 again.
  CHECK(f.sd->init_calls == 2);

  // Six header sectors were written: the pre-erase FORMATTING marker (A/B), the
  // FORMATTING header beginFormatLocked writes again, and the cleared copies.
  // The data area stayed erased. A normal format leaves the old 0xA5 here.
  CHECK(f.sd->data[0] == 0xFF);
  CHECK(f.sd->written_sectors == 6);
  CHECK(f.mgr().backend() == StorageBackend::kSd);
  CHECK(f.mgr().state() == StorageState::kReady);
}

void testNormalFormatDoesNotEraseTheCard()
{
  Fixture f;
  std::fill(f.sd->data.begin(), f.sd->data.end(), static_cast<uint8_t>(0xA5));

  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageOk);
  CHECK(f.sd->erase_calls == 0);
  CHECK(f.sd->init_calls == 1);
  CHECK(f.sd->data[0] == 0xA5);
}

void testSecureEraseWithoutAnEraseHookKeepsTheVolume()
{
  // Only the erase hook is missing; the card and the detect pin are fine. The
  // manager must refuse without releasing the internal volume that is currently
  // serving files.
  Fixture f(/*detect_pin=*/true, /*sd_hooks=*/true, /*erase_hook=*/false);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  const uint32_t sectors = f.mgr().volumeSectors();
  CHECK(!f.mgr().supportsSecureErase());

  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr,
                       /*secure_erase=*/true) == storage::kStorageErrUnsupported);
  CHECK(f.sd->erase_calls == 0);
  CHECK(f.sd->write_calls == 0);
  CHECK(f.mgr().backend() == StorageBackend::kInternal);
  CHECK(f.mgr().state() == StorageState::kReady);
  CHECK(f.mgr().volumeSectors() == sectors);
}

void testSecureEraseRefusalDoesNotInitTheCard()
{
  // An empty socket is answered from the detect pin, before any card I/O and
  // before the open volume is dropped.
  Fixture f;
  g_platform.raw_card_level = false;
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);

  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr,
                       /*secure_erase=*/true) == storage::kStorageErrNoMedium);
  CHECK(f.sd->erase_calls == 0);
  CHECK(f.sd->init_calls == 0);
  CHECK(f.mgr().backend() == StorageBackend::kInternal);
  CHECK(f.mgr().state() == StorageState::kReady);
}

void testHotPlugFallsBackAndReturnsToTheCard()
{
  Fixture f;
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().close();

  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kSd);
  CHECK(f.mgr().status().sd_present);

  // Pulled: the slot says so, the verdict is cleared, and the next open has to
  // use the internal volume. This is the sequence the storage task runs.
  g_platform.raw_card_level = false;
  CHECK(!f.mgr().cardPresent());
  f.mgr().noteCardPresence(false);
  CHECK(!f.mgr().status().sd_present);
  CHECK(f.mgr().status().sd_state == StorageState::kAbsent);

  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kInternal);
  CHECK(f.mgr().state() == StorageState::kReady);

  // Reinserted: the same card opens and becomes active again without a format.
  g_platform.raw_card_level = true;
  CHECK(f.mgr().cardPresent());
  f.mgr().noteCardPresence(true);
  CHECK(f.mgr().status().sd_present);
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kSd);
  CHECK(f.mgr().status().sd_state == StorageState::kReady);
}

void testInterruptedSdFormatNeedsAnotherFormat()
{
  Fixture f;
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);

  // A power cut between the FORMATTING header and the cleared one: the mkfs
  // hook fails, so format() leaves the flag set.
  CHECK(f.mgr().format(StorageTarget::kSd, true, &FailingMkfs::hook, nullptr) ==
        storage::kStorageErrIo);
  CHECK(f.mgr().state() == StorageState::kNeedsFormat);
  CHECK(f.mgr().status().sd_state == StorageState::kNeedsFormat);

  // The next probe must ask for a format instead of mounting the half-built
  // filesystem, and the internal volume remains the fallback.
  CHECK(f.mgr().open(StorageTarget::kSd) == storage::kStorageErrNeedsFormat);
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kInternal);
  CHECK(f.mgr().status().sd_state == StorageState::kNeedsFormat);
}

void testOpenKeepsTheCardPresenceHonest()
{
  Fixture f;
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().close();

  // open() samples the pin itself, so a caller that only opens still sees the
  // current socket state without having run the storage task first.
  g_platform.raw_card_level = false;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().backend() == StorageBackend::kInternal);
  CHECK(!f.mgr().status().sd_present);
  CHECK(f.mgr().status().sd_state == StorageState::kAbsent);
}

// ------------------------------------------------------- staging area ------

void testStagingRecordRoundTrip()
{
  using storage::StagingRecord;
  // CRC-32 check value from the standard ("123456789" -> 0xCBF43926), so a
  // refactor of the table-less implementation cannot silently change the
  // journal format.
  CHECK(storage::StagingCrc32("123456789", 9) == 0xCBF43926u);

  CHECK(storage::StagingNameHash("report.pdf") ==
        storage::StagingNameHash("report.pdf"));
  CHECK(storage::StagingNameHash("report.pdf") !=
        storage::StagingNameHash("report.doc"));
  CHECK(storage::StagingNameHash("") == 2166136261u);

  StagingRecord in;
  in.transfer_id = 0xDEADBEEF;
  in.size = 4096;
  in.received = 1024;
  in.name_hash = storage::StagingNameHash("report.pdf");

  uint8_t sector[kSectorBytes] = {};
  CHECK(storage::EncodeStagingRecord(in, sector));

  StagingRecord out;
  CHECK(storage::DecodeStagingRecord(sector, &out));
  CHECK(out.transfer_id == in.transfer_id);
  CHECK(out.size == in.size);
  CHECK(out.received == in.received);
  CHECK(out.name_hash == in.name_hash);

  // A blank sector is "no staged transfer", not a decode error with garbage.
  uint8_t blank[kSectorBytes] = {};
  CHECK(!storage::DecodeStagingRecord(blank, &out));

  // Every covered field is authenticated by the CRC, and the two field
  // combinations the rest of the code relies on are rejected outright.
  uint8_t damaged[kSectorBytes];
  std::memcpy(damaged, sector, sizeof(damaged));
  damaged[20] ^= 0x01;  // received
  CHECK(!storage::DecodeStagingRecord(damaged, &out));

  StagingRecord bad = in;
  bad.received = bad.size + 1;
  CHECK(!storage::EncodeStagingRecord(bad, damaged));
  bad = in;
  bad.size = 0;
  CHECK(!storage::EncodeStagingRecord(bad, damaged));

  storage::ClearStagingRecord(damaged);
  CHECK(!storage::DecodeStagingRecord(damaged, &out));
}

void testStagingGeometryKeepsTheVolumeShort()
{
  Fixture f(/*detect_pin=*/true, /*sd_hooks=*/true, /*erase_hook=*/true,
            /*staging_sectors=*/512);
  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageOk);

  const uint32_t card_sectors = kSdBytes / kSectorBytes;
  const storage::StorageStatus st = f.mgr().status();
  CHECK(st.backend == StorageBackend::kSd);
  CHECK(st.staging_sectors == 512);
  CHECK(st.volume_sectors == card_sectors - storage::kHeaderSectors - 512);
  CHECK(f.mgr().volumeSectors() == st.volume_sectors);
  CHECK(st.staging_bytes == 512ull * kSectorBytes);
  CHECK(st.total_bytes == (uint64_t)st.volume_sectors * kSectorBytes);
  // The volume view must not reach into the staging area either: its own
  // geometry is what protects the reserved sectors from a range check that
  // only the manager happens to perform.
  CHECK(f.mgr().sectors() != nullptr);
  CHECK(f.mgr().sectors()->volumeSectors() == st.volume_sectors);
  CHECK(f.mgr().sectors()->firstSector() == 0);

  // The staging area is finished and the journal sits in its first sector.
  CHECK(f.mgr().stagingSectors() == 512);
  CHECK(storage::StagingDataSectors(512) == 511);

  // An internal volume never gets a staging area, whatever the platform says.
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  CHECK(f.mgr().stagingSectors() == 0);
  CHECK(f.mgr().status().staging_bytes == 0);
}

void testStagingGeometryClampsAndDisables()
{
  using storage::StagingSectors;
  using storage::VolumeSectors;

  // Disabled by configuration.
  CHECK(StagingSectors(2048, 0) == 0);
  // Never more than half the medium, rounded down to a 4 KB multiple.
  CHECK(StagingSectors(2048, 4096) == 1024);
  CHECK(StagingSectors(2047, 4096) == 1016);  // (2047/2) & ~7
  // A medium that cannot hold the headers plus any staging gets none.
  CHECK(StagingSectors(storage::kHeaderSectors, 8) == 0);
  CHECK(StagingSectors(storage::kHeaderSectors + 8, 8) == 0);
  CHECK(VolumeSectors(2048, 512) == 2048 - storage::kHeaderSectors - 512);
  CHECK(VolumeSectors(storage::kHeaderSectors, 0) == 0);
}

void testStagingSectorsAreEncryptedAndDistinct()
{
  Fixture f(/*detect_pin=*/true, /*sd_hooks=*/true, /*erase_hook=*/true,
            /*staging_sectors=*/512);
  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageOk);

  const uint32_t volume_sectors = f.mgr().volumeSectors();

  // Snapshot the volume before anything is staged. The staging view used to
  // write at the medium's LBA 1 because it addressed the backend with the
  // caller's relative LBA; this snapshot is what catches that.
  std::vector<uint8_t> volume_before(
      f.sd->data.begin(),
      f.sd->data.begin() + (size_t)volume_sectors * kSectorBytes);

  std::vector<uint8_t> plain(kSectorBytes, 0x6B);
  std::memcpy(plain.data(), "STAGED-PLAINTEXT", 16);
  CHECK(f.mgr().stagingWrite(1, plain.data(), 1) == storage::kStorageOk);
  CHECK(f.mgr().stagingSync() == storage::kStorageOk);

  // Nothing in [0, volume_sectors) may move, and the staged ciphertext must
  // sit directly behind the volume.
  CHECK(std::memcmp(f.sd->data.data(), volume_before.data(),
                    volume_before.size()) == 0);
  CHECK(std::memcmp(f.sd->data.data() +
                        (size_t)(volume_sectors + 1) * kSectorBytes,
                    plain.data(), plain.size()) != 0);

  // The journal sector and data sector 1 are readable through the view.
  std::vector<uint8_t> back(kSectorBytes, 0);
  CHECK(f.mgr().stagingRead(1, back.data(), 1) == storage::kStorageOk);
  CHECK(std::memcmp(back.data(), plain.data(), plain.size()) == 0);

  // On the card it is ciphertext.
  CHECK(!f.sd->contains("STAGED-PLAINTEXT", 16));

  // Copy the ciphertext of volume LBA 0 into staging LBA 0 at the raw level.
  // Same volume key, same logical LBA, different physical LBA: the tweak makes
  // the result decrypt to garbage, so a sector cannot be moved between the
  // volume and the staging area.
  std::vector<uint8_t> volume_plain(kSectorBytes, 0x5A);
  std::memcpy(volume_plain.data(), "VOLUME-PLAINTEXT", 16);
  CHECK(f.mgr().writeSectors(0, volume_plain.data(), 1) == storage::kStorageOk);
  CHECK(f.mgr().flush() == storage::kStorageOk);
  std::vector<uint8_t> raw(kSectorBytes, 0);
  CHECK(f.sd->read(0, raw.data(), 1));
  CHECK(f.sd->write(volume_sectors + storage::kStagingJournalSector, raw.data(),
                    1));
  back.assign(kSectorBytes, 0);
  CHECK(f.mgr().stagingRead(storage::kStagingJournalSector, back.data(), 1) ==
        storage::kStorageOk);
  CHECK(std::memcmp(back.data(), volume_plain.data(), 16) != 0);

  // Range checks stay inside the staging area, not the volume.
  CHECK(f.mgr().stagingRead(512, back.data(), 1) == storage::kStorageErrRange);
  CHECK(f.mgr().stagingWrite(511, back.data(), 2) ==
        storage::kStorageErrRange);
  CHECK(f.mgr().stagingRead(0, nullptr, 0) == storage::kStorageOk);
}

void testStagingCapsMaxFile()
{
  {
    Fixture f(/*detect_pin=*/true, /*sd_hooks=*/true, /*erase_hook=*/true,
              /*staging_sectors=*/256);  // 128 KiB
    CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
          storage::kStorageOk);
    f.mgr().setFreeBytes(UINT64_MAX);
    const storage::StorageStatus st = f.mgr().status();
    // The journal sector is not file capacity: the data area is one sector
    // shorter than the reserved area.
    CHECK(st.max_file ==
          st.staging_bytes - kSectorBytes - storage::kFatMetadataMarginBytes);
  }

  // A large staging area does not lift the free-space ceiling: the smaller of
  // the two wins.
  Fixture f(/*detect_pin=*/true, /*sd_hooks=*/true, /*erase_hook=*/true,
            /*staging_sectors=*/512);
  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().setFreeBytes(256 * 1024);
  // The staging data area (511 sectors for a 512-sector area) is slightly
  // smaller than the free space, so it is the ceiling here.
  CHECK(f.mgr().status().max_file ==
        511 * kSectorBytes - storage::kFatMetadataMarginBytes);
}

void testStagingSurvivesASecureErase()
{
  Fixture f(/*detect_pin=*/true, /*sd_hooks=*/true, /*erase_hook=*/true,
            /*staging_sectors=*/512);
  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageOk);
  const uint32_t volume_sectors = f.mgr().volumeSectors();

  std::vector<uint8_t> plain(kSectorBytes, 0x77);
  CHECK(f.mgr().stagingWrite(1, plain.data(), 1) == storage::kStorageOk);
  CHECK(f.mgr().stagingSync() == storage::kStorageOk);

  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr,
                       /*secure_erase=*/true) == storage::kStorageOk);
  // The data half of a secure erase is the volume plus the staging area; the
  // erased range must still end where the header copies begin.
  CHECK(f.sd->erased_sectors == kSdBytes / kSectorBytes);
  CHECK(f.sd->erase_count == storage::kHeaderSectors);
  // The staging sector is gone, and the new volume still has its staging
  // area for the next transfer.
  CHECK(f.sd->data[(size_t)(volume_sectors + 1) * kSectorBytes] == 0xFF);
  CHECK(f.mgr().status().staging_sectors == 512);
}

// ------------------------------------------------- resume decisions ------

// The four outcomes of a resume request. Resume moved out of the BLE task so
// the rules are testable here, without a card or a running transfer.
void testStagingResumeDecision()
{
  using storage::ResumeCheck;
  storage::StagingRecord record;
  record.transfer_id = 0x1234;
  record.size = 4096;
  record.received = 2048;
  record.name_hash = storage::StagingNameHash("report.pdf");
  const uint32_t hash = record.name_hash;

  // Accepted: the start, the last checkpoint, and a rewound offset. Rewinding
  // truncates the journal, so it is a legal request, not an error.
  CHECK(storage::CheckResume(&record, record.transfer_id, record.size, hash, 0) ==
        ResumeCheck::kAccepted);
  CHECK(storage::CheckResume(&record, record.transfer_id, record.size, hash,
                             record.received) == ResumeCheck::kAccepted);
  CHECK(storage::CheckResume(&record, record.transfer_id, record.size, hash,
                             record.received / 2) == ResumeCheck::kAccepted);

  // A journal that already covers the whole file still resumes at the end.
  storage::StagingRecord complete = record;
  complete.received = complete.size;
  CHECK(storage::CheckResume(&complete, complete.transfer_id, complete.size,
                             hash, complete.size) == ResumeCheck::kAccepted);

  // No journal at all: the client restarts from zero.
  CHECK(storage::CheckResume(nullptr, record.transfer_id, record.size, hash,
                             1024) == ResumeCheck::kNoRecord);

  // A journal describing a different transfer.
  CHECK(storage::CheckResume(&record, record.transfer_id + 1, record.size, hash,
                             1024) == ResumeCheck::kMismatch);
  CHECK(storage::CheckResume(&record, record.transfer_id, record.size + 1, hash,
                             1024) == ResumeCheck::kMismatch);
  CHECK(storage::CheckResume(&record, record.transfer_id, record.size,
                             hash ^ 1, 1024) == ResumeCheck::kMismatch);

  // An offset past the staged prefix, or past the file, would leave a hole.
  CHECK(storage::CheckResume(&record, record.transfer_id, record.size, hash,
                             record.received + 1) ==
        ResumeCheck::kOffsetAhead);
  CHECK(storage::CheckResume(&record, record.transfer_id, record.size, hash,
                             record.size + 1) == ResumeCheck::kOffsetAhead);
}

// ------------------------------------------------- layout migration ------

// A card formatted by a build with a different staging split must not mount.
// FatFS does not compare the BPB's total sector count with the device it is
// mounted on, so without the geometry check the old volume would mount and the
// first staged transfer would overwrite the tail of the old filesystem - the
// exact sectors its FAT still hands out as data clusters.
void testLayoutMismatchNeedsFormat()
{
  // Old layout (no staging) handed to a build that reserves one.
  {
    Fixture f(/*detect_pin=*/true, /*sd_hooks=*/true, /*erase_hook=*/true,
              /*staging_sectors=*/0);
    CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
          storage::kStorageOk);
    const uint32_t old_volume = f.mgr().volumeSectors();

    f.reopen(/*new_staging_sectors=*/512);
    CHECK(f.mgr().open(StorageTarget::kSd) == storage::kStorageErrNeedsFormat);
    CHECK(f.mgr().state() == StorageState::kNeedsFormat);
    CHECK(f.mgr().status().volume_sectors == 0);
    CHECK(f.mgr().status().staging_sectors == 0);

    // After the user confirms a format, the new layout is what gets recorded
    // and the next open matches it.
    CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
          storage::kStorageOk);
    CHECK(f.mgr().volumeSectors() == old_volume - 512);
    f.mgr().close();
    CHECK(f.mgr().open(StorageTarget::kSd) == storage::kStorageOk);
    CHECK(f.mgr().state() == StorageState::kReady);
  }

  // The reverse direction: a staged volume handed to a build without staging.
  {
    Fixture f(/*detect_pin=*/true, /*sd_hooks=*/true, /*erase_hook=*/true,
              /*staging_sectors=*/512);
    CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
          storage::kStorageOk);
    f.reopen(/*new_staging_sectors=*/0);
    CHECK(f.mgr().open(StorageTarget::kSd) == storage::kStorageErrNeedsFormat);
    CHECK(f.mgr().state() == StorageState::kNeedsFormat);
  }

  // A changed size, not just on and off, is a mismatch too.
  {
    Fixture f(/*detect_pin=*/true, /*sd_hooks=*/true, /*erase_hook=*/true,
              /*staging_sectors=*/256);
    CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
          storage::kStorageOk);
    f.reopen(/*new_staging_sectors=*/512);
    CHECK(f.mgr().open(StorageTarget::kSd) == storage::kStorageErrNeedsFormat);
  }
}

void testWaitForCardEventWithoutAHookIsFalse()
{
  Fixture f;
  // No interrupt-backed detect input in this fake platform: the storage task
  // must fall back to polling instead of blocking forever.
  CHECK(!f.mgr().waitForCardEvent(10));
}

}  // namespace

int main()
{
  RUN(testSdBackendRejectsIncompleteOps);
  RUN(testSdBackendPropagatesInitError);
  RUN(testSdBackendRejectsTinyCard);
  RUN(testSdBackendChecksRanges);
  RUN(testSdBackendReleasesTheHostAroundInit);
  RUN(testBothVolumesPreferTheCard);
  RUN(testNoCardStaysOnInternal);
  RUN(testCardAbsentByDetectPinSkipsInit);
  RUN(testPresentCardBecomesActive);
  RUN(testNoDetectPinProbesTheCard);
  RUN(testNoCardWithoutDetectPinFallsBack);
  RUN(testCardPresentButNotAnsweringIsAnError);
  RUN(testBlankCardNeedsFormatWithoutFormatting);
  RUN(testForeignCardKeepsInternalUsable);
  RUN(testSdInitFailureIsReportedAndFallsBack);
  RUN(testFormatSdRewritesHeaderOnly);
  RUN(testCardKeepsSoftwareXtsWhenInternalIsHardwareEncrypted);
  RUN(testFormatSdNeedsConfirmation);
  RUN(testFormatSdWithoutASlotKeepsTheOpenVolume);
  RUN(testFormatSdWithAnEmptySocketTouchesNothing);
  RUN(testFormatActiveWithoutAnOpenVolumeIsRefused);
  RUN(testOpenInternalKeepsTheCardVerdict);
  RUN(testFormatActiveFollowsTheOpenVolume);
  RUN(testSecureEraseWipesTheCardBeforeTheHeader);
  RUN(testNormalFormatDoesNotEraseTheCard);
  RUN(testSecureEraseWithoutAnEraseHookKeepsTheVolume);
  RUN(testSecureEraseRefusalDoesNotInitTheCard);
  RUN(testHotPlugFallsBackAndReturnsToTheCard);
  RUN(testInterruptedSdFormatNeedsAnotherFormat);
  RUN(testOpenKeepsTheCardPresenceHonest);
  RUN(testWaitForCardEventWithoutAHookIsFalse);
  RUN(testStagingRecordRoundTrip);
  RUN(testStagingGeometryKeepsTheVolumeShort);
  RUN(testStagingGeometryClampsAndDisables);
  RUN(testStagingSectorsAreEncryptedAndDistinct);
  RUN(testStagingCapsMaxFile);
  RUN(testStagingSurvivesASecureErase);
  RUN(testStagingResumeDecision);
  RUN(testLayoutMismatchNeedsFormat);

  if (failures != 0) {
    std::fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("storage sd test: PASS\n");
  return 0;
}

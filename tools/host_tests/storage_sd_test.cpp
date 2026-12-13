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
//
// Hot-plug and debounce are phase 3; this test deliberately has no clock and no
// card event. docs/SD_STORAGE_PLAN.md 6.2/6.3 and 9 define the behaviour.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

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

StoragePlatform fakePlatform()
{
  StoragePlatform platform;
  platform.ctx = &g_platform;
  platform.region = &viewRegion;
  platform.cipher = &openSslCipher;
  platform.wrapper = &openSslWrapper;
  platform.master_key = &fakeMasterKey;

  if (g_platform.sd_hooks) {
    platform.sd.ctx = &g_platform;
    platform.sd.init = &sdInit;
    platform.sd.sector_count = &sdSectorCount;
    platform.sd.read = &sdRead;
    platform.sd.write = &sdWrite;
    platform.sd.sync = &sdSync;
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
  explicit Fixture(bool detect_pin = true, bool sd_hooks = true)
  {
    flash = new storage::test::FakeFlashRegion(kInternalBytes);
    sd = new FakeSdCard(kSdBytes);
    g_platform.flash = flash;
    g_platform.sd = sd;
    g_platform.region_gone = false;
    g_platform.raw_card_level = true;
    g_platform.sd_hooks = sd_hooks;
    g_platform.detect_pin = detect_pin;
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

  storage::test::FakeFlashRegion* flash;
  FakeSdCard* sd;
  std::unique_ptr<StorageManager> manager;
};

// ------------------------------------------------------------------ tests --

storage::SdCardOps cardOps()
{
  storage::SdCardOps ops;
  ops.ctx = &g_platform;
  ops.init = &sdInit;
  ops.sector_count = &sdSectorCount;
  ops.read = &sdRead;
  ops.write = &sdWrite;
  ops.sync = &sdSync;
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

}  // namespace

int main()
{
  RUN(testSdBackendRejectsIncompleteOps);
  RUN(testSdBackendPropagatesInitError);
  RUN(testSdBackendRejectsTinyCard);
  RUN(testSdBackendChecksRanges);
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
  RUN(testFormatSdNeedsConfirmation);
  RUN(testFormatSdWithoutASlotKeepsTheOpenVolume);
  RUN(testFormatSdWithAnEmptySocketTouchesNothing);
  RUN(testFormatActiveWithoutAnOpenVolumeIsRefused);
  RUN(testOpenInternalKeepsTheCardVerdict);
  RUN(testFormatActiveFollowsTheOpenVolume);

  if (failures != 0) {
    std::fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("storage sd test: PASS\n");
  return 0;
}

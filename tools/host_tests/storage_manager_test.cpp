// Host tests for StorageManager: the internal volume's lifecycle.
//
// Runs the real StorageManager over a fake 4 KB-erase NOR flash and an OpenSSL
// cipher, so the rules that decide whether a user's volume survives get checked
// without a board:
//
//   * a blank medium is reported, never silently formatted,
//   * a read error is not a blank medium,
//   * a format interrupted between the two header writes is not mounted,
//   * a foreign volume is not overwritten,
//   * what readSectors() returns is what writeSectors() wrote, and the medium
//     holds ciphertext meanwhile.
//
// docs/SD_STORAGE_PLAN.md 4.3/4.4 define the
// behaviour.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "storage/KeyStore.h"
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

using storage::HeaderSecrets;
using storage::StorageBackend;
using storage::StorageError;
using storage::StorageManager;
using storage::StoragePlatform;
using storage::StorageState;
using storage::StorageStatus;
using storage::StorageTarget;

// Same shape as the SuperMini's storage partition: a whole number of 4 KB
// blocks, large enough for the 16-sector header area.
constexpr uint32_t kPartitionBytes = 1024 * 1024;

// ---------------------------------------------------------------- platform --

// The platform hooks are plain function pointers with no per-call context, so
// the fake region and the master key live at file scope for the duration of one
// test. Each test builds a fresh fixture, which resets both.
struct PlatformState {
  storage::test::FakeFlashRegion* flash = nullptr;
  uint8_t master_key[storage::kMasterKeyBytes] = {};
  bool region_gone = false;
};

PlatformState g_platform;

// Non-owning view of a FakeFlashRegion. StorageManager deletes its FlashRegion,
// so handing out the test's object would free it twice; this wrapper forwards
// and dies alone. The test keeps the fake and can still inspect the bytes.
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

storage::KeyWrapper* openSslWrapper(void*,
                                    const uint8_t master_key[storage::kMasterKeyBytes])
{
  return new storage::host::OpenSslKeyWrapper(master_key);
}

storage::KeyStoreStatus fakeMasterKey(void*, uint8_t* out)
{
  std::memcpy(out, g_platform.master_key, storage::kMasterKeyBytes);
  return storage::KeyStoreStatus::kOk;
}

StoragePlatform fakePlatform()
{
  StoragePlatform platform;
  platform.ctx = &g_platform;
  platform.region = &viewRegion;
  platform.cipher = &openSslCipher;
  platform.wrapper = &openSslWrapper;
  platform.master_key = &fakeMasterKey;
  return platform;
}

// A master key that depends on the seed, so "another device" is a different key
// rather than a different code path.
void setMasterKey(uint8_t seed)
{
  for (size_t i = 0; i < storage::kMasterKeyBytes; i++) {
    g_platform.master_key[i] = static_cast<uint8_t>(seed + i * 7);
  }
}

struct Fixture {
  Fixture()
  {
    flash = new storage::test::FakeFlashRegion(kPartitionBytes);
    g_platform.flash = flash;
    g_platform.region_gone = false;
    setMasterKey(0x31);
  }

  ~Fixture()
  {
    manager.close();
    // The manager deleted its RegionView; the fake is the test's.
    g_platform.flash = nullptr;
    delete flash;
  }

  StorageManager& mgr() { return manager; }

  storage::test::FakeFlashRegion* flash;
  StorageManager manager{fakePlatform()};
};

// Writes a marker pattern into the first volume sectors so a dump of the raw
// medium can be searched for plaintext.
//
// Returns false if any write failed, so the caller cannot pass by writing
// nothing: a regression in the XTS or range path would otherwise turn "the
// plaintext is not on the medium" into a test that never wrote anything.
//
// A 1 MB volume is 2016 sectors, and writing all of them through a single 4 KB
// cache costs 2016 erases, so 64 sectors is the compromise: enough to cover
// several erase blocks, cheap enough to keep the suite fast.
bool fillVolume(StorageManager& mgr, const uint8_t* pattern, size_t len)
{
  std::vector<uint8_t> sector(storage::kSectorSize);
  const uint32_t limit = 64;
  for (uint32_t lba = 0; lba < limit && lba < mgr.volumeSectors(); lba++) {
    for (size_t i = 0; i < sector.size(); i++) {
      sector[i] = pattern[(lba * sector.size() + i) % len];
    }
    if (mgr.writeSectors(lba, sector.data(), 1) != storage::kStorageOk) {
      return false;
    }
  }
  return true;
}

bool mediumContains(const storage::test::FakeFlashRegion* flash, const void* needle,
                    size_t len)
{
  return flash->contains(needle, len);
}

// ------------------------------------------------------------------- tests --

void testBlankMediumIsReportedNotFormatted()
{
  Fixture f;
  const uint64_t erases_before = f.flash->eraseCount();
  const uint64_t programs_before = f.flash->programCount();

  const int err = f.mgr().open(StorageTarget::kActive);
  CHECK(err == storage::kStorageErrNoVolume);
  CHECK(f.mgr().state() == StorageState::kNeedsFormat);
  // The partition is readable and its geometry is known, so the caller can size
  // a rebuild. What is absent is a mounted volume: volumeSectors() stays 0 until
  // a key is installed, because a capacity with no readable sector behind it is
  // worse than no capacity at all.
  CHECK(f.mgr().backend() == StorageBackend::kInternal);
  CHECK(f.mgr().volumeSectors() == 0);
  CHECK(f.mgr().drive()[0] == '0');
  CHECK(f.mgr().drive()[1] == ':');

  // Opening must not erase or program a single byte. This is the whole
  // difference between "report a blank disk" and "format a disk that failed to
  // read". (The blank medium is read, and that is fine: reads are how the header
  // is discovered in the first place.)
  CHECK(f.flash->eraseCount() == erases_before);
  CHECK(f.flash->programCount() == programs_before);
  CHECK(f.flash->regionIsErased(0, kPartitionBytes));
}

void testFormatThenRoundTrip()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  CHECK(f.mgr().state() == StorageState::kReady);

  const uint32_t sectors = f.mgr().volumeSectors();
  CHECK(sectors == (kPartitionBytes / storage::kSectorSize) -
                       storage::kHeaderSectors);

  std::vector<uint8_t> want(storage::kSectorSize * 4);
  for (size_t i = 0; i < want.size(); i++) {
    want[i] = static_cast<uint8_t>(0xC0 + i);
  }
  CHECK(f.mgr().writeSectors(10, want.data(), 4) == storage::kStorageOk);
  CHECK(f.mgr().flush() == storage::kStorageOk);

  std::vector<uint8_t> got(want.size(), 0);
  CHECK(f.mgr().readSectors(10, got.data(), 4) == storage::kStorageOk);
  CHECK(std::memcmp(got.data(), want.data(), want.size()) == 0);
}

void testCiphertextOnMedium()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);

  // A marker FatFS-shaped enough to be recognisable in a dump: a filesystem
  // signature plus a file name. Neither may appear in the raw flash.
  static const uint8_t kMarker[] = "README.TXT\xEB\x3C\x90" "FAT16   ";
  CHECK(fillVolume(f.mgr(), kMarker, sizeof(kMarker) - 1));
  CHECK(f.mgr().flush() == storage::kStorageOk);

  CHECK(!mediumContains(f.flash, "README.TXT", 10));
  CHECK(!mediumContains(f.flash, "\xEB\x3C\x90", 3));
  CHECK(!mediumContains(f.flash, kMarker, sizeof(kMarker) - 1));
}

void testReopenFindsTheSameVolume()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);

  std::vector<uint8_t> want(storage::kSectorSize, 0x5A);
  CHECK(f.mgr().writeSectors(7, want.data(), 1) == storage::kStorageOk);
  CHECK(f.mgr().flush() == storage::kStorageOk);

  // A reboot: same flash, fresh manager and header store.
  f.mgr().close();
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  CHECK(f.mgr().state() == StorageState::kReady);

  std::vector<uint8_t> got(storage::kSectorSize, 0);
  CHECK(f.mgr().readSectors(7, got.data(), 1) == storage::kStorageOk);
  CHECK(std::memcmp(got.data(), want.data(), want.size()) == 0);
}

void testHeaderAreaIsNotAddressable()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);

  const uint32_t sectors = f.mgr().volumeSectors();
  std::vector<uint8_t> buf(storage::kSectorSize, 0);
  // The header sectors sit past the volume, and the caller asked for them: that
  // is a range error, not a medium failure. Keeping the two apart is what lets
  // the MSC callback answer ILLEGAL REQUEST instead of MEDIUM ERROR.
  CHECK(f.mgr().readSectors(sectors, buf.data(), 1) ==
        storage::kStorageErrRange);
  CHECK(f.mgr().writeSectors(sectors, buf.data(), 1) ==
        storage::kStorageErrRange);
  CHECK(f.mgr().readSectors(0xFFFFFF, buf.data(), 1) ==
        storage::kStorageErrRange);
  // An LBA inside the volume whose count runs past the end is the same error.
  CHECK(f.mgr().readSectors(sectors - 1, buf.data(), 2) ==
        storage::kStorageErrRange);
  // The last sector on its own is still readable.
  CHECK(f.mgr().readSectors(sectors - 1, buf.data(), 1) == storage::kStorageOk);
}

void testUnreadableMediumIsNotFormatted()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);

  f.mgr().close();
  const uint64_t erases_before = f.flash->eraseCount();

  // Every read fails: the bus dropped the card, or the partition is gone.
  f.flash->failReadsAfter(0);
  const int err = f.mgr().open(StorageTarget::kActive);
  CHECK(err == storage::kStorageErrIo);
  CHECK(f.mgr().state() == StorageState::kError);
  CHECK(f.flash->eraseCount() == erases_before);
  f.flash->clearFaults();

  // Once the medium answers again the volume is intact.
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
}

void testInterruptedFormatNeedsRebuild()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().close();

  // A power cut inside the second header write of a rebuild: the FORMATTING
  // header is on the medium, the cleared one is not. Reach that state the way a
  // power cut would, by letting the first header write land and the rest fail.
  f.flash->failWritesAfter(2);
  const int err = f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr);
  CHECK(err != storage::kStorageOk);
  CHECK(f.mgr().state() == StorageState::kNeedsFormat ||
        f.mgr().state() == StorageState::kError);
  f.flash->clearFaults();

  // Whatever the failure left behind, the next open must not report a healthy
  // volume: an interrupted format leaves a filesystem nobody can trust.
  const int reopened = f.mgr().open(StorageTarget::kActive);
  CHECK(reopened == storage::kStorageErrNeedsFormat ||
        reopened == storage::kStorageErrNoVolume ||
        reopened == storage::kStorageErrIo);
  CHECK(f.mgr().state() != StorageState::kReady);

  // And a rebuild gets the volume back.
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  CHECK(f.mgr().state() == StorageState::kReady);
}

void testForeignVolumeIsNotOverwritten()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);

  std::vector<uint8_t> want(storage::kSectorSize, 0xA5);
  CHECK(f.mgr().writeSectors(3, want.data(), 1) == storage::kStorageOk);
  CHECK(f.mgr().flush() == storage::kStorageOk);
  f.mgr().close();

  // Another device: same flash, different master key. The header is well formed
  // but does not authenticate, which is "foreign", not "blank".
  setMasterKey(0x99);
  const uint64_t erases_before = f.flash->eraseCount();
  const int err = f.mgr().open(StorageTarget::kActive);
  CHECK(err == storage::kStorageErrForeign);
  CHECK(f.mgr().state() == StorageState::kForeign);
  CHECK(f.flash->eraseCount() == erases_before);

  // The right key still opens the volume, so nothing was destroyed.
  f.mgr().close();
  setMasterKey(0x31);
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
  std::vector<uint8_t> got(storage::kSectorSize, 0);
  CHECK(f.mgr().readSectors(3, got.data(), 1) == storage::kStorageOk);
  CHECK(std::memcmp(got.data(), want.data(), want.size()) == 0);
}

// A volume written by another device must not be silently adopted: format() is
// the only path that replaces it, and it mints a new volume key.
void testFormatReplacesAForeignVolume()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().close();

  setMasterKey(0x99);
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrForeign);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  CHECK(f.mgr().state() == StorageState::kReady);
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
}

void testFormatResolvesTheActiveTargetLikeOpen()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);

  // This fixture has no SD backend, so kActive resolves to the internal
  // volume. A caller that formats "the active volume" must get that volume
  // rather than silently falling through to nothing.
  CHECK(f.mgr().format(StorageTarget::kActive, true, nullptr, nullptr) ==
        storage::kStorageOk);
  CHECK(f.mgr().state() == StorageState::kReady);
  CHECK(f.mgr().backend() == StorageBackend::kInternal);
}

void testFormatWithoutAPartitionReportsAbsent()
{
  Fixture f;
  g_platform.region_gone = true;
  // No partition is not a broken medium: open() says kAbsent, and format() has
  // to agree or the boot path logs a false alarm on a board built without the
  // storage partition.
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageErrNoMedium);
  CHECK(f.mgr().state() == StorageState::kAbsent);
}

void testFormatRequiresConfirmation()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  const uint64_t erases_before = f.flash->eraseCount();

  CHECK(f.mgr().format(StorageTarget::kInternal, false, nullptr, nullptr) ==
        storage::kStorageErrInvalid);
  CHECK(f.flash->eraseCount() == erases_before);
  CHECK(f.mgr().state() != StorageState::kReady);
}

// The hook stands in for f_mkfs: it must be able to write through the manager
// while format() is still running, because that is what the diskio driver does.
//
// It also records the geometry it sees. f_mkfs asks the diskio layer for
// GET_SECTOR_COUNT before writing the first sector, so a manager that reports
// zero sectors from inside the hook makes every rebuild fail with
// FR_MKFS_ABORTED. That is exactly what happened when mscSpike kept its own copy
// of the size and filled it in after format() returned.
struct MkfsProbe {
  int calls = 0;
  uint32_t sectors_seen = 0;
  storage::StorageState state_seen = storage::StorageState::kAbsent;
};

bool mkfsHook(void* ctx, StorageManager* mgr)
{
  auto* probe = static_cast<MkfsProbe*>(ctx);
  probe->calls++;
  probe->sectors_seen = mgr->volumeSectors();
  probe->state_seen = mgr->state();

  // A FAT-ish boot sector at LBA 0 and a root directory sector at LBA 1.
  std::vector<uint8_t> boot(storage::kSectorSize, 0);
  boot[0] = 0xEB;
  boot[1] = 0x3C;
  boot[2] = 0x90;
  std::memcpy(boot.data() + 54, "FAT16   ", 8);
  if (mgr->writeSectors(0, boot.data(), 1) != storage::kStorageOk) {
    return false;
  }
  std::vector<uint8_t> root(storage::kSectorSize, 0);
  std::memcpy(root.data(), "TOOTHBRIDGE", 11);
  return mgr->writeSectors(1, root.data(), 1) == storage::kStorageOk;
}

void testMkfsHookWritesThroughTheVolume()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);

  MkfsProbe probe;
  const uint32_t expected = (kPartitionBytes / storage::kSectorSize) -
                            storage::kHeaderSectors;
  CHECK(f.mgr().format(StorageTarget::kInternal, true, &mkfsHook, &probe) ==
        storage::kStorageOk);
  CHECK(probe.calls == 1);
  CHECK(f.mgr().state() == StorageState::kReady);

  // The geometry has to be live from inside the hook, not just after format()
  // returns. f_mkfs reads it through the diskio driver before it writes anything,
  // so a zero here is a rebuild that always aborts on the device.
  CHECK(probe.sectors_seen == expected);
  CHECK(probe.state_seen == StorageState::kReady);

  // What the hook wrote is readable through the same manager, and is not on the
  // medium in the clear.
  std::vector<uint8_t> boot(storage::kSectorSize, 0);
  CHECK(f.mgr().readSectors(0, boot.data(), 1) == storage::kStorageOk);
  CHECK(boot[0] == 0xEB);
  CHECK(std::memcmp(boot.data() + 54, "FAT16   ", 8) == 0);
  CHECK(!mediumContains(f.flash, "FAT16", 5));
  CHECK(!mediumContains(f.flash, "TOOTHBRIDGE", 11));

  // The FORMATTING flag was cleared: a reopen mounts without asking.
  f.mgr().close();
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageOk);
}

// Flash encryption covers the internal partition only. The command keeps XTS
// on for the card, skips it for the internal volume when the partition table
// says the hardware encrypts it, and reports the volume as encrypted either
// way. The volume header records which layer encrypted the data, so switching
// the same medium between the two modes asks for a format instead of mounting
// a FAT whose bytes are in the other layer.
void testHardwareEncryptedInternalSkipsSoftwareXts()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  g_platform.flash = &flash;
  g_platform.region_gone = false;
  setMasterKey(0x31);

  StoragePlatform platform = fakePlatform();
  platform.encrypt_data = true;
  platform.internal_data_encrypted_by_platform = true;
  {
    StorageManager mgr(platform);
    CHECK(mgr.open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
    CHECK(mgr.format(StorageTarget::kInternal, true, nullptr, nullptr) ==
          storage::kStorageOk);
    CHECK(mgr.status().encrypted);

    std::vector<uint8_t> want(storage::kSectorSize, 0xA7);
    CHECK(mgr.writeSectors(10, want.data(), 1) == storage::kStorageOk);
    CHECK(mgr.flush() == storage::kStorageOk);
    // No XTS on this backend: the raw medium holds the plaintext, because the
    // flash layer is what encrypts it.
    CHECK(mediumContains(&flash, want.data(), want.size()));

    std::vector<uint8_t> got(storage::kSectorSize, 0);
    CHECK(mgr.readSectors(10, got.data(), 1) == storage::kStorageOk);
    CHECK(std::memcmp(got.data(), want.data(), want.size()) == 0);
  }

  // The same medium under a build that expects software XTS. The header says
  // the data was not XTS-encrypted, so the volume is rejected before FatFS can
  // mount garbage.
  platform.internal_data_encrypted_by_platform = false;
  {
    StorageManager mgr(platform);
    CHECK(mgr.open(StorageTarget::kActive) == storage::kStorageErrNeedsFormat);
    CHECK(!mgr.status().encrypted);

    CHECK(mgr.format(StorageTarget::kInternal, true, nullptr, nullptr) ==
          storage::kStorageOk);
    CHECK(mgr.status().encrypted);

    std::vector<uint8_t> want(storage::kSectorSize, 0xB3);
    CHECK(mgr.writeSectors(11, want.data(), 1) == storage::kStorageOk);
    CHECK(mgr.flush() == storage::kStorageOk);
    CHECK(!mediumContains(&flash, want.data(), want.size()));
  }

  // A debug build that turns the software layer off without a hardware layer
  // writes plaintext, must not claim the volume is encrypted, and rejects the
  // XTS-formatted volume from the previous step.
  platform.internal_data_encrypted_by_platform = false;
  platform.encrypt_data = false;
  {
    StorageManager mgr(platform);
    CHECK(mgr.open(StorageTarget::kActive) == storage::kStorageErrNeedsFormat);
    CHECK(mgr.format(StorageTarget::kInternal, true, nullptr, nullptr) ==
          storage::kStorageOk);
    CHECK(!mgr.status().encrypted);

    std::vector<uint8_t> want(storage::kSectorSize, 0xC5);
    CHECK(mgr.writeSectors(12, want.data(), 1) == storage::kStorageOk);
    CHECK(mgr.flush() == storage::kStorageOk);
    CHECK(mediumContains(&flash, want.data(), want.size()));
  }

  // Adding flash encryption underneath a plaintext volume keeps it mountable:
  // the header records the software layer, not the hardware one.
  platform.internal_data_encrypted_by_platform = true;
  {
    StorageManager mgr(platform);
    CHECK(mgr.open(StorageTarget::kActive) == storage::kStorageOk);
    CHECK(mgr.status().encrypted);
  }

  g_platform.flash = nullptr;
}

// A rebuild has to be able to run on a blank medium without anyone having told
// the manager how big the volume is: the geometry comes from the partition, not
// from a caller-supplied value.
void testRebuildKnowsGeometryWithoutAPriorOpen()
{
  Fixture f;
  // No open() at all - straight to format, the way a first boot in a new build
  // would if the caller skipped the open.
  MkfsProbe probe;
  CHECK(f.mgr().format(StorageTarget::kInternal, true, &mkfsHook, &probe) ==
        storage::kStorageOk);
  CHECK(probe.sectors_seen == f.mgr().volumeSectors());
  CHECK(probe.sectors_seen != 0);
}

void testMkfsFailureLeavesTheVolumeUnmounted()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);

  struct Failing {
    static bool hook(void*, StorageManager*) { return false; }
  };
  CHECK(f.mgr().format(StorageTarget::kInternal, true, &Failing::hook, nullptr) ==
        storage::kStorageErrIo);
  CHECK(f.mgr().state() == StorageState::kNeedsFormat);
  CHECK(f.mgr().sectors() == nullptr);

  // The header still says FORMATTING, so the next open does not pretend the
  // half-written filesystem is usable.
  const int reopened = f.mgr().open(StorageTarget::kActive);
  CHECK(reopened != storage::kStorageOk);
  CHECK(f.mgr().state() != StorageState::kReady);
}

void testNoPartitionIsNotAnError()
{
  Fixture f;
  g_platform.region_gone = true;
  const int err = f.mgr().open(StorageTarget::kActive);
  CHECK(err == storage::kStorageErrNoMedium);
  CHECK(f.mgr().state() == StorageState::kAbsent);
  CHECK(f.mgr().volumeSectors() == 0);
  CHECK(f.mgr().readSectors(0, nullptr, 0) == storage::kStorageErrNotReady);
}

void testSdTargetWithoutABackendIsNoMedium()
{
  // This fixture installs no SD hooks: the board has no slot. Both operations
  // must answer "no medium", not "unsupported" - a caller distinguishes "this
  // board cannot" from "this card cannot".
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kSd) == storage::kStorageErrNoMedium);
  CHECK(f.mgr().status().sd_state == StorageState::kAbsent);
  f.mgr().close();
  CHECK(f.mgr().format(StorageTarget::kSd, true, nullptr, nullptr) ==
        storage::kStorageErrNoMedium);
}

void testStatusReportsGeometry()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);

  const storage::StorageStatus st = f.mgr().status();
  CHECK(st.backend == StorageBackend::kInternal);
  CHECK(st.state == StorageState::kReady);
  CHECK(st.encrypted);
  CHECK(!st.sd_present);
  CHECK(st.sd_state == StorageState::kAbsent);
  CHECK(st.volume_sectors == f.mgr().volumeSectors());
  CHECK(st.total_bytes ==
        static_cast<uint64_t>(f.mgr().volumeSectors()) * storage::kSectorSize);

  // 8 KB of the partition belongs to the header area and must not be advertised.
  CHECK(st.total_bytes == kPartitionBytes - storage::kHeaderSectors * 512);

  // Free space is whatever the filesystem reported last, and max_file is that
  // minus the room FatFS needs for its own metadata.
  f.mgr().setFreeBytes(400 * 1024);
  const storage::StorageStatus after = f.mgr().status();
  CHECK(after.free_bytes == 400 * 1024);
  CHECK(after.max_file == 400 * 1024 - storage::kFatMetadataMarginBytes);

  // Below the margin there is no usable file, but the number never underflows.
  f.mgr().setFreeBytes(1024);
  CHECK(f.mgr().status().max_file == 0);
}

void testCloseIsIdempotentAndDropsTheKey()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  CHECK(f.mgr().sectors() != nullptr);

  f.mgr().close();
  CHECK(f.mgr().sectors() == nullptr);
  CHECK(f.mgr().state() == StorageState::kAbsent);
  CHECK(f.mgr().backend() == StorageBackend::kNone);
  CHECK(f.mgr().readSectors(0, nullptr, 1) == storage::kStorageErrNotReady);

  f.mgr().close();
  CHECK(f.mgr().state() == StorageState::kAbsent);
}

void testNullArgumentsAreRejected()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);

  CHECK(f.mgr().readSectors(0, nullptr, 1) == storage::kStorageErrInvalid);
  CHECK(f.mgr().writeSectors(0, nullptr, 1) == storage::kStorageErrInvalid);
  // A zero-length call is legal and does nothing.
  CHECK(f.mgr().readSectors(0, nullptr, 0) == storage::kStorageOk);
  CHECK(f.mgr().writeSectors(0, nullptr, 0) == storage::kStorageOk);
}

void testFormatRefusesWhenTheMediumIsUnreadable()
{
  Fixture f;
  CHECK(f.mgr().open(StorageTarget::kActive) == storage::kStorageErrNoVolume);
  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
  f.mgr().close();

  // A medium that cannot be erased must not end up half formatted: format()
  // reports an error and the volume stays unopened rather than kReady.
  f.flash->failErasesAfter(0);
  const int err = f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr);
  CHECK(err != storage::kStorageOk);
  CHECK(f.mgr().state() != StorageState::kReady);
  f.flash->clearFaults();

  CHECK(f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr) ==
        storage::kStorageOk);
}

// A format holds the manager lock for its whole run (f_mkfs is inside it). The
// USB MSC callback must not block on that lock: it would stall the TinyUSB task,
// and HID with it, for the minutes a secure erase can take. tryReadSectors()
// answers NOT READY instead. The hook below parks the formatter inside format()
// so the test can call tryReadSectors() while the lock is definitely held.
struct BlockingMkfs {
  std::atomic<bool> entered{false};
  std::atomic<bool> release{false};

  static bool hook(void* ctx, StorageManager*)
  {
    auto* self = static_cast<BlockingMkfs*>(ctx);
    self->entered.store(true, std::memory_order_release);
    while (!self->release.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  }
};

void testTryReadDoesNotWaitForAFormat()
{
  Fixture f;
  BlockingMkfs blocker;
  int format_err = -1;

  std::thread formatter([&] {
    format_err = f.mgr().format(StorageTarget::kInternal, true,
                                &BlockingMkfs::hook, &blocker);
  });
  while (!blocker.entered.load(std::memory_order_acquire)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  std::vector<uint8_t> sector(storage::kSectorSize, 0x5A);
  CHECK(f.mgr().tryReadSectors(0, sector.data(), 1) ==
        storage::kStorageErrNotReady);

  blocker.release.store(true, std::memory_order_release);
  formatter.join();
  CHECK(format_err == storage::kStorageOk);
  // The non-blocking path is only special while another operation owns the
  // lock; afterwards it behaves like readSectors().
  CHECK(f.mgr().tryReadSectors(0, sector.data(), 1) == storage::kStorageOk);
}

// FILE_CAPS is answered from the packet task. It needs the same non-blocking
// rule as the MSC read path: a format holds the lock for its whole run, and a
// snapshot taken only after the operation finishes is the one that must report
// the new geometry.
void testTryStatusDoesNotWaitForAFormat()
{
  Fixture f;
  BlockingMkfs blocker;

  std::thread formatter([&] {
    f.mgr().format(StorageTarget::kInternal, true, &BlockingMkfs::hook,
                   &blocker);
  });
  while (!blocker.entered.load(std::memory_order_acquire)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  StorageStatus st;
  CHECK(!f.mgr().tryStatus(&st));

  blocker.release.store(true, std::memory_order_release);
  formatter.join();
  CHECK(f.mgr().tryStatus(&st));
  CHECK(st.state == StorageState::kReady);
  // The capability is part of the snapshot, so callers do not need a second
  // locking call to learn it. The internal-only fixture has no erase hook.
  CHECK(!st.supports_secure_erase);
}

bool failingRandomFiller(void*, size_t)
{
  return false;
}

// A failed RNG must stop the format before the medium is touched: no erase,
// no pre-erase marker and no half-written header.
void testFormatFailsClosedWhenRngFails()
{
  Fixture f;
  storage::KeyStore hook;
  CHECK(hook.setRandomFillerForTest(failingRandomFiller));
  const uint64_t erases_before = f.flash->eraseCount();
  const uint64_t programs_before = f.flash->programCount();

  const int err = f.mgr().format(StorageTarget::kInternal, true, nullptr, nullptr);
  CHECK(err == storage::kStorageErrCrypto);
  CHECK(f.mgr().state() == StorageState::kError);
  CHECK(f.flash->eraseCount() == erases_before);
  CHECK(f.flash->programCount() == programs_before);
  CHECK(f.flash->regionIsErased(0, kPartitionBytes));

  CHECK(hook.setRandomFillerForTest(nullptr));
}

void testDriveName()
{
  Fixture f;
  f.mgr().setDrive("1:");
  CHECK(std::strcmp(f.mgr().drive(), "1:") == 0);

  // The manager only ever exposes "N:", so a future second volume cannot inherit
  // a path with a slash in it by accident.
  f.mgr().setDrive("2:anything");
  CHECK(std::strcmp(f.mgr().drive(), "2:") == 0);

  f.mgr().setDrive(nullptr);
  CHECK(f.mgr().drive()[0] == '\0');
}

}  // namespace

int main()
{
  RUN(testBlankMediumIsReportedNotFormatted);
  RUN(testFormatThenRoundTrip);
  RUN(testCiphertextOnMedium);
  RUN(testReopenFindsTheSameVolume);
  RUN(testHeaderAreaIsNotAddressable);
  RUN(testUnreadableMediumIsNotFormatted);
  RUN(testInterruptedFormatNeedsRebuild);
  RUN(testForeignVolumeIsNotOverwritten);
  RUN(testFormatReplacesAForeignVolume);
  RUN(testFormatResolvesTheActiveTargetLikeOpen);
  RUN(testFormatWithoutAPartitionReportsAbsent);
  RUN(testFormatRequiresConfirmation);
  RUN(testRebuildKnowsGeometryWithoutAPriorOpen);
  RUN(testHardwareEncryptedInternalSkipsSoftwareXts);
  RUN(testMkfsHookWritesThroughTheVolume);
  RUN(testMkfsFailureLeavesTheVolumeUnmounted);
  RUN(testNoPartitionIsNotAnError);
  RUN(testSdTargetWithoutABackendIsNoMedium);
  RUN(testStatusReportsGeometry);
  RUN(testCloseIsIdempotentAndDropsTheKey);
  RUN(testNullArgumentsAreRejected);
  RUN(testFormatRefusesWhenTheMediumIsUnreadable);
  RUN(testTryReadDoesNotWaitForAFormat);
  RUN(testTryStatusDoesNotWaitForAFormat);
  RUN(testFormatFailsClosedWhenRngFails);
  RUN(testDriveName);

  if (failures != 0) {
    std::fprintf(stderr, "storage manager: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("storage manager: PASS\n");
  return 0;
}

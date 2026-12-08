#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>

#include "storage/BlockDevice.h"
#include "storage/InternalBackend.h"
#include "storage/KeyStore.h"
#include "storage/SecureBlockDevice.h"
#include "storage/StorageCrypto.h"
#include "storage/VolumeHeader.h"

namespace storage {

enum class StorageBackend { kNone, kInternal, kSd };

enum class StorageState {
  kAbsent,       // no medium: not opened yet, or the partition is not there
  kReady,        // volume open, sectors readable
  kNeedsFormat,  // a medium exists but carries no volume this device can open
  kForeign,      // a volume exists but was written with another device key
  kError,        // the medium or the crypto layer failed
};

enum class StorageTarget { kActive, kInternal, kSd };

struct StorageStatus {
  StorageBackend backend = StorageBackend::kNone;
  StorageState state = StorageState::kAbsent;
  bool sd_present = false;
  bool encrypted = false;
  uint32_t volume_sectors = 0;
  uint64_t total_bytes = 0;
  uint64_t free_bytes = 0;
  // Largest file that fits: the smaller of the volume and the last reported
  // free space, less the FatFS metadata margin below. Zero until either is
  // known.
  uint64_t max_file = 0;
};

// Room a file must leave free for FatFS itself: FAT copies, the root directory
// and cluster growth. A file that exactly fills the free count fails partway
// through and leaves a partial file, so max_file keeps this back.
inline constexpr uint64_t kFatMetadataMarginBytes = 64 * 1024;

// esp_err_t-shaped codes, so mscSpike can return them without this component
// depending on ESP-IDF. The numeric values deliberately do not collide with
// ESP_ERR_*.
enum StorageError {
  kStorageOk = 0,
  kStorageErrInvalid = 0x2A01,    // bad argument, or nothing is open
  kStorageErrNoMedium = 0x2A02,   // no backend of that kind on this board
  kStorageErrNoVolume = 0x2A03,   // medium present, carries no volume header
  kStorageErrForeign = 0x2A04,    // header belongs to another device or key
  kStorageErrNeedsFormat = 0x2A05,
  kStorageErrIo = 0x2A06,         // medium I/O failed
  kStorageErrCrypto = 0x2A07,     // master key, KDF or cipher failure
  kStorageErrUnsupported = 0x2A08,
  kStorageErrNotReady = 0x2A09,
  // The sector range is outside the volume. Distinct from kStorageErrIo: a
  // caller that asked for the wrong LBA has a bug, a caller whose medium
  // stopped answering has a hardware problem, and the two need different
  // messages (and different SCSI sense codes).
  kStorageErrRange = 0x2A0A,
};

// Human-readable name for a StorageError, used in boot and rebuild log lines.
const char* StorageErrorName(int err);

// Random values for a fresh volume. A free function so the RNG lives in one
// place (KeyStore.h -> FillRandom) and a test can pin the bytes.
void FillHeaderSecrets(HeaderSecrets* out);

// Everything StorageManager needs from the platform:
//
//   * a FlashRegion to find the internal storage partition,
//   * factories for the XTS cipher and the key wrapper, because the device uses
//     mbedTLS and the host tests use OpenSSL,
//   * a master key source, because NVS is not available on a host.
//
// A clock and an event source are deliberately absent: phase 1 has no timed
// path, and a hook nothing reads rots. Phase 3 adds them together with the card
// detection state machine that needs them.
//
// Plain function pointers, so a host test can build a manager without linking
// IDF. StorageManagerDevice.cpp provides the device set; the host tests install
// their own.
struct StoragePlatform {
  using RegionSource = FlashRegion* (*)(void* ctx);
  using CipherFactory = XtsCipher* (*)(void* ctx);
  using WrapperFactory = KeyWrapper* (*)(void* ctx,
                                         const uint8_t master_key[kMasterKeyBytes]);
  using MasterKeySource = KeyStoreStatus (*)(void* ctx, uint8_t* out);

  void* ctx = nullptr;
  RegionSource region = nullptr;        // nullptr when the partition is absent
  CipherFactory cipher = nullptr;       // returns a new cipher; manager owns it
  WrapperFactory wrapper = nullptr;     // returns a new wrapper; manager owns it
  MasterKeySource master_key = nullptr; // fills kMasterKeyBytes
};

// Owns the one active volume: backend, header, XTS layer, geometry.
//
// Phase 1 scope (docs/SD_STORAGE_HANDOFF.md 3.2): internal volume only. SD is
// reported as absent; the target-selection code paths exist so phase 2 adds a
// backend instead of rewriting the manager.
//
// Two invariants drive the design:
//
//   * Nothing outside this class sees ciphertext or a raw header sector.
//     readSectors/writeSectors go through SecureBlockDevice, which refuses the
//     16 header sectors; the header itself is only ever touched here.
//   * A medium that fails an I/O operation is never formatted. A read error
//     means the bus or the card is unhappy, not that the disk is blank, and
//     answering it with a format is how a user's volume gets destroyed.
class StorageManager {
 public:
  StorageManager(StoragePlatform platform, const char* drive = "0:");
  ~StorageManager();
  StorageManager(const StorageManager&) = delete;
  StorageManager& operator=(const StorageManager&) = delete;

  // Opens `target` and returns a StorageError. kActive means "the volume this
  // build prefers", which in phase 1 is the internal one.
  //
  // open() never destroys anything. A medium that reports kNoVolume (blank or
  // never formatted), kNeedsFormat (a format was interrupted) or kForeign (a
  // volume written with another master key) is reported as such, and the caller
  // decides whether to rebuild. For the internal volume that decision is
  // "always rebuild", but it stays visible in the caller instead of hidden in
  // an open() that formats.
  int open(StorageTarget target);

  // Drops the volume key and detaches the backend. Safe to call twice.
  void close();

  StorageStatus status() const;
  uint32_t volumeSectors() const;
  StorageBackend backend() const;
  StorageState state() const;

  // "0:" for FatFS. This is the only copy of the drive letter: the manager
  // owns it, and every path builder asks here instead of keeping its own.
  //
  // The returned pointer stays valid until the next setDrive(), which the boot
  // path calls exactly once, before anything is mounted.
  const char* drive() const;
  void setDrive(const char* drive);

  // Sector access through the XTS layer. A multi-sector call is not atomic: on
  // failure the caller must treat the count as unknown, not as "partly done".
  // A range outside [0, volumeSectors()) is rejected before the medium is
  // touched and returns kStorageErrRange.
  int readSectors(uint32_t lba, void* buf, size_t count);
  int writeSectors(uint32_t lba, const void* buf, size_t count);

  // Pushes buffered writes to the medium. Must happen before the host can read
  // what FatFS just wrote, or it sees the previous contents of those blocks.
  int flush();

  // Rebuilds the volume: erase the medium, mint a new volume key, write the
  // header with kHeaderFlagFormatting, let `mkfs` lay down a filesystem, then
  // clear the flag. `mkfs` may be null for tests that only exercise the header
  // and sector path.
  //
  // The hook receives this manager and is expected to call writeSectors(), which
  // is what f_mkfs does through the diskio driver. format() therefore holds a
  // recursive lock: the mutation and the hook run as one critical section, so
  // no other task can observe a half-formatted volume.
  //
  // The geometry is valid from inside the hook: state() is kReady and
  // volumeSectors() returns the new size before `mkfs` runs. That is deliberate
  // - f_mkfs asks the diskio layer for GET_SECTOR_COUNT, and a caller that
  // cached the size before calling format() would hand it zero.
  //
  // A power cut between the two header writes leaves kHeaderFlagFormatting set,
  // and the next open() reports kNeedsFormat instead of mounting a half-written
  // filesystem.
  //
  // `confirmed` exists so the SD path (phase 2) can never format without an
  // explicit user decision. The internal volume is a device cache and is always
  // rebuilt from the caller's boot path, but the argument is still required.
  using MkfsHook = bool (*)(void* ctx, StorageManager* manager);
  int format(StorageTarget target, bool confirmed, MkfsHook mkfs, void* ctx);

  // Free space as reported by the filesystem. This class does not link FatFS,
  // so whoever mounts the volume feeds the number back in. status().max_file is
  // derived from it.
  void setFreeBytes(uint64_t bytes);

  // The XTS layer of the open volume, for diagnostics and tests. Null unless the
  // volume is open.
  SecureBlockDevice* sectors();

 private:
  int openInternal();
  // Opens the raw partition without reading or writing a volume header.
  int openRawInternal();
  // Erases the partition and writes a fresh FORMATTING header. Leaves the XTS
  // layer mounted on the new key so the mkfs hook can write through it.
  int beginFormatLocked(const HeaderSecrets& secrets);
  int releaseLocked();
  // Pushes the cached geometry into volume_sectors_. Called whenever the backend
  // is known, so a caller can size a rebuild before a volume exists.
  void updateGeometryLocked();

  StoragePlatform platform_;
  std::unique_ptr<FlashRegion> owned_region_;  // platform returns a new region
  std::unique_ptr<InternalBackend> internal_;
  std::unique_ptr<XtsCipher> cipher_;
  std::unique_ptr<KeyWrapper> wrapper_;
  std::unique_ptr<VolumeHeaderStore> headers_;
  SecureBlockDevice sectors_;

  // Recursive: the mkfs hook calls writeSectors() from inside format().
  mutable std::recursive_mutex mutex_;

  StorageBackend backend_ = StorageBackend::kNone;
  StorageState state_ = StorageState::kAbsent;
  uint32_t backend_sectors_ = 0;
  uint32_t volume_sectors_ = 0;
  uint64_t free_bytes_ = 0;
  char drive_[3] = {'0', ':', '\0'};
};

}  // namespace storage

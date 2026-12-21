#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>

#include "storage/BlockDevice.h"
#include "storage/InternalBackend.h"
#include "storage/KeyStore.h"
#include "storage/SdBackend.h"
#include "storage/SecureBlockDevice.h"
#include "storage/StorageCrypto.h"
#include "storage/StorageError.h"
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
  // What the last card probe or card format concluded. Independent of `state`,
  // which describes the volume that is actually active: a present card with a
  // blank or foreign volume is reported here while the internal volume stays
  // usable. Only those two operations write it, so a fallback to the internal
  // volume cannot hide the card's condition. An empty detect pin resets it to
  // kAbsent: there is then nothing to report.
  StorageState sd_state = StorageState::kAbsent;
  bool encrypted = false;
  // Whether this build and board can erase card sectors for the secure-erase
  // format. Part of the snapshot so a caller that already needs status() does
  // not have to take the lock a second time through supportsSecureErase().
  bool supports_secure_erase = false;
  uint32_t volume_sectors = 0;
  // Sectors of the transfer staging area between the volume and the header
  // copies. Non-zero only on an SD volume when this build reserved one; the
  // internal partition keeps the whole-file PSRAM path.
  uint32_t staging_sectors = 0;
  uint64_t staging_bytes = 0;
  uint64_t total_bytes = 0;
  uint64_t free_bytes = 0;
  // Largest file that fits: the volume or the last reported free space,
  // whichever is smaller, less the FatFS metadata margin below, and capped at
  // the staging area when there is one (a file larger than the staging area
  // cannot be received in one transfer). Zero until the geometry is known.
  uint64_t max_file = 0;
};

// Room a file must leave free for FatFS itself: FAT copies, the root directory
// and cluster growth. A file that exactly fills the free count fails partway
// through and leaves a partial file, so max_file keeps this back.
inline constexpr uint64_t kFatMetadataMarginBytes = 64 * 1024;

// Random values for a fresh volume. A free function so the RNG lives in one
// place (KeyStore.h -> FillRandom) and a test can pin the bytes. Returns false
// when the RNG fails; *out is zeroed in that case.
bool FillHeaderSecrets(HeaderSecrets* out);

// Everything StorageManager needs from the platform:
//
//   * a FlashRegion to find the internal storage partition,
//   * factories for the XTS cipher and the key wrapper, because the device uses
//     mbedTLS and the host tests use OpenSSL,
//   * a master key source, because NVS is not available on a host,
//   * the SD card operations and the card-detect level, because SDMMC and GPIO
//     do not exist on a host.
//
// Card presence is an input, not policy: the manager decides whether a card
// that answered is the volume to activate. That is what lets a host test drive
// a present or absent card and a failing init without a board, while the device
// side only reads a GPIO and calls the SDMMC driver.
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
  using CardLevelSource = bool (*)(void* ctx);
  // Waits up to timeout_ms for a card-detect edge. The device backs this with
  // the GPIO interrupt; null means the caller polls card_level() instead.
  using CardEventWaiter = bool (*)(void* ctx, uint32_t timeout_ms);

  void* ctx = nullptr;
  RegionSource region = nullptr;        // nullptr when the partition is absent
  CipherFactory cipher = nullptr;       // returns a new cipher; manager owns it
  WrapperFactory wrapper = nullptr;     // returns a new wrapper; manager owns it
  MasterKeySource master_key = nullptr; // fills kMasterKeyBytes

  // Whether this layer encrypts sectors on media that are not encrypted below
  // it. The SD card always needs this. A hardware-encrypted internal flash
  // partition skips it per medium, see internal_data_encrypted_by_platform.
  bool encrypt_data = true;
  // The internal storage partition is encrypted below this layer, for example
  // by ESP32-S3 flash encryption with the partition row marked encrypted.
  // Only the internal volume skips XTS. The SD card is never covered by flash
  // encryption, so it keeps software encryption.
  bool internal_data_encrypted_by_platform = false;

  // Null `init` means "this board has no card slot"; kSd then reports no
  // medium. `sync` may stay null when the medium has no write cache.
  SdCardOps sd;

  // Raw electrical level of the card-detect pin. The manager applies
  // card_active_level. Null means the board has no detect pin: the manager then
  // probes the card on every open and lets sdmmc_card_init answer whether a
  // card is there. Hot-plug is only tracked when a detect pin exists.
  CardLevelSource card_level = nullptr;
  bool card_active_level = true;  // true: high level = card inserted
  // Optional interrupt-backed wake-up for the storage task. Null means the
  // caller must poll card_level() on a timer.
  CardEventWaiter card_event = nullptr;

  // Sectors to reserve between the volume and the header copies for the
  // transfer staging area on an SD card. Zero disables staging (cards then
  // fall back to the whole-file PSRAM path). Only the card uses this: the
  // internal partition keeps its whole size.
  //
  // The value is part of the on-medium layout, not a tuning knob: a build with
  // a different value cannot mount the volume another build formatted.
  uint32_t staging_sectors = 0;
};

// Owns the one active volume: backend, header, XTS layer, geometry.
//
// Scope (docs/SD_STORAGE_PLAN.md 9, phases 2-5): the internal volume and the
// microSD card, the transfer staging area at the end of a card, and the
// hot-plug inputs a caller needs. Debounce and the decision to switch live in
// the caller (mscSpike's storage task), because that decision depends on
// whether a file transfer or a format is in flight - knowledge this class does
// not have. What the manager owns is the socket state: cardPresent()
// reads the pin, waitForCardEvent() sleeps on the interrupt, noteSdState()
// records a verdict the caller discovered after open().
//
// Two invariants drive the design:
//
//   * Nothing outside this class sees ciphertext or a raw header sector.
//     readSectors/writeSectors go through SecureBlockDevice, which refuses the
//     16 header sectors; the header itself is only ever touched here. The
//     staging area is reachable only through stagingRead/stagingWrite, which
//     are indexed from the start of that area.
//   * A medium that fails an I/O operation is never formatted. A read error
//     means the bus or the card is unhappy, not that the disk is blank, and
//     answering it with a format is how a user's volume gets destroyed.
class StorageManager {
 public:
  StorageManager(StoragePlatform platform, const char* drive = "0:");
  ~StorageManager();
  StorageManager(const StorageManager&) = delete;
  StorageManager& operator=(const StorageManager&) = delete;

  // Opens `target` and returns a StorageError. kActive prefers a card whose
  // card-detect level says present and whose volume opens. It falls back to the
  // internal volume when there is no card, the card is blank, foreign, or its
  // driver fails. A failed card open therefore never hides a usable internal
  // volume; the card's verdict stays in status().sd_state.
  //
  // Every call reads the card-detect pin once. Only kActive and kSd initialize
  // a card; kInternal does no card I/O at all and keeps the last card verdict,
  // so a caller that falls back still knows the card needs a format.
  //
  // open() never destroys anything. A medium that reports kNoVolume (blank or
  // never formatted), kNeedsFormat (a format was interrupted) or kForeign (a
  // volume written with another master key) is reported as such, and the caller
  // decides whether to rebuild. For the internal volume that decision is
  // "always rebuild", but it stays visible in the caller instead of hidden in
  // an open() that formats.
  int open(StorageTarget target);

  // Drops the volume key and detaches the backend. Safe to call twice.
  //
  // The card verdict in status().sd_state survives: it describes the socket,
  // not the volume, and the caller that closes and falls back to the internal
  // volume still has to report why the card was not used.
  void close();

  StorageStatus status() const;
  // status() without waiting for the manager lock. Returns false, leaving *out
  // unchanged, when another operation (a format or a card switch) owns the
  // lock. The USB MSC path and the FILE_CAPS report use this: both run on tasks
  // that must not stall for the minutes a secure erase takes.
  bool tryStatus(StorageStatus* out) const;
  uint32_t volumeSectors() const;
  StorageBackend backend() const;
  StorageState state() const;

  // True when the board has a card-detect input, so the caller can track
  // hot-plug. Without one, presence is only learned by probing in open().
  bool hasCardDetect() const;

  // Current presence of a card, with card_active_level applied. Reads the pin
  // and does not debounce or touch the volume. Without a detect pin this is the
  // last probe verdict. Safe to call from the storage task on every tick.
  bool cardPresent();

  // Blocks up to timeout_ms for a card-detect edge. Returns true when the pin
  // changed, false on timeout or when this board has no interrupt-backed
  // detect input. Does not hold the manager lock while it waits.
  bool waitForCardEvent(uint32_t timeout_ms);

  // Records a presence transition the caller debounced. Updates
  // status().sd_present and, when the card is gone, clears the card verdict;
  // nothing is opened or closed, because the caller decides when the volume may
  // be switched.
  void noteCardPresence(bool present);

  // Records a card verdict discovered after open() - for example "the header
  // authenticated but FatFS could not mount the filesystem". Does not touch the
  // open volume.
  void noteSdState(StorageState state);

  // Whether the platform can erase card sectors for the secure-erase format.
  bool supportsSecureErase() const;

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
  // Same as readSectors(), but never waits for the manager lock. Returns
  // kStorageErrNotReady when another operation (a format or a card switch)
  // currently owns it, which lets the USB MSC callback answer NOT READY instead
  // of blocking the TinyUSB task - and HID with it - for the minutes a secure
  // erase can take. FatFS uses readSectors(): it runs on the task that holds the
  // recursive lock during f_mkfs and must be allowed to re-enter.
  int tryReadSectors(uint32_t lba, void* buf, size_t count);
  int writeSectors(uint32_t lba, const void* buf, size_t count);

  // Pushes buffered writes to the medium. Must happen before the host can read
  // what FatFS just wrote, or it sees the previous contents of those blocks.
  int flush();

  // Sectors reserved for staged transfers. Zero when the active volume has no
  // staging area (internal volume, or an SD build with staging disabled).
  uint32_t stagingSectors() const;

  // Sector access to the staging area, indexed from 0. The area is encrypted
  // with the same volume key as the volume, and its XTS tweaks use the physical
  // LBA, so a sector cannot be swapped between the two regions. No caller other
  // than the file-transfer code has business here: FatFS and the host see only
  // [0, volumeSectors()).
  int stagingRead(uint32_t lba, void* buf, size_t count);
  int stagingWrite(uint32_t lba, const void* buf, size_t count);
  int stagingSync();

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
  // `confirmed` exists so the SD path can never format without an explicit user
  // decision. The internal volume is a device cache and is always rebuilt from
  // the caller's boot path, but the argument is still required.
  //
  // kSd formats the card in place: it rewrites the header and the filesystem but
  // does not erase every sector. Old plaintext from a card that was used
  // elsewhere therefore survives; docs/SD_STORAGE_PLAN.md 5.9 describes the
  // secure-erase option that removes it.
  //
  // `secure_erase` asks the card to erase all sectors (SD CMD38 ERASE) before
  // the new header and filesystem are written. It can take minutes and some
  // cards only mark blocks as unused internally, which is why the App's copy
  // must not promise a physical wipe. The card is re-initialized afterwards, as
  // docs/SD_STORAGE_PLAN.md 5.9 requires. Without an erase hook the request
  // fails with kStorageErrUnsupported and the volume is left untouched. On the
  // internal volume the flag is ignored: a rebuild already erases the whole
  // partition.
  //
  // kActive means the volume that is open right now. With nothing open it
  // returns kStorageErrNotReady rather than guessing: resolving to the internal
  // partition would rebuild it behind a caller that meant its card, and
  // resolving to the card would format a medium nobody asked about.
  //
  // A request this build cannot honour (no card slot, or an empty socket)
  // leaves the open volume untouched, so a rejected format never costs a
  // working volume. Every failure that does drop the volume reports it through
  // state() and, for a card target, through status().sd_state.
  using MkfsHook = bool (*)(void* ctx, StorageManager* manager);
  int format(StorageTarget target, bool confirmed, MkfsHook mkfs, void* ctx,
             bool secure_erase = false);

  // Free space as reported by the filesystem. This class does not link FatFS,
  // so whoever mounts the volume feeds the number back in. status().max_file is
  // derived from it.
  void setFreeBytes(uint64_t bytes);

  // The XTS layer of the open volume, for diagnostics and tests. Null unless the
  // volume is open.
  SecureBlockDevice* sectors();

 private:
  int openInternal();
  int openSd();
  // Opens a backend without reading or writing a volume header.
  int openRawInternal();
  int openRawSd();
  // Installs the master key, wrapper, header store and geometry for a medium
  // that is already initialized. Shared by the internal and SD paths.
  int prepareRawLocked(BlockDevice* medium, uint32_t backend_sectors,
                       StorageBackend backend);
  // Reads and validates the volume header on the prepared medium and mounts
  // the XTS layer. `kind` is only for log messages.
  int openVolumeLocked(const char* kind);
  // XTS cipher for this build, or a pass-through when encryption is delegated
  // to the platform for the active backend.
  XtsCipher* newCipherLocked();
  // True when this layer's XTS encrypts sectors of `backend`. False when the
  // build turns software encryption off, or when the platform already encrypts
  // that backend below this layer.
  bool softwareEncryptionForBackend(StorageBackend backend) const;
  // True when the platform encrypts `backend` below this layer, i.e. ESP32
  // flash encryption on the internal partition.
  bool platformEncryptionForBackend(StorageBackend backend) const;
  // Header flags for a volume on `backend`. Only the case that skips this
  // layer's software XTS sets a bit. A volume written before that flag existed
  // by a build that already skipped software XTS cannot be told apart from a
  // software-XTS one, so it reads as a mismatch and asks for a format.
  uint32_t volumeHeaderFlagsForBackend(StorageBackend backend) const;
  // Whether beginFormatLocked wipes the medium before writing the header. The
  // internal partition is a device cache and is wiped; a card is not, because
  // erasing 64 GB takes hours and is not what the user confirmed.
  enum class MediumErase { kKeep, kWipe };
  int beginFormatLocked(const HeaderSecrets& secrets, MediumErase erase);
  // The card half of format(), without the sd_state_ bookkeeping its caller
  // does once. Assumes the lock is held.
  int formatMediumLocked(bool sd_target, MkfsHook mkfs, void* ctx,
                         bool secure_erase);
  // Initializes the card and opens its volume header. Sets state_ on every
  // path; openSd() copies that into sd_state_.
  int probeSdLocked();
  // The body of status(); the caller holds the lock.
  StorageStatus statusLocked() const;
  // Samples the card-detect pin. False when the board has no detect pin. An
  // empty socket also clears the card verdict, because there is nothing left to
  // report about it.
  bool sampleCardLevelLocked();
  bool sdConfiguredLocked() const;
  bool supportsSecureEraseLocked() const;
  // True when the card may be there. With a detect pin this is the sampled
  // level; without one the manager has to let sdmmc_card_init decide.
  bool sdMayBePresentLocked() const;
  int readSectorsLocked(uint32_t lba, void* buf, size_t count);
  int releaseLocked();
  // Pushes the cached geometry into volume_sectors_. Called whenever the backend
  // is known, so a caller can size a rebuild before a volume exists.
  void updateGeometryLocked();

  StoragePlatform platform_;
  std::unique_ptr<FlashRegion> owned_region_;  // platform returns a new region
  std::unique_ptr<InternalBackend> internal_;
  std::unique_ptr<SdBackend> sd_;
  // Non-owning: points at internal_ or sd_ while a volume is open.
  BlockDevice* medium_ = nullptr;
  std::unique_ptr<XtsCipher> cipher_;
  std::unique_ptr<KeyWrapper> wrapper_;
  std::unique_ptr<VolumeHeaderStore> headers_;
  SecureBlockDevice sectors_;
  // Same medium, same key, separate range. See SecureBlockDevice::begin().
  SecureBlockDevice staging_;

  // Recursive: the mkfs hook calls writeSectors() from inside format().
  mutable std::recursive_mutex mutex_;

  StorageBackend backend_ = StorageBackend::kNone;
  StorageState state_ = StorageState::kAbsent;
  // Last verdict from probing the card, and whether a card answered. Kept apart
  // from state_/backend_ so the internal fallback does not hide the card's
  // condition from the caller.
  StorageState sd_state_ = StorageState::kAbsent;
  bool sd_present_ = false;
  uint32_t backend_sectors_ = 0;
  uint32_t volume_sectors_ = 0;
  uint32_t staging_sectors_ = 0;
  uint64_t free_bytes_ = 0;
  char drive_[3] = {'0', ':', '\0'};
};

}  // namespace storage

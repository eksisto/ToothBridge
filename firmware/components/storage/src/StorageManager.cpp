// Logging is the one IDF dependency in this file. The host tests supply
// tools/host_tests/stubs/esp_log.h, so the same source runs in both builds.
#include <esp_log.h>

#include "storage/StorageManager.h"

#include <cstring>

namespace storage {
namespace {

const char* TAG = "STORAGE_MGR";

}  // namespace

bool FillHeaderSecrets(HeaderSecrets* out)
{
  if (out == nullptr) {
    return false;
  }
  *out = HeaderSecrets{};
  if (!FillRandom(out->volume_key, sizeof(out->volume_key)) ||
      !FillRandom(out->volume_id, sizeof(out->volume_id)) ||
      !FillRandom(out->hkdf_salt, sizeof(out->hkdf_salt))) {
    *out = HeaderSecrets{};
    return false;
  }
  return true;
}

StorageManager::StorageManager(StoragePlatform platform, const char* drive)
    : platform_(platform)
{
  setDrive(drive);
}

StorageManager::~StorageManager()
{
  close();
}

void StorageManager::setDrive(const char* drive)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (drive == nullptr || drive[0] == '\0') {
    drive_[0] = '\0';
    return;
  }
  // FatFS wants "<digit>:" and nothing else.
  drive_[0] = drive[0];
  drive_[1] = ':';
  drive_[2] = '\0';
}

const char* StorageManager::drive() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return drive_;
}

StorageStatus StorageManager::status() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return statusLocked();
}

bool StorageManager::tryStatus(StorageStatus* out) const
{
  if (out == nullptr) {
    return false;
  }
  // Recursive: the same task that holds it for f_mkfs may ask for its own
  // snapshot, and try_lock succeeds on the recursive owner.
  std::unique_lock<std::recursive_mutex> lock(mutex_, std::try_to_lock);
  if (!lock.owns_lock()) {
    return false;
  }
  *out = statusLocked();
  return true;
}

StorageStatus StorageManager::statusLocked() const
{
  StorageStatus st;
  st.backend = backend_;
  st.state = state_;
  st.sd_present = sd_present_;
  st.sd_state = sd_state_;
  const bool mounted = state_ == StorageState::kReady;
  st.encrypted = mounted && (softwareEncryptionForBackend(backend_) ||
                             platformEncryptionForBackend(backend_));
  st.supports_secure_erase = supportsSecureEraseLocked();
  st.volume_sectors = mounted ? volume_sectors_ : 0;
  st.staging_sectors = mounted ? staging_sectors_ : 0;
  st.staging_bytes = static_cast<uint64_t>(st.staging_sectors) * kSectorSize;
  st.total_bytes = static_cast<uint64_t>(st.volume_sectors) * kSectorSize;
  st.free_bytes = free_bytes_;

  // max_file is the smaller of the volume and the free space, less FatFS' own
  // overhead. Both numbers are needed: a volume-sized answer would promise
  // space the filesystem does not have, and a free-space answer alone would
  // ignore the medium. A staging area is a third ceiling: a file larger than
  // it cannot be received in one transfer even when the volume has room. Kept
  // here so the one caller that reports it to the host does not re-derive any
  // of the three and drift.
  uint64_t max_file = st.total_bytes;
  if (free_bytes_ != 0 && free_bytes_ < max_file) {
    max_file = free_bytes_;
  }
  const uint64_t staging_data_bytes =
      static_cast<uint64_t>(StagingDataSectors(st.staging_sectors)) * kSectorSize;
  if (staging_data_bytes != 0 && staging_data_bytes < max_file) {
    max_file = staging_data_bytes;
  }
  st.max_file =
      max_file > kFatMetadataMarginBytes ? max_file - kFatMetadataMarginBytes : 0;
  return st;
}

uint32_t StorageManager::volumeSectors() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  // Zero unless the volume is mounted. A caller that sizes the USB capacity or
  // a FatFS volume from this must not be handed the geometry of a medium it
  // cannot read: the host would see a capacity with no readable sector behind
  // it.
  return state_ == StorageState::kReady ? volume_sectors_ : 0;
}

StorageBackend StorageManager::backend() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return backend_;
}

StorageState StorageManager::state() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return state_;
}

bool StorageManager::hasCardDetect() const
{
  return platform_.card_level != nullptr;
}

bool StorageManager::cardPresent()
{
  if (platform_.card_level == nullptr) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return sd_present_;
  }
  return platform_.card_level(platform_.ctx) == platform_.card_active_level;
}

bool StorageManager::waitForCardEvent(uint32_t timeout_ms)
{
  if (platform_.card_event == nullptr) {
    return false;
  }
  // Deliberately not under mutex_: the call blocks for the caller's timeout,
  // and holding the volume lock for that long would stall MSC reads.
  return platform_.card_event(platform_.ctx, timeout_ms);
}

void StorageManager::noteCardPresence(bool present)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  sd_present_ = present;
  if (!present) {
    // Nothing is left to report about a card that is no longer in the socket.
    sd_state_ = StorageState::kAbsent;
  }
}

void StorageManager::noteSdState(StorageState state)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  sd_state_ = state;
}

bool StorageManager::supportsSecureEraseLocked() const
{
  return sdConfiguredLocked() && platform_.sd.erase != nullptr;
}

bool StorageManager::supportsSecureErase() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return supportsSecureEraseLocked();
}

void StorageManager::setFreeBytes(uint64_t bytes)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  free_bytes_ = bytes;
}

SecureBlockDevice* StorageManager::sectors()
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return sectors_.ready() ? &sectors_ : nullptr;
}

int StorageManager::readSectorsLocked(uint32_t lba, void* buf, size_t count)
{
  if (!sectors_.ready()) {
    return kStorageErrNotReady;
  }
  if (buf == nullptr && count != 0) {
    return kStorageErrInvalid;
  }
  if (count == 0) {
    return kStorageOk;
  }
  // SecureBlockDevice rejects the range too, but it can only answer "false",
  // which the caller would have to read as a medium failure. Checking here keeps
  // "your LBA arithmetic is wrong" and "the flash stopped answering" apart.
  if (lba > volume_sectors_ || count > volume_sectors_ - lba) {
    return kStorageErrRange;
  }
  if (!sectors_.read(lba, buf, static_cast<uint32_t>(count))) {
    return kStorageErrIo;
  }
  return kStorageOk;
}

int StorageManager::readSectors(uint32_t lba, void* buf, size_t count)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return readSectorsLocked(lba, buf, count);
}

int StorageManager::tryReadSectors(uint32_t lba, void* buf, size_t count)
{
  std::unique_lock<std::recursive_mutex> lock(mutex_, std::try_to_lock);
  if (!lock.owns_lock()) {
    return kStorageErrNotReady;
  }
  return readSectorsLocked(lba, buf, count);
}

int StorageManager::writeSectors(uint32_t lba, const void* buf, size_t count)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (!sectors_.ready()) {
    return kStorageErrNotReady;
  }
  if (buf == nullptr && count != 0) {
    return kStorageErrInvalid;
  }
  if (count == 0) {
    return kStorageOk;
  }
  if (lba > volume_sectors_ || count > volume_sectors_ - lba) {
    return kStorageErrRange;
  }
  if (!sectors_.write(lba, buf, static_cast<uint32_t>(count))) {
    return kStorageErrIo;
  }
  return kStorageOk;
}

int StorageManager::flush()
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (!sectors_.ready()) {
    return kStorageErrNotReady;
  }
  if (!sectors_.sync()) {
    return kStorageErrIo;
  }
  if (staging_.ready() && !staging_.sync()) {
    return kStorageErrIo;
  }
  return kStorageOk;
}

uint32_t StorageManager::stagingSectors() const
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return state_ == StorageState::kReady && staging_.ready() ? staging_sectors_
                                                            : 0;
}

int StorageManager::stagingRead(uint32_t lba, void* buf, size_t count)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (!staging_.ready()) {
    return kStorageErrNotReady;
  }
  if (buf == nullptr && count != 0) {
    return kStorageErrInvalid;
  }
  if (count == 0) {
    return kStorageOk;
  }
  if (lba > staging_sectors_ || count > staging_sectors_ - lba) {
    return kStorageErrRange;
  }
  if (!staging_.read(lba, buf, static_cast<uint32_t>(count))) {
    return kStorageErrIo;
  }
  return kStorageOk;
}

int StorageManager::stagingWrite(uint32_t lba, const void* buf, size_t count)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (!staging_.ready()) {
    return kStorageErrNotReady;
  }
  if (buf == nullptr && count != 0) {
    return kStorageErrInvalid;
  }
  if (count == 0) {
    return kStorageOk;
  }
  if (lba > staging_sectors_ || count > staging_sectors_ - lba) {
    return kStorageErrRange;
  }
  if (!staging_.write(lba, buf, static_cast<uint32_t>(count))) {
    return kStorageErrIo;
  }
  return kStorageOk;
}

int StorageManager::stagingSync()
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (!staging_.ready()) {
    return kStorageErrNotReady;
  }
  if (!staging_.sync()) {
    return kStorageErrIo;
  }
  return kStorageOk;
}

void StorageManager::close()
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  releaseLocked();
  // sd_present_/sd_state_ are not cleared on purpose: they describe the socket,
  // not the volume, and the caller that closes this volume to fall back to the
  // other medium still has to report the card's condition.
}

void StorageManager::updateGeometryLocked()
{
  // Only a card gets a staging area: the internal partition is small enough
  // that reserving part of it would leave no usable transfer volume, and its
  // whole-file PSRAM path already works.
  staging_sectors_ =
      backend_ == StorageBackend::kSd
          ? StagingSectors(backend_sectors_, platform_.staging_sectors)
          : 0;
  volume_sectors_ = VolumeSectors(backend_sectors_, staging_sectors_);
}

// Drops every piece of the active volume. The medium keeps whatever it holds:
// closing is not a mutation, so a caller that closes mid-format leaves the
// FORMATTING flag behind and the next open() asks for a rebuild.
int StorageManager::releaseLocked()
{
  sectors_.end();
  staging_.end();
  headers_.reset();
  wrapper_.reset();
  cipher_.reset();
  internal_.reset();
  sd_.reset();
  medium_ = nullptr;
  owned_region_.reset();

  backend_ = StorageBackend::kNone;
  state_ = StorageState::kAbsent;
  backend_sectors_ = 0;
  volume_sectors_ = 0;
  staging_sectors_ = 0;
  free_bytes_ = 0;
  return kStorageOk;
}

int StorageManager::open(StorageTarget target)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);

  // One pin read per call, before the target decides anything. It is a GPIO
  // sample, not card I/O, so even the internal path reports a card that has just
  // been pulled instead of a stale present flag.
  sampleCardLevelLocked();

  switch (target) {
    case StorageTarget::kInternal:
      // No card I/O: a verdict from an earlier probe stays, so the App still
      // learns that the card needs a format.
      return openInternal();

    case StorageTarget::kSd:
      return openSd();

    case StorageTarget::kActive:
      if (sdConfiguredLocked() && sdMayBePresentLocked() &&
          openSd() == kStorageOk) {
        return kStorageOk;
      }
      // No card, a card that will not initialize, or a card with nothing usable
      // on it. openSd() recorded the card's verdict; offer the internal volume
      // instead of leaving the caller with no volume at all.
      return openInternal();
  }
  return kStorageErrInvalid;
}

bool StorageManager::sdConfiguredLocked() const
{
  return platform_.sd.init != nullptr && platform_.sd.sector_count != nullptr &&
         platform_.sd.read != nullptr && platform_.sd.write != nullptr;
}

bool StorageManager::sampleCardLevelLocked()
{
  if (platform_.card_level == nullptr) {
    // No detect pin: only a probe can change what is known about the card.
    return sd_present_;
  }
  sd_present_ = platform_.card_level(platform_.ctx) == platform_.card_active_level;
  if (!sd_present_) {
    // An empty socket leaves nothing to report, and a stale verdict from the
    // previous card would be a lie once the card has been pulled.
    sd_state_ = StorageState::kAbsent;
  }
  return sd_present_;
}

bool StorageManager::sdMayBePresentLocked() const
{
  if (!sdConfiguredLocked()) {
    return false;
  }
  if (platform_.card_level != nullptr) {
    return sd_present_;
  }
  // Without a detect pin the only way to know is to initialize the card. Let
  // sdmmc_card_init answer; a timeout is reported as kStorageErrNoMedium.
  return true;
}

// Brings the internal partition up far enough to read its header: region,
// backend, wrapper, header store. No key is installed yet.
int StorageManager::openRawInternal()
{
  if (platform_.region == nullptr) {
    return kStorageErrUnsupported;
  }

  owned_region_.reset(platform_.region(platform_.ctx));
  if (!owned_region_) {
    return kStorageErrNoMedium;
  }

  internal_ = std::make_unique<InternalBackend>(owned_region_.get());
  if (!internal_->valid()) {
    // The partition is not a whole number of 4 KB erase blocks, so the 4 KB
    // cache cannot serve it. That is a build error, not a blank disk.
    ESP_LOGE(TAG, "internal partition rejected: erase block or size mismatch");
    releaseLocked();
    return kStorageErrUnsupported;
  }

  const int prepared =
      prepareRawLocked(internal_.get(), internal_->sectorCount(),
                       StorageBackend::kInternal);
  if (prepared != kStorageOk) {
    releaseLocked();
    return prepared;
  }
  return kStorageOk;
}

int StorageManager::openRawSd()
{
  if (!sdConfiguredLocked()) {
    return kStorageErrNoMedium;
  }

  sd_ = std::make_unique<SdBackend>(platform_.sd);
  const int init = sd_->init();
  if (init != kStorageOk) {
    if (init == kStorageErrNoMedium) {
      if (platform_.card_level != nullptr) {
        // The detect pin says a card is inserted, so no answer is a card or bus
        // failure, not an empty socket.
        ESP_LOGE(TAG, "sd card present but did not answer");
        sd_.reset();
        return kStorageErrIo;
      }
      // No detect pin: a card that did not answer is how a removed card shows
      // up, so this is a missing medium, not an error.
      sd_present_ = false;
      ESP_LOGW(TAG, "no SD card answered");
    } else {
      // A card the detect pin saw, or a bus that failed with no pin to check.
      // Presence stays whatever the pin said; the verdict is the error.
      ESP_LOGE(TAG, "sd card init failed: %s", StorageErrorName(init));
    }
    sd_.reset();
    return init;
  }

  sd_present_ = true;
  const int prepared =
      prepareRawLocked(sd_.get(), sd_->sectorCount(), StorageBackend::kSd);
  if (prepared != kStorageOk) {
    releaseLocked();
    return prepared;
  }
  return kStorageOk;
}

bool StorageManager::platformEncryptionForBackend(StorageBackend backend) const
{
  // Flash encryption covers the internal flash only. A card in the same device
  // is never covered by it, so it keeps the software layer.
  return backend == StorageBackend::kInternal &&
         platform_.internal_data_encrypted_by_platform;
}

bool StorageManager::softwareEncryptionForBackend(StorageBackend backend) const
{
  // TOOTHBRIDGE_STORAGE_ENCRYPT=n turns the software layer off for every
  // medium. Otherwise only a backend that is encrypted below this layer skips
  // XTS.
  return platform_.encrypt_data && !platformEncryptionForBackend(backend);
}

uint32_t StorageManager::volumeHeaderFlagsForBackend(
    StorageBackend backend) const
{
  // Absent means the software-XTS layout, which old volumes use. A pre-flag
  // volume written by a build that skipped the software layer is rejected at
  // open time instead of being guessed. Only the non-XTS case needs a bit.
  return softwareEncryptionForBackend(backend) ? 0 : kHeaderFlagNoSoftwareXts;
}

XtsCipher* StorageManager::newCipherLocked()
{
  if (!softwareEncryptionForBackend(backend_)) {
    return new PassthroughXtsCipher();
  }
  if (platform_.cipher == nullptr) {
    return nullptr;
  }
  return platform_.cipher(platform_.ctx);
}

int StorageManager::prepareRawLocked(BlockDevice* medium,
                                     uint32_t backend_sectors,
                                     StorageBackend backend)
{
  if (medium == nullptr || platform_.master_key == nullptr ||
      platform_.wrapper == nullptr ||
      (softwareEncryptionForBackend(backend) && platform_.cipher == nullptr)) {
    return kStorageErrUnsupported;
  }
  if (backend_sectors == 0) {
    ESP_LOGE(TAG, "medium rejected: it reports no sectors");
    return kStorageErrUnsupported;
  }

  uint8_t master_key[kMasterKeyBytes] = {};
  const KeyStoreStatus key_status =
      platform_.master_key(platform_.ctx, master_key);
  if (key_status != KeyStoreStatus::kOk) {
    // Not "no volume": a key problem is not something formatting fixes, and
    // formatting over it would destroy a volume that the right key still opens.
    ESP_LOGE(TAG, "master key unavailable: %s",
             KeyStoreStatusName(key_status));
    secureZero(master_key, sizeof(master_key));
    return kStorageErrCrypto;
  }
  wrapper_.reset(platform_.wrapper(platform_.ctx, master_key));
  secureZero(master_key, sizeof(master_key));
  if (!wrapper_) {
    return kStorageErrCrypto;
  }

  headers_ = std::make_unique<VolumeHeaderStore>(medium, wrapper_.get());
  medium_ = medium;
  backend_ = backend;
  backend_sectors_ = backend_sectors;
  updateGeometryLocked();
  if (volume_sectors_ == 0) {
    ESP_LOGE(TAG,
             "medium rejected: %lu sectors cannot hold the header area and "
             "the staging area",
             (unsigned long)backend_sectors);
    return kStorageErrUnsupported;
  }
  return kStorageOk;
}

int StorageManager::openVolumeLocked(const char* kind)
{
  (void)kind;  // only used in log macros, which the host build compiles out
  if (headers_ == nullptr || medium_ == nullptr) {
    return kStorageErrInvalid;
  }

  VolumeHeader header;
  const HeaderLoad loaded = headers_->load(&header);
  switch (loaded) {
    case HeaderLoad::kIoError:
      // The medium could not be read. Formatting here would destroy a volume
      // that a working bus would have opened.
      ESP_LOGE(TAG, "%s volume header unreadable; not formatting", kind);
      releaseLocked();
      state_ = StorageState::kError;
      return kStorageErrIo;

    case HeaderLoad::kAuthFailed:
      // A well-formed header that does not authenticate: written with another
      // device's master key, or edited. Reported as foreign so the caller can
      // tell "this medium now holds someone else's volume" from "this medium is
      // blank", and so it does not answer the wrong one with a format.
      ESP_LOGW(TAG, "%s volume header did not authenticate", kind);
      headers_.reset();
      state_ = StorageState::kForeign;
      return kStorageErrForeign;

    case HeaderLoad::kNoVolume:
      // The medium is there and readable, it simply carries no volume. The
      // geometry is kept so the caller can size a rebuild, and backend() says
      // which medium it would be. What is dropped is the header store: nothing
      // may write a header until the caller has decided to format.
      ESP_LOGW(TAG, "no %s volume on a %lu-sector medium", kind,
               (unsigned long)backend_sectors_);
      headers_.reset();
      state_ = StorageState::kNeedsFormat;
      return kStorageErrNoVolume;

    case HeaderLoad::kOk:
      break;
  }

  // The header records the layout the filesystem was built for. A build with a
  // different staging split (a changed CONFIG_TOOTHBRIDGE_SD_STAGING_MB) or a
  // volume written by a build that had none would otherwise mount a FAT whose
  // geometry no longer matches the volume the firmware exposes: the last
  // staging_sectors of the old volume would be reused as staging space while
  // the FAT still counts them as data clusters. FatFS does not compare the BPB
  // with the device size, so this check is the only thing that catches it.
  const VolumeGeometry expected{volume_sectors_, staging_sectors_};
  if (header.geometry() != expected) {
    ESP_LOGW(TAG,
             "%s volume was built for %lu+%lu sectors, this build uses "
             "%lu+%lu; format required",
             kind, (unsigned long)header.volume_sectors,
             (unsigned long)header.staging_sectors,
             (unsigned long)volume_sectors_, (unsigned long)staging_sectors_);
    headers_.reset();
    state_ = StorageState::kNeedsFormat;
    return kStorageErrNeedsFormat;
  }

  if (header.hasFlag(kHeaderFlagFormatting)) {
    // A previous format did not finish, so the filesystem on the medium is not
    // trustworthy. Mounting it would hand the host a half-built FAT.
    ESP_LOGW(TAG, "%s volume was mid-format; rebuild required", kind);
    headers_.reset();
    state_ = StorageState::kNeedsFormat;
    return kStorageErrNeedsFormat;
  }

  // The header records whether the data sectors went through this layer's
  // XTS. A volume written under the other mode decrypts to garbage and would
  // fail as a corrupt FAT, so the mismatch is reported as a format
  // requirement before the filesystem sees it.
  const bool no_software_xts = header.hasFlag(kHeaderFlagNoSoftwareXts);
  if (no_software_xts != !softwareEncryptionForBackend(backend_)) {
    ESP_LOGW(TAG,
             "%s volume was built %s software XTS, this build uses %s. "
             "Format required",
             kind, no_software_xts ? "without" : "with",
             softwareEncryptionForBackend(backend_) ? "software XTS"
                                                    : "no software XTS");
    headers_.reset();
    state_ = StorageState::kNeedsFormat;
    return kStorageErrNeedsFormat;
  }

  uint8_t volume_key[kXtsKeyBytes] = {};
  if (!UnwrapVolumeKey(header, *wrapper_, volume_key)) {
    ESP_LOGE(TAG, "%s volume key did not unwrap", kind);
    secureZero(volume_key, sizeof(volume_key));
    headers_.reset();
    state_ = StorageState::kForeign;
    return kStorageErrForeign;
  }

  cipher_.reset(newCipherLocked());
  if (!cipher_) {
    secureZero(volume_key, sizeof(volume_key));
    releaseLocked();
    state_ = StorageState::kError;
    return kStorageErrCrypto;
  }
  // Explicit geometry: the default overload reserves only the header area and
  // would let the volume view address the staging region.
  bool began = sectors_.begin(medium_, cipher_.get(), header.volume_id,
                              volume_key, 0, volume_sectors_);
  if (began && staging_sectors_ > 0) {
    began = staging_.begin(medium_, cipher_.get(), header.volume_id,
                           volume_key, volume_sectors_, staging_sectors_);
  }
  secureZero(volume_key, sizeof(volume_key));
  if (!began) {
    releaseLocked();
    state_ = StorageState::kError;
    return kStorageErrCrypto;
  }

  state_ = StorageState::kReady;
  ESP_LOGI(TAG, "%s volume ready: %lu sectors (%lu KiB), seq=%lu flags=0x%lx",
           kind, (unsigned long)volume_sectors_,
           (unsigned long)((uint64_t)volume_sectors_ * kSectorSize / 1024),
           (unsigned long)header.seq, (unsigned long)header.flags);
  return kStorageOk;
}

int StorageManager::openInternal()
{
  releaseLocked();
  const int raw = openRawInternal();
  if (raw != kStorageOk) {
    state_ = (raw == kStorageErrNoMedium) ? StorageState::kAbsent
                                          : StorageState::kError;
    return raw;
  }
  return openVolumeLocked("internal");
}

int StorageManager::openSd()
{
  const int err = probeSdLocked();
  // One write, after the fact: every path in probeSdLocked() ends with state_
  // describing the card, so the verdict cannot drift from the volume state.
  sd_state_ = state_;
  return err;
}

// Assumes the lock is held and the card-detect level has been sampled.
int StorageManager::probeSdLocked()
{
  releaseLocked();
  if (!sdConfiguredLocked() || !sdMayBePresentLocked()) {
    state_ = StorageState::kAbsent;
    return kStorageErrNoMedium;
  }

  const int raw = openRawSd();
  if (raw != kStorageOk) {
    state_ = (raw == kStorageErrNoMedium) ? StorageState::kAbsent
                                          : StorageState::kError;
    return raw;
  }

  return openVolumeLocked("SD");
}

// Erases the medium when asked, writes the FORMATTING header, then mounts the
// XTS layer on the new key. Everything that holds a lock calls this; it assumes
// the lock is already held.
int StorageManager::beginFormatLocked(const HeaderSecrets& secrets,
                                      MediumErase erase)
{
  if (erase == MediumErase::kWipe) {
    if (internal_ == nullptr || !internal_->eraseAll()) {
      ESP_LOGE(TAG, "erase of the internal partition failed");
      return kStorageErrIo;
    }
  }
  if (headers_ == nullptr || medium_ == nullptr) {
    return kStorageErrInvalid;
  }

  // The header records the layout the filesystem is about to be built for, so
  // the geometry has to be current before the store. It only reads the medium
  // and the platform, not the cipher below.
  updateGeometryLocked();
  const VolumeGeometry geometry{volume_sectors_, staging_sectors_};

  // The header store works on the raw backend, so the new key pair is written
  // before the XTS layer can touch a volume sector.
  if (!headers_->store(secrets, geometry,
                       kHeaderFlagFormatting |
                           volumeHeaderFlagsForBackend(backend_))) {
    ESP_LOGE(TAG, "could not write the FORMATTING header");
    return kStorageErrIo;
  }

  cipher_.reset(newCipherLocked());
  if (!cipher_) {
    return kStorageErrCrypto;
  }
  bool began = sectors_.begin(medium_, cipher_.get(), secrets.volume_id,
                              secrets.volume_key, 0, volume_sectors_);
  if (began && staging_sectors_ > 0) {
    // The staging area is part of the new volume's address space; the old
    // journal there decrypts to garbage under the new key and is ignored.
    began = staging_.begin(medium_, cipher_.get(), secrets.volume_id,
                           secrets.volume_key, volume_sectors_,
                           staging_sectors_);
  }
  if (!began) {
    return kStorageErrCrypto;
  }
  state_ = StorageState::kReady;
  free_bytes_ = 0;
  return kStorageOk;
}

int StorageManager::format(StorageTarget target, bool confirmed, MkfsHook mkfs,
                           void* ctx, bool secure_erase)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);

  if (!confirmed) {
    // The one guard that keeps an SD card full of someone's photos intact. The
    // internal volume passes true, but the argument is not optional anywhere.
    return kStorageErrInvalid;
  }

  // kActive means "the volume that is open now". Resolve it before the release
  // below drops backend_, otherwise a format request aimed at the card would
  // silently rebuild the internal partition.
  StorageTarget resolved = target;
  if (resolved == StorageTarget::kActive) {
    if (backend_ == StorageBackend::kNone) {
      // Nothing is open, so there is no active volume to resolve against.
      // Guessing would either rebuild the internal partition behind the
      // caller's back or format a card nobody asked about.
      return kStorageErrNotReady;
    }
    resolved = (backend_ == StorageBackend::kSd) ? StorageTarget::kSd
                                                 : StorageTarget::kInternal;
  }
  if (resolved != StorageTarget::kInternal && resolved != StorageTarget::kSd) {
    return kStorageErrUnsupported;
  }

  const bool sd_target = resolved == StorageTarget::kSd;
  if (sd_target) {
    if (!sdConfiguredLocked()) {
      // This board has no card slot. Nothing is released: the caller asked
      // about a medium that is not here, and the volume that is open keeps
      // working.
      sd_state_ = StorageState::kAbsent;
      return kStorageErrNoMedium;
    }
    // Same for an empty socket, and the pin answers before any card I/O and
    // before the open volume is dropped.
    sampleCardLevelLocked();
    if (!sdMayBePresentLocked()) {
      sd_state_ = StorageState::kAbsent;
      return kStorageErrNoMedium;
    }
    if (secure_erase && !supportsSecureEraseLocked()) {
      // Checked before formatMediumLocked() drops the open volume: a request
      // this build cannot honour must not cost a working volume.
      ESP_LOGW(TAG, "secure erase requested but the SD backend has no erase");
      return kStorageErrUnsupported;
    }
  }

  const int err = formatMediumLocked(sd_target, mkfs, ctx, secure_erase);
  if (sd_target) {
    // One write for every failure path below formatMediumLocked()'s first line,
    // so a new return there cannot forget the card verdict.
    sd_state_ = state_;
  }
  return err;
}

// The medium half of format(): everything that touches the disc, with no
// sd_state_ bookkeeping. Assumes the lock is held and, for a card target, that
// the socket is known to hold a card.
int StorageManager::formatMediumLocked(bool sd_target, MkfsHook mkfs, void* ctx,
                                       bool secure_erase)
{
  releaseLocked();

  const char* kind = sd_target ? "SD" : "internal";
  (void)kind;  // only used in log macros, which the host build compiles out

  const int raw = sd_target ? openRawSd() : openRawInternal();
  if (raw != kStorageOk) {
    // Same mapping as open(): a board without the partition is not broken, it
    // just has no volume. openInternal() is not used here because it reads the
    // header, and format() is about to overwrite whatever is there.
    state_ = (raw == kStorageErrNoMedium) ? StorageState::kAbsent
                                          : StorageState::kError;
    return raw;
  }

  HeaderSecrets secrets;
  if (!FillHeaderSecrets(&secrets)) {
    ESP_LOGE(TAG, "could not generate volume secrets; refusing to format");
    releaseLocked();
    state_ = StorageState::kError;
    return kStorageErrCrypto;
  }

  if (sd_target && secure_erase) {
    // A power cut during a multi-minute CMD38 must not leave the old header
    // authenticating a half-erased volume. Write the FORMATTING marker first,
    // then erase in two ranges: user data, then the header area that holds the
    // marker. Whatever stage loses power, the next boot either finds the marker
    // or no header at all, and asks for a format.
    const VolumeGeometry geometry{volume_sectors_, staging_sectors_};
    if (headers_ == nullptr ||
        !headers_->store(secrets, geometry,
                         kHeaderFlagFormatting |
                             volumeHeaderFlagsForBackend(backend_))) {
      ESP_LOGE(TAG, "could not write the pre-erase FORMATTING header");
      releaseLocked();
      state_ = StorageState::kError;
      return kStorageErrIo;
    }

    // The data half is the volume plus the staging area; both hold user
    // bytes, so a secure erase has to reach both.
    const uint32_t staging =
        StagingSectors(backend_sectors_, platform_.staging_sectors);
    const uint32_t data_sectors =
        VolumeSectors(backend_sectors_, staging) + staging;
    int erased = sd_->erase(0, data_sectors);
    if (erased == kStorageOk) {
      erased = sd_->erase(data_sectors, kHeaderSectors);
    }
    if (erased != kStorageOk) {
      ESP_LOGE(TAG, "secure erase failed: %s", StorageErrorName(erased));
      releaseLocked();
      state_ = StorageState::kError;
      return erased;
    }

    // docs/SD_STORAGE_PLAN.md 5.9: re-initialize the card after the erase
    // before writing the new header and filesystem. Some cards leave the bus in
    // a state where the next data command fails until CMD0/CMD8 run again.
    const int reinit = sd_->init();
    if (reinit != kStorageOk) {
      ESP_LOGE(TAG, "card did not re-initialize after secure erase: %s",
               StorageErrorName(reinit));
      releaseLocked();
      state_ = StorageState::kError;
      return reinit;
    }
    // CMD38 may change what the card reports. Re-read the capacity so the
    // header store and the volume geometry agree with the card we just erased.
    backend_sectors_ = sd_->sectorCount();
    updateGeometryLocked();
    if (volume_sectors_ == 0) {
      ESP_LOGE(TAG, "card reports %lu sectors after erase",
               (unsigned long)backend_sectors_);
      releaseLocked();
      state_ = StorageState::kError;
      return kStorageErrUnsupported;
    }
  }

  // The internal partition is a device cache, so its rebuild wipes the old
  // ciphertext. A card is not: formatting it only replaces the header and FAT.
  // Erasing every sector of a 64 GB card would take hours and is not what the
  // App's "format" confirmation promises; a caller that wants it asks for
  // secure_erase above.
  const MediumErase erase = sd_target ? MediumErase::kKeep : MediumErase::kWipe;
  int err = beginFormatLocked(secrets, erase);
  if (err != kStorageOk) {
    secureZero(&secrets, sizeof(secrets));
    releaseLocked();
    state_ = StorageState::kError;
    return err;
  }

  if (mkfs != nullptr) {
    // The hook writes through writeSectors(), which needs the volume mounted:
    // beginFormatLocked() already installed the new key for exactly this.
    if (!mkfs(ctx, this)) {
      ESP_LOGE(TAG, "mkfs hook failed; volume stays FORMATTING");
      secureZero(&secrets, sizeof(secrets));
      releaseLocked();
      state_ = StorageState::kNeedsFormat;
      return kStorageErrIo;
    }
  }

  // Clearing the flag rewrites both header copies with the same volume key. If
  // this fails the medium keeps FORMATTING, and the next open() asks for another
  // rebuild instead of mounting a volume whose key nobody recorded.
  const VolumeGeometry geometry{volume_sectors_, staging_sectors_};
  if (!headers_->store(secrets, geometry,
                       volumeHeaderFlagsForBackend(backend_))) {
    ESP_LOGE(TAG, "could not clear the FORMATTING flag");
    secureZero(&secrets, sizeof(secrets));
    releaseLocked();
    state_ = StorageState::kNeedsFormat;
    return kStorageErrIo;
  }
  secureZero(&secrets, sizeof(secrets));

  if (!sectors_.sync()) {
    releaseLocked();
    state_ = StorageState::kError;
    return kStorageErrIo;
  }

  state_ = StorageState::kReady;
  ESP_LOGI(TAG, "%s volume formatted: %lu sectors", kind,
           (unsigned long)volume_sectors_);
  return kStorageOk;
}

}  // namespace storage

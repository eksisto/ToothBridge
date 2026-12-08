// Logging is the one IDF dependency in this file. The host tests supply
// tools/host_tests/stubs/esp_log.h, so the same source runs in both builds.
#include <esp_log.h>

#include "storage/StorageManager.h"

#include <cstring>

namespace storage {
namespace {

const char* TAG = "STORAGE_MGR";

}  // namespace

const char* StorageErrorName(int err)
{
  switch (err) {
    case kStorageOk:
      return "ok";
    case kStorageErrInvalid:
      return "invalid argument";
    case kStorageErrNoMedium:
      return "no medium";
    case kStorageErrNoVolume:
      return "no volume";
    case kStorageErrForeign:
      return "foreign volume";
    case kStorageErrNeedsFormat:
      return "needs format";
    case kStorageErrIo:
      return "medium i/o failed";
    case kStorageErrCrypto:
      return "crypto failed";
    case kStorageErrUnsupported:
      return "unsupported";
    case kStorageErrNotReady:
      return "not ready";
    case kStorageErrRange:
      return "sector range outside the volume";
  }
  return "unknown";
}

void FillHeaderSecrets(HeaderSecrets* out)
{
  if (out == nullptr) {
    return;
  }
  FillRandom(out->volume_key, sizeof(out->volume_key));
  FillRandom(out->volume_id, sizeof(out->volume_id));
  FillRandom(out->hkdf_salt, sizeof(out->hkdf_salt));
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
  StorageStatus st;
  st.backend = backend_;
  st.state = state_;
  st.sd_present = false;  // phase 2
  const bool mounted = state_ == StorageState::kReady;
  st.encrypted = mounted;
  st.volume_sectors = mounted ? volume_sectors_ : 0;
  st.total_bytes = static_cast<uint64_t>(st.volume_sectors) * kSectorSize;
  st.free_bytes = free_bytes_;

  // max_file is the smaller of the volume and the free space, less FatFS' own
  // overhead. Both numbers are needed: a volume-sized answer would promise
  // space the filesystem does not have, and a free-space answer alone would
  // ignore the medium. Kept here so the one caller that reports it to the host
  // does not re-derive the margin and drift.
  uint64_t max_file = st.total_bytes;
  if (free_bytes_ != 0 && free_bytes_ < max_file) {
    max_file = free_bytes_;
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

int StorageManager::readSectors(uint32_t lba, void* buf, size_t count)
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
  return kStorageOk;
}

void StorageManager::close()
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  releaseLocked();
}

void StorageManager::updateGeometryLocked()
{
  volume_sectors_ = VolumeSectors(backend_sectors_);
}

// Drops every piece of the active volume. The medium keeps whatever it holds:
// closing is not a mutation, so a caller that closes mid-format leaves the
// FORMATTING flag behind and the next open() asks for a rebuild.
int StorageManager::releaseLocked()
{
  sectors_.end();
  headers_.reset();
  wrapper_.reset();
  cipher_.reset();
  internal_.reset();
  owned_region_.reset();

  backend_ = StorageBackend::kNone;
  state_ = StorageState::kAbsent;
  backend_sectors_ = 0;
  volume_sectors_ = 0;
  free_bytes_ = 0;
  return kStorageOk;
}

int StorageManager::open(StorageTarget target)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  releaseLocked();

  if (target == StorageTarget::kSd) {
    // Phase 2. Reported as "no medium" rather than "error": nothing is wrong,
    // the backend does not exist yet.
    state_ = StorageState::kAbsent;
    return kStorageErrNoMedium;
  }

  const int err = openInternal();
  if (err != kStorageOk) {
    return err;
  }
  return kStorageOk;
}

// Brings the internal partition up far enough to read its header: region,
// backend, wrapper, header store. No key is installed yet.
int StorageManager::openRawInternal()
{
  if (platform_.region == nullptr || platform_.master_key == nullptr ||
      platform_.wrapper == nullptr || platform_.cipher == nullptr) {
    // A manager built without a platform cannot open anything; say so instead of
    // dereferencing a null pointer three lines later.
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
  const uint32_t backend_sectors = internal_->sectorCount();
  if (VolumeSectors(backend_sectors) == 0) {
    // Too small to hold the header area plus one sector of volume.
    releaseLocked();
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
    releaseLocked();
    return kStorageErrCrypto;
  }
  wrapper_.reset(platform_.wrapper(platform_.ctx, master_key));
  secureZero(master_key, sizeof(master_key));
  if (!wrapper_) {
    releaseLocked();
    return kStorageErrCrypto;
  }

  headers_ = std::make_unique<VolumeHeaderStore>(internal_.get(), wrapper_.get());
  backend_ = StorageBackend::kInternal;
  backend_sectors_ = backend_sectors;
  updateGeometryLocked();
  return kStorageOk;
}

int StorageManager::openInternal()
{
  const int raw = openRawInternal();
  if (raw != kStorageOk) {
    state_ = (raw == kStorageErrNoMedium) ? StorageState::kAbsent
                                          : StorageState::kError;
    return raw;
  }

  VolumeHeader header;
  const HeaderLoad loaded = headers_->load(&header);
  switch (loaded) {
    case HeaderLoad::kIoError:
      // The medium could not be read. Formatting here would destroy a volume
      // that a working bus would have opened.
      ESP_LOGE(TAG, "internal volume header unreadable; not formatting");
      releaseLocked();
      state_ = StorageState::kError;
      return kStorageErrIo;

    case HeaderLoad::kAuthFailed:
      // A well-formed header that does not authenticate: written with another
      // device's master key, or edited. Reported as foreign so the caller can
      // tell "your flash now holds someone else's volume" from "your flash is
      // blank", and so it does not answer the wrong one with a format.
      ESP_LOGW(TAG, "internal volume header did not authenticate");
      headers_.reset();
      state_ = StorageState::kForeign;
      return kStorageErrForeign;

    case HeaderLoad::kNoVolume:
      // The partition is there and readable, it simply carries no volume. The
      // geometry is kept so the caller can size a rebuild, and backend() says
      // which medium it would be. What is dropped is the header store: nothing
      // may write a header until the caller has decided to format.
      ESP_LOGW(TAG, "no internal volume on a %lu-sector partition",
               (unsigned long)backend_sectors_);
      headers_.reset();
      state_ = StorageState::kNeedsFormat;
      return kStorageErrNoVolume;

    case HeaderLoad::kOk:
      break;
  }

  if (header.hasFlag(kHeaderFlagFormatting)) {
    // A previous format did not finish, so the filesystem on the medium is not
    // trustworthy. Mounting it would hand the host a half-built FAT.
    ESP_LOGW(TAG, "internal volume was mid-format; rebuild required");
    headers_.reset();
    state_ = StorageState::kNeedsFormat;
    return kStorageErrNeedsFormat;
  }

  uint8_t volume_key[kXtsKeyBytes] = {};
  if (!UnwrapVolumeKey(header, *wrapper_, volume_key)) {
    ESP_LOGE(TAG, "internal volume key did not unwrap");
    secureZero(volume_key, sizeof(volume_key));
    headers_.reset();
    state_ = StorageState::kForeign;
    return kStorageErrForeign;
  }

  cipher_.reset(platform_.cipher(platform_.ctx));
  if (!cipher_) {
    secureZero(volume_key, sizeof(volume_key));
    releaseLocked();
    state_ = StorageState::kError;
    return kStorageErrCrypto;
  }
  const bool began = sectors_.begin(internal_.get(), cipher_.get(),
                                    header.volume_id, volume_key);
  secureZero(volume_key, sizeof(volume_key));
  if (!began) {
    releaseLocked();
    state_ = StorageState::kError;
    return kStorageErrCrypto;
  }

  state_ = StorageState::kReady;
  ESP_LOGI(TAG, "internal volume ready: %lu sectors (%lu KiB), seq=%lu flags=0x%lx",
           (unsigned long)volume_sectors_,
           (unsigned long)((uint64_t)volume_sectors_ * kSectorSize / 1024),
           (unsigned long)header.seq, (unsigned long)header.flags);
  return kStorageOk;
}

// Erases the medium and writes the FORMATTING header, then mounts the XTS layer
// on the new key. Everything that holds a lock calls this; it assumes the lock
// is already held.
int StorageManager::beginFormatLocked(const HeaderSecrets& secrets)
{
  if (!internal_->eraseAll()) {
    ESP_LOGE(TAG, "erase of the internal partition failed");
    return kStorageErrIo;
  }

  // The header store works on the raw backend, so the new key pair is written
  // before the XTS layer can touch a volume sector.
  if (!headers_->store(secrets, kHeaderFlagFormatting)) {
    ESP_LOGE(TAG, "could not write the FORMATTING header");
    return kStorageErrIo;
  }

  cipher_.reset(platform_.cipher(platform_.ctx));
  if (!cipher_) {
    return kStorageErrCrypto;
  }
  if (!sectors_.begin(internal_.get(), cipher_.get(), secrets.volume_id,
                      secrets.volume_key)) {
    return kStorageErrCrypto;
  }
  backend_ = StorageBackend::kInternal;
  backend_sectors_ = internal_->sectorCount();
  updateGeometryLocked();
  state_ = StorageState::kReady;
  free_bytes_ = 0;
  return kStorageOk;
}

int StorageManager::format(StorageTarget target, bool confirmed, MkfsHook mkfs,
                           void* ctx)
{
  std::lock_guard<std::recursive_mutex> lock(mutex_);

  if (!confirmed) {
    // The one guard that keeps an SD card full of someone's photos intact. The
    // internal volume passes true, but the argument is not optional anywhere.
    return kStorageErrInvalid;
  }

  // Resolve the target the same way open() does, so the two cannot disagree
  // about what "active" means. Phase 1 has only the internal backend, so
  // anything that is not explicitly internal is either the active volume or a
  // medium this build does not have.
  switch (target) {
    case StorageTarget::kActive:
    case StorageTarget::kInternal:
      break;
    case StorageTarget::kSd:
      return kStorageErrUnsupported;
  }

  releaseLocked();
  const int raw = openRawInternal();
  if (raw != kStorageOk) {
    // Same mapping as open(): a board without the partition is not broken, it
    // just has no volume. openInternal() is not used here because it reads the
    // header, and format() is about to overwrite whatever is there.
    state_ = (raw == kStorageErrNoMedium) ? StorageState::kAbsent
                                          : StorageState::kError;
    return raw;
  }

  HeaderSecrets secrets;
  FillHeaderSecrets(&secrets);

  int err = beginFormatLocked(secrets);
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
  if (!headers_->store(secrets, 0)) {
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
  ESP_LOGI(TAG, "internal volume formatted: %lu sectors",
           (unsigned long)volume_sectors_);
  return kStorageOk;
}

}  // namespace storage

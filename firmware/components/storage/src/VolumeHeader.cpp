#include "storage/VolumeHeader.h"

#include <cstring>

#include "storage/StorageCrypto.h"

namespace storage {
namespace {

// Field offsets, see docs/SD_STORAGE_PLAN.md 5.3.
constexpr size_t kOffMagic = 0;
constexpr size_t kOffVersion = 8;
constexpr size_t kOffHeaderBytes = 10;
constexpr size_t kOffSeq = 12;
constexpr size_t kOffKeyBytes = 16;
constexpr size_t kOffCipher = 18;
constexpr size_t kOffVolumeId = 20;
constexpr size_t kOffFlags = 36;
constexpr size_t kOffHkdfSalt = 40;
constexpr size_t kOffVolumeSectors = 56;
constexpr size_t kOffStagingSectors = 60;
constexpr size_t kOffGcmNonce = 64;
constexpr size_t kOffWrappedKey = 76;
constexpr size_t kOffGcmTag = 140;
constexpr size_t kOffReserved = 156;

static_assert(kOffVolumeSectors == kOffHkdfSalt + kHkdfSaltBytes,
              "geometry follows the salt");
static_assert(kOffGcmNonce == kOffStagingSectors + 4,
              "nonce follows the geometry");
static_assert(kOffGcmNonce + kGcmNonceBytes == kHeaderAadBytes,
              "AAD must end where the nonce ends");
static_assert(kOffWrappedKey == kHeaderAadBytes, "wrapped key follows the AAD");
static_assert(kOffGcmTag == kOffWrappedKey + kXtsKeyBytes, "tag follows the key");
static_assert(kOffReserved == kOffGcmTag + kGcmTagBytes, "reserved tail offset");
static_assert(kOffReserved <= kHeaderBytes, "header must fit one sector");

uint16_t get16(const uint8_t* p)
{
  return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t get32(const uint8_t* p)
{
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

void put16(uint8_t* p, uint16_t v)
{
  p[0] = static_cast<uint8_t>(v & 0xFF);
  p[1] = static_cast<uint8_t>(v >> 8);
}

void put32(uint8_t* p, uint32_t v)
{
  p[0] = static_cast<uint8_t>(v & 0xFF);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
  p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
  p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

}  // namespace

void EncodeHeader(const VolumeHeader& header, uint8_t out[kHeaderBytes])
{
  std::memset(out, 0, kHeaderBytes);
  std::memcpy(out + kOffMagic, kHeaderMagic, sizeof(kHeaderMagic));
  put16(out + kOffVersion, kHeaderVersion);
  put16(out + kOffHeaderBytes, static_cast<uint16_t>(kHeaderBytes));
  put32(out + kOffSeq, header.seq);
  put16(out + kOffKeyBytes, static_cast<uint16_t>(kXtsKeyBytes));
  put16(out + kOffCipher, kHeaderCipherXtsAes256);
  std::memcpy(out + kOffVolumeId, header.volume_id, kVolumeIdBytes);
  put32(out + kOffFlags, header.flags);
  std::memcpy(out + kOffHkdfSalt, header.hkdf_salt, kHkdfSaltBytes);
  put32(out + kOffVolumeSectors, header.volume_sectors);
  put32(out + kOffStagingSectors, header.staging_sectors);
  std::memcpy(out + kOffGcmNonce, header.gcm_nonce, kGcmNonceBytes);
  std::memcpy(out + kOffWrappedKey, header.wrapped_key, kXtsKeyBytes);
  std::memcpy(out + kOffGcmTag, header.gcm_tag, kGcmTagBytes);
}

HeaderDecode DecodeHeader(const uint8_t in[kHeaderBytes], VolumeHeader* out)
{
  if (out == nullptr) {
    return HeaderDecode::kInvalid;
  }
  if (std::memcmp(in + kOffMagic, kHeaderMagic, sizeof(kHeaderMagic)) != 0) {
    return HeaderDecode::kInvalid;
  }
  if (get16(in + kOffVersion) != kHeaderVersion ||
      get16(in + kOffHeaderBytes) != kHeaderBytes ||
      get16(in + kOffKeyBytes) != kXtsKeyBytes ||
      get16(in + kOffCipher) != kHeaderCipherXtsAes256) {
    return HeaderDecode::kInvalid;
  }

  VolumeHeader header;
  header.seq = get32(in + kOffSeq);
  header.flags = get32(in + kOffFlags);
  std::memcpy(header.volume_id, in + kOffVolumeId, kVolumeIdBytes);
  std::memcpy(header.hkdf_salt, in + kOffHkdfSalt, kHkdfSaltBytes);
  header.volume_sectors = get32(in + kOffVolumeSectors);
  header.staging_sectors = get32(in + kOffStagingSectors);
  std::memcpy(header.gcm_nonce, in + kOffGcmNonce, kGcmNonceBytes);
  std::memcpy(header.wrapped_key, in + kOffWrappedKey, kXtsKeyBytes);
  std::memcpy(header.gcm_tag, in + kOffGcmTag, kGcmTagBytes);
  *out = header;
  return HeaderDecode::kOk;
}

void DeriveNonce(uint32_t seq, uint8_t out[kGcmNonceBytes])
{
  // Sixteen distinct sequence numbers among at most 2^32 are sufficient: the
  // store() only ever writes two copies per call, and both get a different
  // seq. The remaining bytes stay zero so a header stays cheap to compare.
  std::memset(out, 0, kGcmNonceBytes);
  put32(out, seq);
}

bool BuildHeader(const HeaderSecrets& secrets, const VolumeGeometry& geometry,
                 uint32_t seq, uint32_t flags, KeyWrapper& wrapper,
                 VolumeHeader* out)
{
  if (out == nullptr || geometry.volume_sectors == 0) {
    return false;
  }

  VolumeHeader header;
  header.seq = seq;
  header.flags = flags;
  std::memcpy(header.volume_id, secrets.volume_id, kVolumeIdBytes);
  std::memcpy(header.hkdf_salt, secrets.hkdf_salt, kHkdfSaltBytes);
  header.volume_sectors = geometry.volume_sectors;
  header.staging_sectors = geometry.staging_sectors;
  DeriveNonce(seq, header.gcm_nonce);

  // The AAD is the canonical encoding of everything before the wrapped key, so
  // the bytes that get authenticated are exactly the bytes that get stored.
  uint8_t aad[kHeaderAadBytes];
  uint8_t encoded[kHeaderBytes];
  EncodeHeader(header, encoded);
  std::memcpy(aad, encoded, kHeaderAadBytes);

  if (!wrapper.wrap(secrets.hkdf_salt, header.gcm_nonce, aad, secrets.volume_key,
                    header.wrapped_key, header.gcm_tag)) {
    secureZero(&header, sizeof(header));
    return false;
  }
  *out = header;
  return true;
}

bool UnwrapVolumeKey(const VolumeHeader& header, KeyWrapper& wrapper,
                     uint8_t key_out[kXtsKeyBytes])
{
  if (key_out == nullptr) {
    return false;
  }

  uint8_t encoded[kHeaderBytes];
  uint8_t aad[kHeaderAadBytes];
  EncodeHeader(header, encoded);
  std::memcpy(aad, encoded, kHeaderAadBytes);

  return wrapper.unwrap(header.hkdf_salt, header.gcm_nonce, aad,
                        header.wrapped_key, header.gcm_tag, key_out);
}

VolumeHeaderStore::VolumeHeaderStore(BlockDevice* backend, KeyWrapper* wrapper)
    : backend_(backend), wrapper_(wrapper)
{
}

uint32_t VolumeHeaderStore::volumeSectors() const
{
  if (backend_ == nullptr) {
    return 0;
  }
  return VolumeSectors(backend_->sectorCount());
}

uint32_t VolumeHeaderStore::slotSector(HeaderSlot slot) const
{
  const uint32_t sectors = backend_->sectorCount();
  const uint32_t base = sectors - kHeaderSectors;
  return slot == HeaderSlot::kB ? base + kHeaderCopySectors : base;
}

VolumeHeaderStore::CopyState VolumeHeaderStore::readCopy(HeaderSlot slot,
                                                         VolumeHeader* out) const
{
  if (backend_ == nullptr || wrapper_ == nullptr) {
    return CopyState::kInvalid;
  }

  uint8_t raw[kHeaderBytes];
  if (!backend_->read(slotSector(slot), raw, 1)) {
    return CopyState::kIoError;
  }

  VolumeHeader header;
  if (DecodeHeader(raw, &header) != HeaderDecode::kOk) {
    return CopyState::kInvalid;
  }

  uint8_t key[kXtsKeyBytes];
  const bool ok = UnwrapVolumeKey(header, *wrapper_, key);
  secureZero(key, sizeof(key));
  if (!ok) {
    return CopyState::kAuthFailed;
  }

  if (out != nullptr) {
    *out = header;
  }
  return CopyState::kOk;
}

HeaderLoad VolumeHeaderStore::load(VolumeHeader* out, HeaderSlot* slot)
{
  if (out == nullptr || wrapper_ == nullptr || volumeSectors() == 0) {
    return HeaderLoad::kNoVolume;
  }

  VolumeHeader a;
  VolumeHeader b;
  const CopyState state_a = readCopy(HeaderSlot::kA, &a);
  const CopyState state_b = readCopy(HeaderSlot::kB, &b);

  HeaderSlot chosen = HeaderSlot::kNone;
  if (state_a == CopyState::kOk && state_b == CopyState::kOk) {
    chosen = a.seq >= b.seq ? HeaderSlot::kA : HeaderSlot::kB;
  } else if (state_a == CopyState::kOk) {
    chosen = HeaderSlot::kA;
  } else if (state_b == CopyState::kOk) {
    chosen = HeaderSlot::kB;
  }

  if (chosen == HeaderSlot::kNone) {
    // An unreadable copy wins over the data judgements below: if we could not
    // read the medium we do not know whether the volume is fresh, foreign or
    // fine, and callers must not act as if they do.
    if (state_a == CopyState::kIoError || state_b == CopyState::kIoError) {
      return HeaderLoad::kIoError;
    }
    const bool tampered = state_a == CopyState::kAuthFailed ||
                          state_b == CopyState::kAuthFailed;
    return tampered ? HeaderLoad::kAuthFailed : HeaderLoad::kNoVolume;
  }

  *out = chosen == HeaderSlot::kA ? a : b;
  if (slot != nullptr) {
    *slot = chosen;
  }
  return HeaderLoad::kOk;
}

bool VolumeHeaderStore::writeAndVerify(HeaderSlot slot,
                                       const VolumeHeader& header)
{
  uint8_t want[kHeaderBytes];
  EncodeHeader(header, want);

  const uint32_t sector = slotSector(slot);
  if (!backend_->write(sector, want, 1)) {
    return false;
  }
  if (!backend_->sync()) {
    return false;
  }

  uint8_t got[kHeaderBytes];
  if (!backend_->read(sector, got, 1)) {
    return false;
  }
  return std::memcmp(want, got, kHeaderBytes) == 0;
}

bool VolumeHeaderStore::store(const HeaderSecrets& secrets,
                              const VolumeGeometry& geometry, uint32_t flags,
                              VolumeHeader* out)
{
  if (backend_ == nullptr || wrapper_ == nullptr || volumeSectors() == 0) {
    return false;
  }
  VolumeHeader current;
  HeaderSlot newest = HeaderSlot::kNone;
  uint32_t base = 0;
  const HeaderLoad loaded = load(&current, &newest);
  if (loaded == HeaderLoad::kOk) {
    base = current.seq;
  } else if (loaded == HeaderLoad::kIoError) {
    // Writing on top of an unreadable medium would guess at `seq`, and a wrong
    // guess reissues a (key, nonce) pair.
    return false;
  }
  if (base > UINT32_MAX - 2) {
    // The counters ran out after ~4 billion rewrites. Restarting them would
    // reuse (key, nonce) pairs for headers still on the medium, so refuse and
    // let the caller reformat, which mints a new volume key.
    return false;
  }

  // Rewrite the stale copy first so the newest authentic header survives a
  // power cut between the two writes.
  const HeaderSlot first =
      newest == HeaderSlot::kA ? HeaderSlot::kB : HeaderSlot::kA;
  const HeaderSlot second =
      first == HeaderSlot::kA ? HeaderSlot::kB : HeaderSlot::kA;

  VolumeHeader header;
  if (!BuildHeader(secrets, geometry, base + 1, flags, *wrapper_, &header)) {
    return false;
  }
  if (!writeAndVerify(first, header)) {
    return false;
  }

  if (!BuildHeader(secrets, geometry, base + 2, flags, *wrapper_, &header)) {
    return false;
  }
  if (!writeAndVerify(second, header)) {
    return false;
  }

  if (out != nullptr) {
    *out = header;
  }
  return true;
}

}  // namespace storage

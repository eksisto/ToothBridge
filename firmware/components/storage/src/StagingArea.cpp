#include "storage/StagingArea.h"

#include <cstring>

namespace storage {
namespace {

// "TBSTGJ01": a staged transfer journal, format 1.
constexpr char kMagic[8] = {'T', 'B', 'S', 'T', 'G', 'J', '0', '1'};
constexpr uint16_t kVersion = 1;

constexpr size_t kOffMagic = 0;
constexpr size_t kOffVersion = 8;
constexpr size_t kOffTransferId = 12;
constexpr size_t kOffSize = 16;
constexpr size_t kOffReceived = 20;
constexpr size_t kOffNameHash = 24;
constexpr size_t kOffCrc = 28;
constexpr size_t kCrcCovered = kOffCrc;

static_assert(kOffCrc + 4 <= kSectorSize, "journal must fit one sector");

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

uint32_t StagingCrc32(const void* data, size_t len)
{
  const auto* p = static_cast<const uint8_t*>(data);
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; i++) {
    crc ^= p[i];
    for (int bit = 0; bit < 8; bit++) {
      crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
  }
  return ~crc;
}

uint32_t StagingNameHash(const char* name)
{
  // FNV-1a, 32-bit. Not a security property: the caller compares it against a
  // stored value, and a collision only means a resume of the wrong file, which
  // the final SHA-256 then rejects.
  uint32_t hash = 2166136261u;
  if (name != nullptr) {
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(name);
         *p != 0; p++) {
      hash ^= *p;
      hash *= 16777619u;
    }
  }
  return hash;
}

bool EncodeStagingRecord(const StagingRecord& record,
                         uint8_t out[kSectorSize])
{
  if (out == nullptr || record.size == 0 || record.received > record.size) {
    return false;
  }
  std::memset(out, 0, kSectorSize);
  std::memcpy(out + kOffMagic, kMagic, sizeof(kMagic));
  put16(out + kOffVersion, kVersion);
  put32(out + kOffTransferId, record.transfer_id);
  put32(out + kOffSize, record.size);
  put32(out + kOffReceived, record.received);
  put32(out + kOffNameHash, record.name_hash);
  put32(out + kOffCrc, StagingCrc32(out, kCrcCovered));
  return true;
}

bool DecodeStagingRecord(const uint8_t in[kSectorSize], StagingRecord* out)
{
  if (in == nullptr || out == nullptr) {
    return false;
  }
  if (std::memcmp(in + kOffMagic, kMagic, sizeof(kMagic)) != 0) {
    return false;
  }
  if (get16(in + kOffVersion) != kVersion) {
    return false;
  }
  if (get32(in + kOffCrc) != StagingCrc32(in, kCrcCovered)) {
    return false;
  }

  StagingRecord record;
  record.transfer_id = get32(in + kOffTransferId);
  record.size = get32(in + kOffSize);
  record.received = get32(in + kOffReceived);
  record.name_hash = get32(in + kOffNameHash);
  if (record.size == 0 || record.received > record.size) {
    return false;
  }
  *out = record;
  return true;
}

void ClearStagingRecord(uint8_t out[kSectorSize])
{
  if (out != nullptr) {
    std::memset(out, 0, kSectorSize);
  }
}

ResumeCheck CheckResume(const StagingRecord* record, uint32_t transfer_id,
                        uint32_t size, uint32_t name_hash, uint32_t offset)
{
  if (record == nullptr) {
    return ResumeCheck::kNoRecord;
  }
  // The name is only stored as a hash, so a collision here means a resume of a
  // different file with the same size and id. The final SHA-256 rejects that.
  if (record->transfer_id != transfer_id || record->size != size ||
      record->name_hash != name_hash) {
    return ResumeCheck::kMismatch;
  }
  // The journal is written after the bytes it describes were issued to the
  // card, so `received` is a prefix that was written in order. It is not proof
  // of durability (the SD sync is a no-op), but a client offset past it would
  // leave a hole the final digest could only report after the whole copy.
  if (offset > record->received || offset > record->size) {
    return ResumeCheck::kOffsetAhead;
  }
  return ResumeCheck::kAccepted;
}

}  // namespace storage

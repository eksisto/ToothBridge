#pragma once

#include <cstddef>
#include <cstdint>

#include "storage/BlockDevice.h"
#include "storage/VolumeHeader.h"

namespace storage {

// The staging area sits between the FAT volume and the volume header copies:
//
//   LBA 0 .. volume_sectors-1                 FAT volume, encrypted
//   LBA volume_sectors                        staging journal, encrypted
//   LBA volume_sectors+1 .. +staging_sectors-1 staged file bytes, encrypted
//   LBA N-16 .. N-1                           volume header copies
//
// A file received over BLE is written here first and only copied into the FAT
// volume on FILE_END, so the host keeps seeing a consistent old volume for the
// whole transfer. The area is never exposed to the host or to FatFS. The
// geometry constants (kStagingJournalSector, StagingDataSectors) live in
// VolumeHeader.h with the rest of the on-medium layout.
//
// The journal in the first sector of the area is written after the bytes it
// describes have been issued to the medium, so it never names a sector the
// transfer did not write. It does NOT prove durability: SdBackend::sync() is a
// no-op on the device (sdmmc_write_sectors() has no flush command), so what
// survives a power cut is up to the card's write cache. Resume is guaranteed
// across a BLE disconnect; power-loss resume is unverified.
// It is encrypted with the volume key like the data: a journal left over from
// a previous volume decrypts to garbage and fails the magic check, so a format
// invalidates it without any extra erase.

// What the journal records about the transfer currently in the staging area.
//
// There is deliberately no filename here, only a hash: the journal is
// encrypted at rest, but a name is user data that does not need to be stored
// twice. The App resends the name with its resume request and the firmware
// compares the hash.
struct StagingRecord {
  uint32_t transfer_id = 0;
  uint32_t size = 0;      // whole file, in bytes
  uint32_t received = 0;  // bytes in the data area that are valid
  uint32_t name_hash = 0;
};

// FNV-1a over the sanitized file name. A stable 32-bit tag is enough: the
// transfer id, the size and the final SHA-256 already have to match, and this
// only catches "the App resumed with a different file".
uint32_t StagingNameHash(const char* name);

// Serializes a record into one sector. The reserved tail is zeroed.
bool EncodeStagingRecord(const StagingRecord& record,
                         uint8_t out[kSectorSize]);

// Parses and checks a journal sector. Returns false for a blank sector, an old
// format, a CRC mismatch, or a record whose fields contradict each other.
bool DecodeStagingRecord(const uint8_t in[kSectorSize], StagingRecord* out);

// Fills `out` with a journal sector that no DecodeStagingRecord() accepts.
void ClearStagingRecord(uint8_t out[kSectorSize]);

// CRC-32 (IEEE 802.3, reflected 0xEDB88320) over `len` bytes. Exposed because
// the journal is the only user today and a test compares it against a known
// value.
uint32_t StagingCrc32(const void* data, size_t len);

// Why a non-zero resume request was accepted or rejected. Kept as a value so
// the transfer code maps it to one message and the host tests can drive every
// branch without a card.
enum class ResumeCheck {
  kAccepted,     // record matches and the offset is backed by staged bytes
  kNoRecord,     // the journal sector held nothing decodable: start over
  kMismatch,     // a different transfer id, size or name
  kOffsetAhead,  // the client's last ACK is ahead of what the medium holds
};

// Validates a resume request (offset > 0) against the decoded journal.
// `record` is null when the journal sector did not decode. `name_hash` is
// StagingNameHash() of the sanitized name in the request: the journal never
// stores the name itself. An offset equal to `received` is valid; only a
// larger one would leave a hole in the sequence.
//
// `received` bounds what was written, not what was flushed - see the note on
// the journal above for what that means after a power cut.
ResumeCheck CheckResume(const StagingRecord* record, uint32_t transfer_id,
                        uint32_t size, uint32_t name_hash, uint32_t offset);

}  // namespace storage

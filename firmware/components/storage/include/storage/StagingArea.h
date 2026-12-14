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
// describes, so a resume offset it reports is always backed by staged data.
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

}  // namespace storage

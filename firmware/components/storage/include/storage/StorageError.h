#pragma once

namespace storage {

// esp_err_t-shaped codes, so mscSpike can return them without this component
// depending on ESP-IDF. The numeric values deliberately do not collide with
// ESP_ERR_*.
//
// A separate header because the backends return these codes: SdBackend.h and
// SdBackend.cpp must not include StorageManager.h, which is the class that owns
// them. A backend that reaches back into the manager is the wrong direction.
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

}  // namespace storage

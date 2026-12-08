#pragma once

#include "storage/StorageManager.h"

namespace storage {

// The device set of platform hooks for StorageManager: the "storage" data
// partition, mbedTLS cipher and wrapper, and KeyStore for the master key.
//
// Only built in firmware images. A host test passes its own StoragePlatform
// with an OpenSSL cipher and an in-memory region, which is why StorageManager
// itself has no IDF dependency.
StoragePlatform DeviceStoragePlatform();

// Label of the data partition the internal volume lives in. Exposed so a
// partition-table change is one edit.
inline constexpr char kInternalPartitionLabel[] = "storage";

}  // namespace storage

#include "storage/StorageManagerDevice.h"

#include "esp_log.h"
#include "esp_partition.h"

#include "storage/MbedTlsCrypto.h"
#include "storage/PartitionFlashRegion.h"

namespace storage {
namespace {

const char* TAG = "STORAGE_MGR";

// The partition does not move while the device runs, so the found descriptor is
// cached. esp_partition_find_first() returns a pointer into the static partition
// table, not memory the caller owns.
const esp_partition_t* internalPartition()
{
  static const esp_partition_t* partition = nullptr;
  if (partition == nullptr) {
    partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                        ESP_PARTITION_SUBTYPE_DATA_FAT,
                                        kInternalPartitionLabel);
    if (partition == nullptr) {
      ESP_LOGE(TAG, "partition '%s' not found in the partition table",
               kInternalPartitionLabel);
    }
  }
  return partition;
}

FlashRegion* deviceRegion(void*)
{
  const esp_partition_t* partition = internalPartition();
  if (partition == nullptr) {
    return nullptr;
  }
  return new PartitionFlashRegion(partition);
}

XtsCipher* deviceCipher(void*)
{
  return new MbedTlsXtsCipher();
}

KeyWrapper* deviceWrapper(void*, const uint8_t master_key[kMasterKeyBytes])
{
  return new MbedTlsKeyWrapper(master_key);
}

KeyStoreStatus deviceMasterKey(void*, uint8_t* out)
{
  // The process-wide instance: two managers must not each open NVS and hold a
  // copy of the master key.
  return KeyStore::instance().ensureMasterKey(out);
}

}  // namespace

StoragePlatform DeviceStoragePlatform()
{
  StoragePlatform platform;
  platform.ctx = nullptr;
  platform.region = &deviceRegion;
  platform.cipher = &deviceCipher;
  platform.wrapper = &deviceWrapper;
  platform.master_key = &deviceMasterKey;
  return platform;
}

}  // namespace storage

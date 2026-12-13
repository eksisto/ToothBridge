#include "mscSpikeInternal.h"

#include <cstring>

#include "tusb.h"

using namespace mscspike;

static uint8_t s_bounce[8192];

// TinyUSB's SCSI enum only lists MODE SENSE(6); MODE SENSE(10) is 0x5A.
#define SCSI_CMD_MODE_SENSE_10 0x5A

// ---------------------------------------------------------------- MSC ------

// Maps a StorageManager read failure to a SCSI sense code. A range error is the
// host asking for sectors past the medium, which is ILLEGAL REQUEST; a medium
// error is the flash or bus failing, which the host may retry.
static void setReadSense(uint8_t lun, int err)
{
  if (err == storage::kStorageErrRange) {
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00);
  } else if (err == storage::kStorageErrNotReady) {
    tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
  } else {
    tud_msc_set_sense(lun, SCSI_SENSE_MEDIUM_ERROR, 0x11, 0x00);
  }
}

extern "C" {

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16],
                        uint8_t product_rev[4])
{
  (void)lun;
  memset(vendor_id, ' ', 8);
  memset(product_id, ' ', 16);
  memset(product_rev, ' ', 4);
  memcpy(vendor_id, "ToothPST", 8);
  memcpy(product_id, "Read-Only Disk", 14);
  memcpy(product_rev, "1.0", 3);
}

bool tud_msc_test_unit_ready_cb(uint8_t lun)
{
  if (!s_ready) {
    tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00); // medium not present
    return false;
  }
  return true;
}

void tud_msc_capacity_cb(uint8_t lun, uint32_t* block_count, uint16_t* block_size)
{
  (void)lun;
  // s_capacity_blocks is published by the tasks that mount a volume, so this
  // callback never waits on the manager lock. It is 0 unless a volume is ready.
  *block_count = s_capacity_blocks.load();
  *block_size = (uint16_t)kBlockSize;
}

bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start,
                           bool load_eject)
{
  (void)lun;
  (void)power_condition;
  (void)start;
  (void)load_eject;
  return true;
}

int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void* buffer,
                          uint32_t bufsize)
{
  if (!s_ready) {
    tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
    return -1;
  }

  if (s_storage == nullptr) {
    tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
    return -1;
  }

  const uint32_t volume_blocks = s_capacity_blocks.load();
  if (volume_blocks == 0) {
    tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
    return -1;
  }
  const uint64_t start = (uint64_t)lba * kBlockSize + offset;
  const uint64_t volume_bytes = (uint64_t)volume_blocks * kBlockSize;
  if (start + bufsize > volume_bytes) {
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00); // LBA out of range
    return -1;
  }

  // Aligned reads go straight into the caller's buffer: StorageManager decrypts
  // into it. Reads of an aligned range are what the host issues for the block
  // layer.
  if (offset == 0 && (bufsize % kBlockSize) == 0) {
    // tryReadSectors(): a format holds the manager lock for its whole run. A
    // blocking read here would stall the TinyUSB task (and HID) for minutes; the
    // host retries a NOT READY read.
    const int err = s_storage->tryReadSectors(lba, buffer, bufsize / kBlockSize);
    if (err != storage::kStorageOk) {
      setReadSense(lun, err);
      return -1;
    }
    return (int32_t)bufsize;
  }

  // Safety net for partial-block reads: decrypt whole sectors into the bounce
  // buffer, then slice. The volume is encrypted per sector, so a partial sector
  // cannot be decrypted in place.
  const uint32_t first = (uint32_t)(start / kBlockSize);
  const uint32_t last = (uint32_t)((start + bufsize - 1) / kBlockSize);
  const uint32_t total = (last - first + 1) * kBlockSize;
  if (total > sizeof(s_bounce)) {
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00);
    return -1;
  }
  const int err = s_storage->tryReadSectors(first, s_bounce, last - first + 1);
  if (err != storage::kStorageOk) {
    setReadSense(lun, err);
    return -1;
  }
  memcpy(buffer, s_bounce + (start - (uint64_t)first * kBlockSize), bufsize);
  return (int32_t)bufsize;
}

bool tud_msc_is_writable_cb(uint8_t lun)
{
  (void)lun;
  // TinyUSB uses this for MODE SENSE(6) and rejects WRITE(10) before it
  // reaches tud_msc_write10_cb. Returning false makes the host mount the
  // volume read-only instead of letting writes fail only at I/O time.
  return false;
}

int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset,
                           uint8_t* buffer, uint32_t bufsize)
{
  (void)lba;
  (void)offset;
  (void)buffer;
  (void)bufsize;
  // Defence in depth: TinyUSB normally rejects the write via
  // tud_msc_is_writable_cb() before this callback is reached.
  tud_msc_set_sense(lun, SCSI_SENSE_DATA_PROTECT, 0x27, 0x00);
  return -1;
}

int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void* buffer,
                        uint16_t bufsize)
{
  switch (scsi_cmd[0]) {
    case SCSI_CMD_PREVENT_ALLOW_MEDIUM_REMOVAL:
      return 0;

    case SCSI_CMD_MODE_SENSE_6: {
      if (bufsize < 4) return -1;
      uint8_t* out = (uint8_t*)buffer;
      out[0] = 3;
      out[1] = 0;
      out[2] = 0x80; // write-protected
      out[3] = 0;
      return 4;
    }

    case SCSI_CMD_MODE_SENSE_10: {
      if (bufsize < 8) return -1;
      uint8_t* out = (uint8_t*)buffer;
      out[0] = 0;
      out[1] = 6;
      out[2] = 0;
      out[3] = 0x80; // write-protected
      out[4] = 0;
      out[5] = 0;
      out[6] = 0;
      out[7] = 0;
      return 8;
    }

    default:
      tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
      return -1;
  }
}

} // extern "C"


#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#include "storage/BlockDevice.h"

namespace storage::test {

// In-memory BlockDevice with fault and power-cut injection.
//
// A "power cut" is a write or read budget: when the budget is exhausted the
// device is dead and every further call fails. Data survives dead periods, so
// a test can cut power in the middle of a header update and then re-read the
// medium the way the next boot would.
class FakeBlockDevice final : public BlockDevice {
 public:
  explicit FakeBlockDevice(uint32_t sectors)
      : data_(static_cast<size_t>(sectors) * kSectorSize, 0)
  {
  }

  uint32_t sectorCount() const override
  {
    return static_cast<uint32_t>(data_.size() / kSectorSize);
  }

  bool read(uint32_t lba, void* dst, uint32_t count) override
  {
    if (!takeToken(read_budget_)) {
      return false;
    }
    if (dst == nullptr || !inRange(lba, count)) {
      return false;
    }
    std::memcpy(dst, data_.data() + offset(lba), bytes(count));
    return true;
  }

  bool write(uint32_t lba, const void* src, uint32_t count) override
  {
    if (!takeToken(write_budget_)) {
      return false;
    }
    if (src == nullptr || !inRange(lba, count)) {
      return false;
    }
    std::memcpy(data_.data() + offset(lba), src, bytes(count));
    writes_++;
    return true;
  }

  bool sync() override { return !dead_; }

  // Fails the write after `allowed` successful ones, then dies.
  void failWritesAfter(uint64_t allowed) { write_budget_ = allowed; }

  // Fails the read after `allowed` successful ones, then dies.
  void failReadsAfter(uint64_t allowed) { read_budget_ = allowed; }

  // Simulates a reboot: the medium keeps its contents, faults are cleared.
  void clearFaults()
  {
    dead_ = false;
    write_budget_ = kUnlimited;
    read_budget_ = kUnlimited;
  }

  void wipe()
  {
    std::fill(data_.begin(), data_.end(), 0);
    writes_ = 0;
  }

  uint64_t writeCount() const { return writes_; }
  uint8_t* bytes() { return data_.data(); }
  size_t sizeBytes() const { return data_.size(); }

  // True when `needle` appears anywhere on the medium. Used to assert that no
  // plaintext leaked into ciphertext space.
  bool contains(const void* needle, size_t len) const
  {
    if (len == 0 || len > data_.size()) {
      return false;
    }
    const auto* n = static_cast<const uint8_t*>(needle);
    return std::search(data_.begin(), data_.end(), n, n + len) != data_.end();
  }

  bool rangeIsZero(uint32_t lba, uint32_t count) const
  {
    if (!inRange(lba, count)) {
      return false;
    }
    const uint8_t* p = data_.data() + offset(lba);
    for (size_t i = 0; i < bytes(count); i++) {
      if (p[i] != 0) {
        return false;
      }
    }
    return true;
  }

 private:
  static constexpr uint64_t kUnlimited = std::numeric_limits<uint64_t>::max();

  bool takeToken(uint64_t& budget)
  {
    if (dead_) {
      return false;
    }
    if (budget == 0) {
      dead_ = true;
      return false;
    }
    if (budget != kUnlimited) {
      budget--;
    }
    return true;
  }

  bool inRange(uint32_t lba, uint32_t count) const
  {
    const uint32_t sectors = sectorCount();
    if (count == 0) {
      return true;
    }
    if (lba >= sectors) {
      return false;
    }
    return count <= sectors - lba;
  }

  static size_t offset(uint32_t lba) { return static_cast<size_t>(lba) * kSectorSize; }
  static size_t bytes(uint32_t count) { return static_cast<size_t>(count) * kSectorSize; }

  std::vector<uint8_t> data_;
  uint64_t write_budget_ = kUnlimited;
  uint64_t read_budget_ = kUnlimited;
  uint64_t writes_ = 0;
  bool dead_ = false;
};

}  // namespace storage::test

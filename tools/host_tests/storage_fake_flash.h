#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

#include "storage/InternalBackend.h"

namespace storage::test {

// In-memory NOR flash with the two rules that break naive code:
//
//   * erased cells read as 0xFF,
//   * programming can only clear bits, so a program into a cell that is not
//     0xFF fails instead of silently ANDing.
//
// The second rule is what catches a missing erase in the 4 KB read-modify-write
// path: a second write to the same block without an erase returns false.
class FakeFlashRegion final : public FlashRegion {
 public:
  explicit FakeFlashRegion(uint32_t size_bytes) : data_(size_bytes, 0xFF) {}

  uint32_t sizeBytes() const override
  {
    return static_cast<uint32_t>(data_.size());
  }

  bool read(uint32_t offset, void* dst, uint32_t len) override
  {
    if (dst == nullptr && len != 0) {
      return false;
    }
    if (!rangeOk(offset, len)) {
      return false;
    }
    if (!takeToken(read_budget_)) {
      return false;
    }
    std::copy(data_.begin() + offset, data_.begin() + offset + len,
              static_cast<uint8_t*>(dst));
    reads_++;
    return true;
  }

  bool write(uint32_t offset, const void* src, uint32_t len) override
  {
    if (src == nullptr && len != 0) {
      return false;
    }
    if (!rangeOk(offset, len)) {
      return false;
    }
    if (!takeToken(write_budget_)) {
      return false;
    }
    const auto* in = static_cast<const uint8_t*>(src);
    for (uint32_t i = 0; i < len; i++) {
      // Programming an already-programmed cell: only 1 -> 0 transitions are
      // possible on real NOR flash.
      if ((data_[offset + i] & in[i]) != in[i]) {
        return false;
      }
    }
    for (uint32_t i = 0; i < len; i++) {
      data_[offset + i] &= in[i];
    }
    programs_++;
    return true;
  }

  bool erase(uint32_t offset) override
  {
    if (!rangeOk(offset, eraseBlockBytes()) ||
        offset % eraseBlockBytes() != 0) {
      return false;
    }
    if (!takeToken(erase_budget_)) {
      return false;
    }
    std::fill(data_.begin() + offset, data_.begin() + offset + eraseBlockBytes(),
              static_cast<uint8_t>(0xFF));
    erases_++;
    return true;
  }

  void failWritesAfter(uint64_t allowed) { write_budget_ = allowed; }
  void failErasesAfter(uint64_t allowed) { erase_budget_ = allowed; }
  void failReadsAfter(uint64_t allowed) { read_budget_ = allowed; }
  void clearFaults()
  {
    write_budget_ = kUnlimited;
    erase_budget_ = kUnlimited;
    read_budget_ = kUnlimited;
  }

  uint64_t programCount() const { return programs_; }
  uint64_t eraseCount() const { return erases_; }
  uint64_t readCount() const { return reads_; }

  // The raw medium. Tests use it to model a flash cell that rots or a medium
  // that lies about a write that reported success.
  std::vector<uint8_t>& bytes() { return data_; }

  bool contains(const void* needle, size_t len) const
  {
    if (len == 0 || len > data_.size()) {
      return false;
    }
    const auto* n = static_cast<const uint8_t*>(needle);
    return std::search(data_.begin(), data_.end(), n, n + len) != data_.end();
  }

  bool regionIsErased(uint32_t offset, uint32_t len) const
  {
    if (!rangeOk(offset, len)) {
      return false;
    }
    for (uint32_t i = 0; i < len; i++) {
      if (data_[offset + i] != 0xFF) {
        return false;
      }
    }
    return true;
  }

 private:
  static constexpr uint64_t kUnlimited = ~uint64_t{0};

  bool rangeOk(uint32_t offset, uint32_t len) const
  {
    return static_cast<uint64_t>(offset) + len <= data_.size();
  }

  bool takeToken(uint64_t& budget)
  {
    if (budget == 0) {
      return false;
    }
    if (budget != kUnlimited) {
      budget--;
    }
    return true;
  }

  std::vector<uint8_t> data_;
  uint64_t read_budget_ = kUnlimited;
  uint64_t write_budget_ = kUnlimited;
  uint64_t erase_budget_ = kUnlimited;
  uint64_t reads_ = 0;
  uint64_t programs_ = 0;
  uint64_t erases_ = 0;
};

}  // namespace storage::test

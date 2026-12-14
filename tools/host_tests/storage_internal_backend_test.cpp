// Host tests for InternalBackend: the flash read-modify-write path that turns a
// 4 KB-erase partition into 512-byte sectors.
//
// The fake region enforces the two NOR flash rules that break naive code:
// erased cells read 0xFF, and programming can only clear bits. A missing erase
// therefore shows up as a hard failure instead of silently passing.

#include <cstdio>
#include <cstring>
#include <vector>

#include "storage/InternalBackend.h"
#include "storage/SecureBlockDevice.h"
#include "storage/VolumeHeader.h"
#include "storage_crypto_openssl.h"
#include "storage_fake_flash.h"

namespace {

int failures = 0;
const char* test_name = "";

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "FAIL [%s] %s:%d: %s\n", test_name, __FILE__,     \
                   __LINE__, #cond);                                         \
      failures++;                                                            \
    }                                                                        \
  } while (0)

#define RUN(fn)                                                              \
  do {                                                                       \
    test_name = #fn;                                                         \
    fn();                                                                    \
  } while (0)

// 1 MB partition: 256 erase blocks, 2048 sectors. Matches the shape of the
// custom board's storage partition (a multiple of 4 KB, larger than the
// 16-sector header area).
constexpr uint32_t kPartitionBytes = 1024 * 1024;

void fill(uint8_t* buf, size_t len, uint8_t seed)
{
  for (size_t i = 0; i < len; i++) {
    buf[i] = static_cast<uint8_t>(seed + i);
  }
}

// One CHECK per region instead of one per byte: a failed byte loop prints 512
// identical lines and hides the assertion that actually broke.
bool allBytes(const uint8_t* buf, size_t len, uint8_t value)
{
  for (size_t i = 0; i < len; i++) {
    if (buf[i] != value) {
      return false;
    }
  }
  return true;
}

void testGeometry()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  CHECK(backend.valid());
  CHECK(backend.sectorCount() == kPartitionBytes / storage::kSectorSize);
  CHECK(backend.sectorCount() == 2048);
  CHECK(!backend.hasPendingWrite());
}

void testSingleSectorRoundTrip()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  uint8_t want[storage::kSectorSize];
  fill(want, sizeof(want), 0x11);
  CHECK(backend.write(3, want, 1));
  CHECK(backend.sync());

  uint8_t got[storage::kSectorSize] = {};
  CHECK(backend.read(3, got, 1));
  CHECK(std::memcmp(got, want, sizeof(want)) == 0);

  // The neighbours in the same 4 KB block must be untouched: the block was
  // erased and rebuilt from a copy that had 0xFF around the written sector.
  for (uint32_t lba = 0; lba < 8; lba++) {
    if (lba == 3) {
      continue;
    }
    uint8_t other[storage::kSectorSize];
    CHECK(backend.read(lba, other, 1));
    CHECK(allBytes(other, sizeof(other), 0xFF));
  }
}

void testReadSeesPendingWrite()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  // Write a sector that does not complete a block, so the cache stays dirty.
  uint8_t want[storage::kSectorSize];
  fill(want, sizeof(want), 0x22);
  CHECK(backend.write(1, want, 1));
  CHECK(backend.hasPendingWrite());

  // A read of the same sector must return the pending bytes, not the medium.
  uint8_t got[storage::kSectorSize] = {};
  CHECK(backend.read(1, got, 1));
  CHECK(std::memcmp(got, want, sizeof(want)) == 0);

  // A read of a different sector in the same block comes from the cache too,
  // because the block has not reached the medium yet.
  CHECK(backend.read(5, got, 1));
  CHECK(allBytes(got, sizeof(got), 0xFF));
}

void testReadAfterSyncComesFromTheMedium()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  uint8_t want[storage::kSectorSize];
  fill(want, sizeof(want), 0x24);
  CHECK(backend.write(2, want, 1));
  CHECK(backend.sync());

  // Corrupt the medium behind the backend's back. A clean cached block is only
  // a copy of the medium, so the read has to report what flash holds - this is
  // what makes a header copy read back after sync() a real verification.
  flash.bytes()[2 * storage::kSectorSize] = 0x00;

  uint8_t got[storage::kSectorSize] = {};
  CHECK(backend.read(2, got, 1));
  CHECK(got[0] == 0x00);
  CHECK(std::memcmp(got + 1, want + 1, sizeof(got) - 1) == 0);
}

void testBlockBoundaryFlushes()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  // Writing the last sector of a block completes it and flushes immediately.
  uint8_t want[storage::kSectorSize];
  fill(want, sizeof(want), 0x33);
  CHECK(backend.write(7, want, 1));
  CHECK(!backend.hasPendingWrite());
  CHECK(flash.eraseCount() == 1);
  CHECK(flash.programCount() == 1);
}

void testRewriteSameSectorErasesAgain()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  uint8_t first[storage::kSectorSize];
  uint8_t second[storage::kSectorSize];
  fill(first, sizeof(first), 0x40);
  fill(second, sizeof(second), 0x80);

  CHECK(backend.write(2, first, 1));
  CHECK(backend.sync());
  // The second write must erase the block before programming, otherwise the
  // fake flash rejects the program and this returns false.
  CHECK(backend.write(2, second, 1));
  CHECK(backend.sync());
  CHECK(flash.eraseCount() == 2);

  uint8_t got[storage::kSectorSize] = {};
  CHECK(backend.read(2, got, 1));
  CHECK(std::memcmp(got, second, sizeof(second)) == 0);
}

void testMultiSectorAcrossBlocks()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  // 21 sectors spans three erase blocks.
  const uint32_t sectors = 21;
  std::vector<uint8_t> want(sectors * storage::kSectorSize);
  fill(want.data(), want.size(), 0x50);

  CHECK(backend.write(4, want.data(), sectors));
  CHECK(backend.sync());

  std::vector<uint8_t> got(want.size(), 0);
  CHECK(backend.read(4, got.data(), sectors));
  CHECK(std::memcmp(got.data(), want.data(), want.size()) == 0);

  // Sector 3 and sector 25 share blocks with the written range but were not
  // written, so they must still read as erased.
  uint8_t probe[storage::kSectorSize];
  CHECK(backend.read(3, probe, 1));
  CHECK(allBytes(probe, sizeof(probe), 0xFF));
  CHECK(backend.read(25, probe, 1));
  CHECK(allBytes(probe, sizeof(probe), 0xFF));
}

void testFullBlockWriteSkipsTheLoad()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  // MSC hands the device 4 KB at a time, and a full erase block has nothing to
  // preserve, so the read-modify-write load would be pure waste.
  std::vector<uint8_t> block(8 * storage::kSectorSize);
  fill(block.data(), block.size(), 0x2C);
  const uint64_t reads = flash.readCount();
  CHECK(backend.write(0, block.data(), 8));
  CHECK(flash.readCount() == reads);

  // A partial block still has to be loaded before it can be patched.
  uint8_t one[storage::kSectorSize];
  fill(one, sizeof(one), 0x2D);
  const uint64_t before = flash.readCount();
  CHECK(backend.write(8, one, 1));
  CHECK(flash.readCount() == before + 1);
}

void testOutOfRange()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  uint8_t buf[storage::kSectorSize] = {};
  const uint32_t last = backend.sectorCount() - 1;

  CHECK(backend.read(last, buf, 1));
  CHECK(!backend.read(last, buf, 2));
  CHECK(!backend.read(backend.sectorCount(), buf, 1));
  CHECK(!backend.write(last, buf, 2));
  CHECK(!backend.read(0xFFFFFFFFu, buf, 1));

  // Zero-length calls are no-ops even past the end.
  CHECK(backend.read(backend.sectorCount(), buf, 0));
  CHECK(backend.write(backend.sectorCount(), buf, 0));
}

void testRawReadFlushesPendingWrite()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  uint8_t want[storage::kSectorSize];
  fill(want, sizeof(want), 0x66);
  CHECK(backend.write(0, want, 1));  // not a block boundary, stays cached
  CHECK(backend.hasPendingWrite());

  uint8_t got[storage::kSectorSize] = {};
  CHECK(backend.rawRead(0, got, 1));
  CHECK(backend.hasPendingWrite() == false);
  CHECK(std::memcmp(got, want, sizeof(want)) == 0);
}

void testRawWritePreservesNeighboursInBlock()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  // Two sectors in the same erase block, written separately. The second raw
  // write must not wipe the first: the block is read, patched, erased and
  // reprogrammed.
  uint8_t a[storage::kSectorSize];
  uint8_t b[storage::kSectorSize];
  fill(a, sizeof(a), 0xA0);
  fill(b, sizeof(b), 0xB0);

  CHECK(backend.rawWrite(2040, a, 1));
  CHECK(backend.rawWrite(2047, b, 1));

  uint8_t got[storage::kSectorSize] = {};
  CHECK(backend.rawRead(2040, got, 1));
  CHECK(std::memcmp(got, a, sizeof(a)) == 0);
  CHECK(backend.rawRead(2047, got, 1));
  CHECK(std::memcmp(got, b, sizeof(b)) == 0);
}

void testRawWriteSpansBlocks()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  // The header area is the last 16 sectors: two erase blocks.
  const uint32_t header_start = storage::VolumeSectors(backend.sectorCount());
  std::vector<uint8_t> want(2 * storage::kSectorSize);
  fill(want.data(), want.size(), 0xC0);

  CHECK(backend.rawWrite(header_start, want.data(), 2));

  std::vector<uint8_t> got(want.size(), 0);
  CHECK(backend.rawRead(header_start, got.data(), 2));
  CHECK(std::memcmp(got.data(), want.data(), want.size()) == 0);

  // The sectors after the written pair are still erased.
  uint8_t probe[storage::kSectorSize];
  CHECK(backend.rawRead(header_start + 2, probe, 1));
  CHECK(allBytes(probe, sizeof(probe), 0xFF));
}

void testZeroLengthRawCallsAreNoOps()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  uint8_t want[storage::kSectorSize];
  fill(want, sizeof(want), 0x2E);
  CHECK(backend.write(0, want, 1));
  CHECK(backend.sync());
  const uint64_t erases = flash.eraseCount();
  const uint64_t programs = flash.programCount();

  // inRange() accepts a zero-length call anywhere, including past the end. A
  // raw write must honour that without touching a single block: (lba + count
  // - 1) underflows when both are 0 and used to erase the whole partition.
  uint8_t buf[storage::kSectorSize] = {};
  CHECK(backend.rawWrite(0, buf, 0));
  CHECK(backend.rawWrite(backend.sectorCount(), buf, 0));
  CHECK(backend.rawWrite(backend.sectorCount() - 1, buf, 0));
  CHECK(backend.rawRead(0, buf, 0));
  CHECK(flash.eraseCount() == erases);
  CHECK(flash.programCount() == programs);

  uint8_t got[storage::kSectorSize] = {};
  CHECK(backend.read(0, got, 1));
  CHECK(std::memcmp(got, want, sizeof(want)) == 0);
}

void testFailedRawWriteDoesNotLeaveStaleCache()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  uint8_t old_bytes[storage::kSectorSize];
  std::vector<uint8_t> new_bytes(8 * storage::kSectorSize);
  fill(old_bytes, sizeof(old_bytes), 0x11);
  fill(new_bytes.data(), new_bytes.size(), 0x22);

  // Cache block 0, let the flush rawWrite performs through, then fail the
  // program. The block is erased on the medium, so the cache must not keep
  // serving its old contents.
  CHECK(backend.write(0, old_bytes, 1));
  flash.failWritesAfter(1);
  CHECK(!backend.rawWrite(0, new_bytes.data(), 8));
  flash.clearFaults();
  CHECK(flash.regionIsErased(0, storage::kSectorSize));

  uint8_t got[storage::kSectorSize] = {};
  CHECK(backend.read(0, got, 1));
  CHECK(allBytes(got, sizeof(got), 0xFF));

  // Writing a neighbour in the same block must not resurrect the old bytes:
  // the read-modify-write base has to come from the medium, not from a cache
  // copy that rawWrite already invalidated.
  uint8_t patch[storage::kSectorSize];
  fill(patch, sizeof(patch), 0x77);
  CHECK(backend.write(1, patch, 1));
  CHECK(backend.sync());

  CHECK(backend.read(0, got, 1));
  CHECK(allBytes(got, sizeof(got), 0xFF));
  CHECK(backend.read(1, got, 1));
  CHECK(std::memcmp(got, patch, sizeof(patch)) == 0);
}

void testEraseAll()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  std::vector<uint8_t> want(64 * storage::kSectorSize);
  fill(want.data(), want.size(), 0x70);
  CHECK(backend.write(0, want.data(), 64));
  CHECK(backend.sync());

  CHECK(backend.eraseAll());
  CHECK(flash.regionIsErased(0, kPartitionBytes));

  uint8_t got[storage::kSectorSize];
  CHECK(backend.read(0, got, 1));
  CHECK(allBytes(got, sizeof(got), 0xFF));
  CHECK(!backend.hasPendingWrite());
}

void testWriteFailureIsReported()
{
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);

  uint8_t want[storage::kSectorSize];
  fill(want, sizeof(want), 0x88);

  flash.failWritesAfter(0);
  CHECK(!backend.write(0, want, 1) || !backend.sync());
  flash.clearFaults();

  // The backend must still work after the medium recovers.
  CHECK(backend.write(0, want, 1));
  CHECK(backend.sync());
  uint8_t got[storage::kSectorSize] = {};
  CHECK(backend.read(0, got, 1));
  CHECK(std::memcmp(got, want, sizeof(want)) == 0);
}

void testRejectsBadGeometry()
{
  // Both shapes the constructor has to refuse: an erase block the 4 KB cache
  // cannot serve, and a partition that is not a whole number of blocks (so
  // eraseAll() would be left with a partial tail block it can never erase).
  struct GeometryRegion final : storage::FlashRegion {
    GeometryRegion(uint32_t size, uint32_t block)
        : size_bytes(size), block_bytes(block)
    {
    }

    uint32_t sizeBytes() const override { return size_bytes; }
    bool read(uint32_t, void*, uint32_t) override { return true; }
    bool write(uint32_t, const void*, uint32_t) override { return true; }
    bool erase(uint32_t) override { return true; }
    uint32_t eraseBlockBytes() const override { return block_bytes; }

    uint32_t size_bytes;
    uint32_t block_bytes;
  };

  const struct {
    uint32_t size_bytes;
    uint32_t block_bytes;
    const char* what;
  } cases[] = {
      {64 * 1024, 8192, "erase block too large for the cache"},
      {64 * 1024, 2048, "erase block too small for the cache"},
      {64 * 1024 + 512, 4096, "partition ends in a partial block"},
      {0, 4096, "empty partition"},
  };

  for (const auto& c : cases) {
    // Name the failing shape in the CHECK output.
    test_name = c.what;
    GeometryRegion region(c.size_bytes, c.block_bytes);
    storage::InternalBackend backend(&region);
    CHECK(!backend.valid());
    CHECK(backend.sectorCount() == 0);
    uint8_t buf[storage::kSectorSize] = {};
    CHECK(!backend.read(0, buf, 1));
    CHECK(!backend.write(0, buf, 1));
    CHECK(!backend.eraseAll());
  }
  test_name = "testRejectsBadGeometry";
}

void testWorksAsVolumeHeaderBackend()
{
  // End to end: FakeFlashRegion -> InternalBackend -> VolumeHeaderStore.
  // This is the first time the header store runs against a medium that
  // enforces erase-before-write.
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);
  uint8_t master_key[storage::kMasterKeyBytes];
  fill(master_key, sizeof(master_key), 0x01);
  storage::host::OpenSslKeyWrapper wrapper(master_key);
  storage::VolumeHeaderStore store(&backend, &wrapper);

  storage::HeaderSecrets secrets;
  fill(secrets.volume_key, sizeof(secrets.volume_key), 0x31);
  fill(secrets.volume_id, sizeof(secrets.volume_id), 0x61);
  fill(secrets.hkdf_salt, sizeof(secrets.hkdf_salt), 0x71);

  CHECK(store.volumeSectors() ==
        storage::VolumeSectors(backend.sectorCount()));
  storage::VolumeHeader header;
  CHECK(store.load(&header) == storage::HeaderLoad::kNoVolume);

  const storage::VolumeGeometry geometry{
      storage::VolumeSectors(backend.sectorCount()), 0};
  CHECK(store.store(secrets, geometry, 0, &header));
  CHECK(header.seq == 2);

  // Rewriting the header erases the same block twice: the dirty-bit style
  // updates in the plan go through this path.
  CHECK(store.store(secrets, geometry, storage::kHeaderFlagDirty));
  CHECK(store.load(&header) == storage::HeaderLoad::kOk);
  CHECK(header.seq == 4);
  CHECK(header.hasFlag(storage::kHeaderFlagDirty));

  // The volume data area was never touched by header writes.
  CHECK(flash.regionIsErased(0, storage::VolumeSectors(backend.sectorCount()) *
                                    storage::kSectorSize));

  // No plaintext key on the medium.
  CHECK(!flash.contains(secrets.volume_key, sizeof(secrets.volume_key)));
  CHECK(flash.contains("TBSTOR01", 8));
}

void testLayeredWithSecureBlockDevice()
{
  // FakeFlashRegion -> InternalBackend -> SecureBlockDevice: the full
  // ciphertext stack, including the 4 KB read-modify-write behind every
  // 512-byte encrypted sector.
  storage::test::FakeFlashRegion flash(kPartitionBytes);
  storage::InternalBackend backend(&flash);
  storage::host::OpenSslXtsCipher cipher;
  storage::SecureBlockDevice sbd;

  uint8_t volume_id[storage::kVolumeIdBytes];
  uint8_t volume_key[storage::kXtsKeyBytes];
  fill(volume_id, sizeof(volume_id), 0x91);
  fill(volume_key, sizeof(volume_key), 0xA1);

  CHECK(sbd.begin(&backend, &cipher, volume_id, volume_key));
  CHECK(flash.regionIsErased(0, kPartitionBytes));

  std::vector<uint8_t> plain(9 * storage::kSectorSize);
  fill(plain.data(), plain.size(), 0x55);
  CHECK(sbd.write(10, plain.data(), 9));
  CHECK(sbd.sync());

  // Single-sector rewrites inside an already-written 4 KB block are what FatFS
  // does on every FAT update. They must not corrupt the neighbours.
  uint8_t patch[storage::kSectorSize];
  fill(patch, sizeof(patch), 0xEE);
  CHECK(sbd.write(12, patch, 1));
  CHECK(sbd.sync());
  std::memcpy(plain.data() + 2 * storage::kSectorSize, patch, sizeof(patch));

  std::vector<uint8_t> got(plain.size(), 0);
  CHECK(sbd.read(10, got.data(), 9));
  CHECK(std::memcmp(got.data(), plain.data(), plain.size()) == 0);

  // No plaintext on the medium.
  CHECK(!flash.contains(patch, sizeof(patch)));
}

}  // namespace

int main()
{
  RUN(testGeometry);
  RUN(testSingleSectorRoundTrip);
  RUN(testReadSeesPendingWrite);
  RUN(testReadAfterSyncComesFromTheMedium);
  RUN(testBlockBoundaryFlushes);
  RUN(testRewriteSameSectorErasesAgain);
  RUN(testMultiSectorAcrossBlocks);
  RUN(testFullBlockWriteSkipsTheLoad);
  RUN(testOutOfRange);
  RUN(testRawReadFlushesPendingWrite);
  RUN(testRawWritePreservesNeighboursInBlock);
  RUN(testRawWriteSpansBlocks);
  RUN(testZeroLengthRawCallsAreNoOps);
  RUN(testFailedRawWriteDoesNotLeaveStaleCache);
  RUN(testEraseAll);
  RUN(testWriteFailureIsReported);
  RUN(testRejectsBadGeometry);
  RUN(testWorksAsVolumeHeaderBackend);
  RUN(testLayeredWithSecureBlockDevice);

  if (failures != 0) {
    std::fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("internal backend tests: PASS\n");
  return 0;
}

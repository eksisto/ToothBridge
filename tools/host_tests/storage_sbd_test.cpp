// Host tests for SecureBlockDevice: sector tweaks, per-sector data units,
// range checks and the ciphertext-only property of the medium.

#include <cstdio>
#include <cstring>
#include <vector>

#include "storage/CryptoVectors.h"
#include "storage/SecureBlockDevice.h"
#include "storage/VolumeHeader.h"
#include "storage_crypto_openssl.h"
#include "storage_fake_device.h"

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

constexpr char kMarker[] = "TOOTHPASTE-PLAINTEXT-MARKER-0123456789";

void fillMarker(uint8_t* buf, size_t len)
{
  for (size_t i = 0; i < len; i++) {
    buf[i] = static_cast<uint8_t>(kMarker[i % (sizeof(kMarker) - 1)]);
  }
}

void testTweakLayout()
{
  // tweak = volume_id[0..8) || le64(lba), per IEEE 1619 / NIST SP 800-38E.
  uint8_t tweak[storage::kXtsTweakBytes];
  storage::SecureBlockDevice::TweakFor(storage::vectors::kVolumeId, 0, tweak);
  CHECK(std::memcmp(tweak, storage::vectors::kVolumeId, 8) == 0);
  CHECK(std::memcmp(tweak, storage::vectors::kXtsTweak,
                    storage::kXtsTweakBytes) == 0);

  // The LBA half is little-endian and full width. A 32-bit parameter would
  // silently wrap past 2^32 sectors and start reusing tweaks, so the value is
  // passed as 64 bits and must land in bytes 8..16 unchanged.
  storage::SecureBlockDevice::TweakFor(storage::vectors::kVolumeId,
                                       0x0102030405060708ull, tweak);
  CHECK(tweak[8] == 0x08 && tweak[9] == 0x07 && tweak[10] == 0x06 &&
        tweak[11] == 0x05);
  CHECK(tweak[12] == 0x04 && tweak[13] == 0x03 && tweak[14] == 0x02 &&
        tweak[15] == 0x01);

  // Distinct LBAs must produce distinct tweaks. Pairs are enough: one collision
  // would mean two sectors share an XTS data unit.
  uint8_t high[storage::kXtsTweakBytes];
  storage::SecureBlockDevice::TweakFor(storage::vectors::kVolumeId,
                                       0x100000000ull, high);
  CHECK(std::memcmp(tweak, high, storage::kXtsTweakBytes) != 0);
}

void testGeometryAndBounds()
{
  storage::test::FakeBlockDevice dev(128);
  storage::host::OpenSslXtsCipher cipher;
  storage::SecureBlockDevice sbd;

  CHECK(!sbd.ready());
  CHECK(sbd.begin(&dev, &cipher, storage::vectors::kVolumeId,
                  storage::vectors::kVolumeKey));
  CHECK(sbd.ready());
  CHECK(sbd.volumeSectors() == storage::VolumeSectors(128));

  std::vector<uint8_t> buf(4 * storage::kSectorSize, 0x5A);
  CHECK(sbd.read(0, buf.data(), 0));       // zero-length calls are no-ops
  CHECK(sbd.write(0, buf.data(), 0));
  CHECK(sbd.write(111, buf.data(), 1));    // last volume sector
  CHECK(!sbd.write(112, buf.data(), 1));   // first header sector
  CHECK(!sbd.write(111, buf.data(), 2));   // runs past the volume
  CHECK(!sbd.read(112, buf.data(), 1));
  CHECK(!sbd.read(0xFFFFFFFFu, buf.data(), 2));
  CHECK(sbd.read(110, buf.data(), 2));
}

void testMatchesReferenceVector()
{
  storage::test::FakeBlockDevice dev(128);
  storage::host::OpenSslXtsCipher cipher;
  storage::SecureBlockDevice sbd;
  CHECK(sbd.begin(&dev, &cipher, storage::vectors::kVolumeId,
                  storage::vectors::kVolumeKey));

  // The vector covers volume LBA 0, so the tweak is
  // volume_id[0..8) || le64(0) - exactly what the plan specifies.
  CHECK(sbd.write(0, storage::vectors::kXtsPlaintext, 1));

  uint8_t raw[storage::kSectorSize];
  CHECK(dev.read(0, raw, 1));
  CHECK(std::memcmp(raw, storage::vectors::kXtsCiphertext,
                    storage::kSectorSize) == 0);

  uint8_t back[storage::kSectorSize];
  CHECK(sbd.read(0, back, 1));
  CHECK(std::memcmp(back, storage::vectors::kXtsPlaintext,
                    storage::kSectorSize) == 0);
}

void testRoundTripHidesPlaintext()
{
  storage::test::FakeBlockDevice dev(128);
  storage::host::OpenSslXtsCipher cipher;
  storage::SecureBlockDevice sbd;
  CHECK(sbd.begin(&dev, &cipher, storage::vectors::kVolumeId,
                  storage::vectors::kVolumeKey));

  std::vector<uint8_t> plain(3 * storage::kSectorSize);
  fillMarker(plain.data(), plain.size());

  CHECK(sbd.write(5, plain.data(), 3));
  CHECK(!dev.contains(kMarker, sizeof(kMarker) - 1));

  std::vector<uint8_t> read_back(plain.size(), 0);
  CHECK(sbd.read(5, read_back.data(), 3));
  CHECK(std::memcmp(read_back.data(), plain.data(), plain.size()) == 0);

  // The ciphertext must also differ from the plaintext sector by sector.
  uint8_t raw[storage::kSectorSize];
  CHECK(dev.read(5, raw, 1));
  CHECK(std::memcmp(raw, plain.data(), storage::kSectorSize) != 0);
}

void testLbaIncludedInTweak()
{
  storage::test::FakeBlockDevice dev(128);
  storage::host::OpenSslXtsCipher cipher;
  storage::SecureBlockDevice sbd;
  CHECK(sbd.begin(&dev, &cipher, storage::vectors::kVolumeId,
                  storage::vectors::kVolumeKey));

  std::vector<uint8_t> plain(storage::kSectorSize);
  fillMarker(plain.data(), plain.size());

  CHECK(sbd.write(1, plain.data(), 1));
  CHECK(sbd.write(2, plain.data(), 1));

  uint8_t raw1[storage::kSectorSize];
  uint8_t raw2[storage::kSectorSize];
  CHECK(dev.read(1, raw1, 1));
  CHECK(dev.read(2, raw2, 1));
  CHECK(std::memcmp(raw1, raw2, storage::kSectorSize) != 0);

  std::vector<uint8_t> got(storage::kSectorSize);
  CHECK(sbd.read(1, got.data(), 1));
  CHECK(std::memcmp(got.data(), plain.data(), plain.size()) == 0);
  CHECK(sbd.read(2, got.data(), 1));
  CHECK(std::memcmp(got.data(), plain.data(), plain.size()) == 0);
}

void testSwappedSectorDoesNotDecrypt()
{
  storage::test::FakeBlockDevice dev(128);
  storage::host::OpenSslXtsCipher cipher;
  storage::SecureBlockDevice sbd;
  CHECK(sbd.begin(&dev, &cipher, storage::vectors::kVolumeId,
                  storage::vectors::kVolumeKey));

  std::vector<uint8_t> plain(storage::kSectorSize);
  fillMarker(plain.data(), plain.size());
  CHECK(sbd.write(1, plain.data(), 1));

  // Move the ciphertext of LBA 1 to LBA 2. XTS is not an authenticator, but
  // the tweak must make the result different plaintext.
  uint8_t raw[storage::kSectorSize];
  CHECK(dev.read(1, raw, 1));
  CHECK(dev.write(2, raw, 1));

  std::vector<uint8_t> got(storage::kSectorSize, 0);
  CHECK(sbd.read(2, got.data(), 1));
  CHECK(std::memcmp(got.data(), plain.data(), plain.size()) != 0);
}

void testChunkBoundaries()
{
  storage::test::FakeBlockDevice dev(128);
  storage::host::OpenSslXtsCipher cipher;
  storage::SecureBlockDevice sbd;
  CHECK(sbd.begin(&dev, &cipher, storage::vectors::kVolumeId,
                  storage::vectors::kVolumeKey));

  // 21 sectors crosses the 8-sector bounce buffer twice.
  const uint32_t sectors = 21;
  std::vector<uint8_t> plain(sectors * storage::kSectorSize);
  for (size_t i = 0; i < plain.size(); i++) {
    plain[i] = static_cast<uint8_t>((i * 7 + 3) & 0xFF);
  }
  CHECK(sbd.write(4, plain.data(), sectors));

  std::vector<uint8_t> got(plain.size(), 0);
  CHECK(sbd.read(4, got.data(), sectors));
  CHECK(std::memcmp(got.data(), plain.data(), plain.size()) == 0);
}

void testVolumeIdBoundToVolume()
{
  storage::test::FakeBlockDevice dev(128);
  storage::host::OpenSslXtsCipher cipher_a;
  storage::host::OpenSslXtsCipher cipher_b;
  storage::SecureBlockDevice writer;
  storage::SecureBlockDevice reader;
  CHECK(writer.begin(&dev, &cipher_a, storage::vectors::kVolumeId,
                     storage::vectors::kVolumeKey));

  uint8_t other_id[storage::kVolumeIdBytes];
  std::memcpy(other_id, storage::vectors::kVolumeId, sizeof(other_id));
  other_id[0] ^= 0xFF;
  CHECK(reader.begin(&dev, &cipher_b, other_id, storage::vectors::kVolumeKey));

  std::vector<uint8_t> plain(storage::kSectorSize);
  fillMarker(plain.data(), plain.size());
  CHECK(writer.write(0, plain.data(), 1));

  // Same key, different volume ID: the tweak differs, so the volume cannot be
  // copied onto another volume of the same device.
  std::vector<uint8_t> got(storage::kSectorSize, 0);
  CHECK(reader.read(0, got.data(), 1));
  CHECK(std::memcmp(got.data(), plain.data(), plain.size()) != 0);
}

void testHeaderAreaUntouched()
{
  storage::test::FakeBlockDevice dev(128);
  storage::host::OpenSslXtsCipher cipher;
  storage::SecureBlockDevice sbd;
  CHECK(sbd.begin(&dev, &cipher, storage::vectors::kVolumeId,
                  storage::vectors::kVolumeKey));

  std::vector<uint8_t> plain(sbd.volumeSectors() * storage::kSectorSize, 0xA7);
  CHECK(sbd.write(0, plain.data(), sbd.volumeSectors()));

  CHECK(dev.rangeIsZero(storage::VolumeSectors(128), storage::kHeaderSectors));
}

void testRejectsInvalidSetup()
{
  storage::test::FakeBlockDevice dev(128);
  storage::host::OpenSslXtsCipher cipher;
  storage::SecureBlockDevice sbd;

  CHECK(!sbd.begin(nullptr, &cipher, storage::vectors::kVolumeId,
                   storage::vectors::kVolumeKey));
  CHECK(!sbd.begin(&dev, nullptr, storage::vectors::kVolumeId,
                   storage::vectors::kVolumeKey));

  storage::test::FakeBlockDevice exact(static_cast<uint32_t>(storage::kHeaderSectors));
  CHECK(!sbd.begin(&exact, &cipher, storage::vectors::kVolumeId,
                   storage::vectors::kVolumeKey));

  storage::test::FakeBlockDevice too_small(4);
  CHECK(!sbd.begin(&too_small, &cipher, storage::vectors::kVolumeId,
                   storage::vectors::kVolumeKey));
  CHECK(!sbd.ready());
}

// A second view of the same medium, used by the transfer staging area, must
// address its region by physical LBA. Regression: the implementation encrypted
// with first_sector + lba but read and wrote at lba, so the staging bytes
// landed at the start of the volume and replaced its boot sector.
void testRegionViewAddressesTheMedium()
{
  storage::test::FakeBlockDevice dev(128);
  storage::host::OpenSslXtsCipher cipher;
  storage::SecureBlockDevice sbd;

  CHECK(sbd.begin(&dev, &cipher, storage::vectors::kVolumeId,
                  storage::vectors::kVolumeKey, /*first_sector=*/64,
                  /*sector_count=*/32));
  CHECK(sbd.ready());
  CHECK(sbd.firstSector() == 64);
  CHECK(sbd.volumeSectors() == 32);

  uint8_t plain[storage::kSectorSize];
  fillMarker(plain, sizeof(plain));
  CHECK(sbd.write(1, plain, 1));

  // The ciphertext belongs at physical 65. Sector 1 of the medium is what the
  // volume view uses for its own second sector and must stay untouched.
  CHECK(std::memcmp(dev.bytes() + 65u * storage::kSectorSize, plain,
                    sizeof(plain)) != 0);
  CHECK(dev.rangeIsZero(1, 1));
  CHECK(!dev.contains(kMarker, sizeof(kMarker) - 1));

  uint8_t out[storage::kSectorSize] = {};
  CHECK(sbd.read(1, out, 1));
  CHECK(std::memcmp(out, plain, sizeof(plain)) == 0);

  // The region is 32 sectors; one past the end is out of range, not the
  // medium's sector 32.
  CHECK(!sbd.read(32, out, 1));
  CHECK(!sbd.write(31, plain, 2));

  // The same ciphertext read through a volume view is not the same plaintext:
  // the tweak includes the physical LBA, so a sector cannot be moved between
  // the volume and the staging region.
  storage::SecureBlockDevice volume;
  CHECK(volume.begin(&dev, &cipher, storage::vectors::kVolumeId,
                     storage::vectors::kVolumeKey, 0, 64));
  uint8_t moved[storage::kSectorSize] = {};
  CHECK(volume.read(65 - 64, moved, 1));
  CHECK(std::memcmp(moved, plain, sizeof(plain)) != 0);
}

void testEndDetaches()
{
  storage::test::FakeBlockDevice dev(128);
  storage::host::OpenSslXtsCipher cipher;
  storage::SecureBlockDevice sbd;
  CHECK(sbd.begin(&dev, &cipher, storage::vectors::kVolumeId,
                  storage::vectors::kVolumeKey));

  uint8_t buf[storage::kSectorSize] = {};
  sbd.end();
  CHECK(!sbd.ready());
  CHECK(!sbd.read(0, buf, 1));
  CHECK(!sbd.write(0, buf, 1));
  sbd.end();  // idempotent

  // The cipher dropped its key, so reusing it without begin() must fail.
  CHECK(!cipher.crypt(storage::XtsCipher::Direction::kEncrypt,
                      storage::vectors::kXtsTweak, buf));

  CHECK(sbd.begin(&dev, &cipher, storage::vectors::kVolumeId,
                  storage::vectors::kVolumeKey));
  CHECK(sbd.read(0, buf, 1));
}

}  // namespace

int main()
{
  RUN(testTweakLayout);
  RUN(testGeometryAndBounds);
  RUN(testMatchesReferenceVector);
  RUN(testRoundTripHidesPlaintext);
  RUN(testLbaIncludedInTweak);
  RUN(testSwappedSectorDoesNotDecrypt);
  RUN(testChunkBoundaries);
  RUN(testVolumeIdBoundToVolume);
  RUN(testHeaderAreaUntouched);
  RUN(testRejectsInvalidSetup);
  RUN(testRegionViewAddressesTheMedium);
  RUN(testEndDetaches);

  if (failures != 0) {
    std::fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("secure block device tests: PASS\n");
  return 0;
}

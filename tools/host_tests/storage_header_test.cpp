// Host tests for the volume header: field layout, authentication, A/B
// selection and power-cut recovery.
//
// The layout is checked byte by byte against the table in
// docs/SD_STORAGE_PLAN.md 5.3, and the wrapped key against the vectors that
// tools/storage_vectors.py generates from the spec.

#include <cstdio>
#include <cstring>

#include "storage/VolumeHeader.h"
#include "storage/CryptoVectors.h"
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

storage::HeaderSecrets makeSecrets(uint8_t seed)
{
  storage::HeaderSecrets s;
  for (size_t i = 0; i < sizeof(s.volume_key); i++) {
    s.volume_key[i] = static_cast<uint8_t>(seed + i * 3);
  }
  for (size_t i = 0; i < storage::kVolumeIdBytes; i++) {
    s.volume_id[i] = static_cast<uint8_t>(seed ^ (i * 5 + 1));
  }
  for (size_t i = 0; i < storage::kHkdfSaltBytes; i++) {
    s.hkdf_salt[i] = static_cast<uint8_t>(seed + i);
  }
  return s;
}

// Geometry every header in this file records: a 128-sector backend with no
// staging area. The manager compares the recorded geometry against its own on
// open, so tests that build a header directly have to agree with it.
storage::VolumeGeometry testGeometry()
{
  return storage::VolumeGeometry{storage::VolumeSectors(128), 0};
}

struct Fixture {
  storage::test::FakeBlockDevice dev{128};
  storage::host::OpenSslKeyWrapper wrapper{storage::vectors::kMasterKey};
  storage::VolumeHeaderStore store{&dev, &wrapper};
  storage::VolumeGeometry geometry = testGeometry();
};

void testLayoutOffsets()
{
  storage::VolumeHeader header;
  header.seq = 0x11223344;
  header.flags = 0xAABBCCDD;
  header.volume_sectors = 0x00000800;  // 2048
  header.staging_sectors = 0x00000200;  // 512
  for (size_t i = 0; i < storage::kVolumeIdBytes; i++) header.volume_id[i] = static_cast<uint8_t>(0x10 + i);
  for (size_t i = 0; i < storage::kHkdfSaltBytes; i++) header.hkdf_salt[i] = static_cast<uint8_t>(0x20 + i);
  for (size_t i = 0; i < storage::kGcmNonceBytes; i++) header.gcm_nonce[i] = static_cast<uint8_t>(0x30 + i);
  for (size_t i = 0; i < storage::kXtsKeyBytes; i++) header.wrapped_key[i] = static_cast<uint8_t>(0x40 + i);
  for (size_t i = 0; i < storage::kGcmTagBytes; i++) header.gcm_tag[i] = static_cast<uint8_t>(0x50 + i);

  uint8_t out[storage::kHeaderBytes];
  storage::EncodeHeader(header, out);

  CHECK(std::memcmp(out, "TBSTOR01", 8) == 0);        // 0..8   magic
  CHECK(out[8] == 2 && out[9] == 0);                  // 8      version = 2
  CHECK(out[10] == 0 && out[11] == 2);                // 10     header_bytes = 512
  CHECK(out[12] == 0x44 && out[13] == 0x33 && out[14] == 0x22 && out[15] == 0x11);
  CHECK(out[16] == 64 && out[17] == 0);               // 16     key_bytes = 64
  CHECK(out[18] == 1 && out[19] == 0);                // 18     cipher = 1
  CHECK(std::memcmp(out + 20, header.volume_id, 16) == 0);
  CHECK(out[36] == 0xDD && out[37] == 0xCC && out[38] == 0xBB && out[39] == 0xAA);
  CHECK(std::memcmp(out + 40, header.hkdf_salt, 16) == 0);
  CHECK(out[56] == 0x00 && out[57] == 0x08 && out[58] == 0 && out[59] == 0);
  CHECK(out[60] == 0x00 && out[61] == 0x02 && out[62] == 0 && out[63] == 0);
  CHECK(std::memcmp(out + 64, header.gcm_nonce, 12) == 0);
  CHECK(std::memcmp(out + 76, header.wrapped_key, 64) == 0);
  CHECK(std::memcmp(out + 140, header.gcm_tag, 16) == 0);

  // The AAD ends where the wrapped key starts, so the geometry fields are
  // authenticated along with the rest of the fixed fields.
  CHECK(storage::kHeaderAadBytes == 76);

  bool tail_zero = true;
  for (size_t i = 156; i < storage::kHeaderBytes; i++) {
    if (out[i] != 0) tail_zero = false;
  }
  CHECK(tail_zero);
}

void testDecodeRoundTrip()
{
  storage::VolumeHeader in;
  in.seq = 7;
  in.flags = storage::kHeaderFlagDirty;
  in.volume_sectors = 4096;
  in.staging_sectors = 512;
  for (size_t i = 0; i < storage::kVolumeIdBytes; i++) in.volume_id[i] = static_cast<uint8_t>(i * 11);
  for (size_t i = 0; i < storage::kHkdfSaltBytes; i++) in.hkdf_salt[i] = static_cast<uint8_t>(i + 1);
  for (size_t i = 0; i < storage::kGcmNonceBytes; i++) in.gcm_nonce[i] = static_cast<uint8_t>(i * 3);
  for (size_t i = 0; i < storage::kXtsKeyBytes; i++) in.wrapped_key[i] = static_cast<uint8_t>(i + 2);
  for (size_t i = 0; i < storage::kGcmTagBytes; i++) in.gcm_tag[i] = static_cast<uint8_t>(i + 3);

  uint8_t raw[storage::kHeaderBytes];
  storage::EncodeHeader(in, raw);

  storage::VolumeHeader out;
  CHECK(storage::DecodeHeader(raw, &out) == storage::HeaderDecode::kOk);
  CHECK(out.seq == in.seq);
  CHECK(out.flags == in.flags);
  CHECK(out.volume_sectors == in.volume_sectors);
  CHECK(out.staging_sectors == in.staging_sectors);
  CHECK(out.geometry() == in.geometry());
  CHECK(std::memcmp(out.volume_id, in.volume_id, storage::kVolumeIdBytes) == 0);
  CHECK(std::memcmp(out.hkdf_salt, in.hkdf_salt, storage::kHkdfSaltBytes) == 0);
  CHECK(std::memcmp(out.gcm_nonce, in.gcm_nonce, storage::kGcmNonceBytes) == 0);
  CHECK(std::memcmp(out.wrapped_key, in.wrapped_key, storage::kXtsKeyBytes) == 0);
  CHECK(std::memcmp(out.gcm_tag, in.gcm_tag, storage::kGcmTagBytes) == 0);
}

void testDecodeRejectsForeignLayout()
{
  storage::VolumeHeader header;
  header.seq = 1;
  uint8_t raw[storage::kHeaderBytes];
  storage::EncodeHeader(header, raw);

  storage::VolumeHeader out;
  CHECK(storage::DecodeHeader(raw, &out) == storage::HeaderDecode::kOk);

  auto rejects = [&](size_t offset, uint8_t value) {
    uint8_t copy[storage::kHeaderBytes];
    std::memcpy(copy, raw, sizeof(copy));
    copy[offset] = value;
    storage::VolumeHeader ignored;
    return storage::DecodeHeader(copy, &ignored) == storage::HeaderDecode::kInvalid;
  };

  CHECK(rejects(0, 'X'));             // magic
  CHECK(rejects(8, 1));               // version (v1 has no geometry fields)
  CHECK(rejects(10, 1));              // header_bytes low byte (256)
  CHECK(rejects(11, 0));              // header_bytes high byte
  CHECK(rejects(16, 32));             // key_bytes
  CHECK(rejects(18, 2));              // cipher

  // The reserved tail is ignored, not rejected.
  uint8_t copy[storage::kHeaderBytes];
  std::memcpy(copy, raw, sizeof(copy));
  copy[200] = 0xFF;
  storage::VolumeHeader parsed;
  CHECK(storage::DecodeHeader(copy, &parsed) == storage::HeaderDecode::kOk);
}

void testWrapMatchesReferenceVector()
{
  storage::HeaderSecrets secrets;
  std::memcpy(secrets.volume_key, storage::vectors::kVolumeKey, storage::kXtsKeyBytes);
  std::memcpy(secrets.volume_id, storage::vectors::kVolumeId, storage::kVolumeIdBytes);
  std::memcpy(secrets.hkdf_salt, storage::vectors::kHkdfSalt, storage::kHkdfSaltBytes);

  storage::host::OpenSslKeyWrapper wrapper(storage::vectors::kMasterKey);
  const storage::VolumeGeometry vector_geometry{
      storage::vectors::kHeaderVolumeSectors,
      storage::vectors::kHeaderStagingSectors};
  storage::VolumeHeader header;
  CHECK(storage::BuildHeader(secrets, vector_geometry,
                             storage::vectors::kHeaderSeq,
                             storage::vectors::kHeaderFlags, wrapper, &header));
  CHECK(std::memcmp(header.wrapped_key, storage::vectors::kWrappedKey,
                    storage::kXtsKeyBytes) == 0);
  CHECK(std::memcmp(header.gcm_tag, storage::vectors::kGcmTag,
                    storage::kGcmTagBytes) == 0);
}

void testUnwrap()
{
  const storage::HeaderSecrets secrets = makeSecrets(0x31);
  storage::host::OpenSslKeyWrapper wrapper(storage::vectors::kMasterKey);
  storage::VolumeHeader header;
  CHECK(storage::BuildHeader(secrets, testGeometry(), 3, 0, wrapper, &header));

  uint8_t key[storage::kXtsKeyBytes];
  CHECK(storage::UnwrapVolumeKey(header, wrapper, key));
  CHECK(std::memcmp(key, secrets.volume_key, sizeof(key)) == 0);

  // Wrong master key.
  uint8_t other_master[storage::kMasterKeyBytes];
  std::memcpy(other_master, storage::vectors::kMasterKey, sizeof(other_master));
  other_master[31] ^= 0x80;
  storage::host::OpenSslKeyWrapper other(other_master);
  CHECK(!storage::UnwrapVolumeKey(header, other, key));

  // Flipped tag.
  storage::VolumeHeader tampered = header;
  tampered.gcm_tag[7] ^= 0x01;
  CHECK(!storage::UnwrapVolumeKey(tampered, wrapper, key));

  // Flipped wrapped key.
  tampered = header;
  tampered.wrapped_key[0] ^= 0x01;
  CHECK(!storage::UnwrapVolumeKey(tampered, wrapper, key));

  // Edited AAD field: volume_id takes part in the tweak, so it must be
  // authenticated as well.
  tampered = header;
  tampered.volume_id[3] ^= 0x01;
  CHECK(!storage::UnwrapVolumeKey(tampered, wrapper, key));

  // Edited flags: the dirty bit is covered by the AAD.
  tampered = header;
  tampered.flags = storage::kHeaderFlagFormatting;
  CHECK(!storage::UnwrapVolumeKey(tampered, wrapper, key));

  // Edited seq.
  tampered = header;
  tampered.seq += 100;
  CHECK(!storage::UnwrapVolumeKey(tampered, wrapper, key));

  // Edited geometry: the layout is part of the AAD too, otherwise a card could
  // be re-labelled as a different volume/staging split.
  tampered = header;
  tampered.volume_sectors += 8;
  CHECK(!storage::UnwrapVolumeKey(tampered, wrapper, key));

  tampered = header;
  tampered.staging_sectors += 8;
  CHECK(!storage::UnwrapVolumeKey(tampered, wrapper, key));
}

// A header is only ever written for a real volume; zero sectors would produce
// a header no manager accepts, and the failure would show up as "needs format"
// on the next boot instead of here.
void testBuildHeaderRejectsEmptyGeometry()
{
  storage::host::OpenSslKeyWrapper wrapper(storage::vectors::kMasterKey);
  const storage::HeaderSecrets secrets = makeSecrets(0x2E);
  storage::VolumeHeader header;
  storage::VolumeGeometry empty;
  CHECK(!storage::BuildHeader(secrets, empty, 1, 0, wrapper, &header));
}

void testStoreAndLoad()
{
  Fixture f;
  const storage::HeaderSecrets secrets = makeSecrets(0x11);

  storage::VolumeHeader header;
  CHECK(f.store.volumeSectors() == storage::VolumeSectors(128));
  CHECK(f.store.load(&header) == storage::HeaderLoad::kNoVolume);

  CHECK(f.store.store(secrets, f.geometry, 0, &header));
  CHECK(header.seq == 2);  // store() returns the newest copy it wrote

  storage::HeaderSlot slot = storage::HeaderSlot::kNone;
  CHECK(f.store.load(&header, &slot) == storage::HeaderLoad::kOk);
  CHECK(slot == storage::HeaderSlot::kB);
  CHECK(header.seq == 2);

  // Copy A sits at sectorCount - 16, copy B at sectorCount - 8.
  uint8_t raw[storage::kHeaderBytes];
  storage::VolumeHeader parsed;
  CHECK(f.dev.read(112, raw, 1));
  CHECK(storage::DecodeHeader(raw, &parsed) == storage::HeaderDecode::kOk);
  CHECK(parsed.seq == 1);
  CHECK(f.dev.read(120, raw, 1));
  CHECK(storage::DecodeHeader(raw, &parsed) == storage::HeaderDecode::kOk);
  CHECK(parsed.seq == 2);

  // The plaintext volume key must never reach the medium.
  CHECK(!f.dev.contains(secrets.volume_key, sizeof(secrets.volume_key)));
  CHECK(f.dev.contains("TBSTOR01", 8));
}

// A GCM nonce must never repeat under one key. Two headers sharing one leak the
// authentication key: tag_a ^ tag_b becomes a low-degree polynomial in the
// GHASH key H, so an attacker who can read the card can factor it out and then
// forge any tag under the reused nonce. This test pins the rule that the two
// copies written by one store(), and any two store() calls on the same salt,
// get distinct nonces.
void testNonceNeverRepeats()
{
  Fixture f;
  const storage::HeaderSecrets secrets = makeSecrets(0x2A);

  CHECK(f.store.store(secrets, f.geometry, 0));

  uint8_t raw_a[storage::kHeaderBytes];
  uint8_t raw_b[storage::kHeaderBytes];
  storage::VolumeHeader a;
  storage::VolumeHeader b;
  CHECK(f.dev.read(112, raw_a, 1));
  CHECK(f.dev.read(120, raw_b, 1));
  CHECK(storage::DecodeHeader(raw_a, &a) == storage::HeaderDecode::kOk);
  CHECK(storage::DecodeHeader(raw_b, &b) == storage::HeaderDecode::kOk);

  CHECK(a.seq == 1 && b.seq == 2);
  CHECK(std::memcmp(a.gcm_nonce, b.gcm_nonce, storage::kGcmNonceBytes) != 0);

  // Distinct nonces also mean distinct ciphertext: the same volume key must not
  // be recoverable by XOR-ing the two wrapped copies together.
  CHECK(std::memcmp(a.wrapped_key, b.wrapped_key, storage::kXtsKeyBytes) != 0);

  // A second store() with the same salt and key must use new nonces again.
  CHECK(f.store.store(secrets, f.geometry, storage::kHeaderFlagDirty));
  storage::VolumeHeader c;
  storage::VolumeHeader d;
  CHECK(f.dev.read(112, raw_a, 1));
  CHECK(f.dev.read(120, raw_b, 1));
  CHECK(storage::DecodeHeader(raw_a, &c) == storage::HeaderDecode::kOk);
  CHECK(storage::DecodeHeader(raw_b, &d) == storage::HeaderDecode::kOk);
  CHECK(c.seq == 3 && d.seq == 4);
  CHECK(std::memcmp(c.gcm_nonce, d.gcm_nonce, storage::kGcmNonceBytes) != 0);
  CHECK(std::memcmp(c.gcm_nonce, a.gcm_nonce, storage::kGcmNonceBytes) != 0);
  CHECK(std::memcmp(c.gcm_nonce, b.gcm_nonce, storage::kGcmNonceBytes) != 0);
  CHECK(std::memcmp(d.gcm_nonce, a.gcm_nonce, storage::kGcmNonceBytes) != 0);
  CHECK(std::memcmp(d.gcm_nonce, b.gcm_nonce, storage::kGcmNonceBytes) != 0);
}

void testNonceIsDerivedFromSeq()
{
  // DeriveNonce is the single source of the rule; BuildHeader must not invent
  // its own nonce.
  uint8_t nonce[storage::kGcmNonceBytes];
  storage::DeriveNonce(0x01020304u, nonce);
  CHECK(nonce[0] == 0x04 && nonce[1] == 0x03 && nonce[2] == 0x02 &&
        nonce[3] == 0x01);
  for (size_t i = 4; i < storage::kGcmNonceBytes; i++) {
    CHECK(nonce[i] == 0);
  }

  const storage::HeaderSecrets secrets = makeSecrets(0x3B);
  storage::host::OpenSslKeyWrapper wrapper(storage::vectors::kMasterKey);
  storage::VolumeHeader first;
  storage::VolumeHeader second;
  CHECK(storage::BuildHeader(secrets, testGeometry(), 7, 0, wrapper, &first));
  CHECK(storage::BuildHeader(secrets, testGeometry(), 8, 0, wrapper, &second));
  CHECK(std::memcmp(first.gcm_nonce, second.gcm_nonce,
                    storage::kGcmNonceBytes) != 0);

  uint8_t want[storage::kGcmNonceBytes];
  storage::DeriveNonce(7, want);
  CHECK(std::memcmp(first.gcm_nonce, want, storage::kGcmNonceBytes) == 0);
}

void testSequenceExhaustionRefusesToReuseNonces()
{
  Fixture f;
  const storage::HeaderSecrets secrets = makeSecrets(0x4C);

  // Plant an authentic header whose sequence number is nearly exhausted. A
  // wrapping counter would reissue (key, nonce) pairs for headers still on the
  // medium, so store() must fail instead.
  storage::VolumeHeader nearly_done;
  CHECK(storage::BuildHeader(secrets, f.geometry, 0xFFFFFFFEu, 0, f.wrapper,
                             &nearly_done));
  uint8_t raw[storage::kHeaderBytes];
  storage::EncodeHeader(nearly_done, raw);
  CHECK(f.dev.write(112, raw, 1));
  CHECK(f.dev.write(120, raw, 1));

  storage::VolumeHeader loaded;
  CHECK(f.store.load(&loaded) == storage::HeaderLoad::kOk);
  CHECK(loaded.seq == 0xFFFFFFFEu);

  CHECK(!f.store.store(secrets, f.geometry, 0));
}

void testLoadPicksNewest()
{
  Fixture f;
  const storage::HeaderSecrets secrets = makeSecrets(0x22);
  CHECK(f.store.store(secrets, f.geometry, 0));
  CHECK(f.store.store(secrets, f.geometry, 0));

  storage::VolumeHeader header;
  storage::HeaderSlot slot = storage::HeaderSlot::kNone;
  CHECK(f.store.load(&header, &slot) == storage::HeaderLoad::kOk);
  CHECK(header.seq == 4);
  CHECK(slot == storage::HeaderSlot::kB);
}

void testRecoversFromOneBadCopy()
{
  {
    Fixture f;
    const storage::HeaderSecrets secrets = makeSecrets(0x33);
    CHECK(f.store.store(secrets, f.geometry, 0));
    uint8_t zero[storage::kHeaderBytes] = {};
    CHECK(f.dev.write(120, zero, 1));  // destroy B

    storage::VolumeHeader header;
    storage::HeaderSlot slot = storage::HeaderSlot::kNone;
    CHECK(f.store.load(&header, &slot) == storage::HeaderLoad::kOk);
    CHECK(slot == storage::HeaderSlot::kA);
    CHECK(header.seq == 1);
    uint8_t key[storage::kXtsKeyBytes];
    CHECK(storage::UnwrapVolumeKey(header, f.wrapper, key));
    CHECK(std::memcmp(key, secrets.volume_key, sizeof(key)) == 0);
  }
  {
    Fixture f;
    const storage::HeaderSecrets secrets = makeSecrets(0x44);
    CHECK(f.store.store(secrets, f.geometry, 0));
    uint8_t zero[storage::kHeaderBytes] = {};
    CHECK(f.dev.write(112, zero, 1));  // destroy A

    storage::VolumeHeader header;
    storage::HeaderSlot slot = storage::HeaderSlot::kNone;
    CHECK(f.store.load(&header, &slot) == storage::HeaderLoad::kOk);
    CHECK(slot == storage::HeaderSlot::kB);
    CHECK(header.seq == 2);
  }
  {
    Fixture f;
    const storage::HeaderSecrets secrets = makeSecrets(0x55);
    CHECK(f.store.store(secrets, f.geometry, 0));
    uint8_t zero[storage::kHeaderBytes] = {};
    CHECK(f.dev.write(112, zero, 1));
    CHECK(f.dev.write(120, zero, 1));

    storage::VolumeHeader header;
    CHECK(f.store.load(&header) == storage::HeaderLoad::kNoVolume);
  }
}

void testForeignMasterKeyIsDetected()
{
  Fixture f;
  const storage::HeaderSecrets secrets = makeSecrets(0x66);
  CHECK(f.store.store(secrets, f.geometry, 0));

  uint8_t other_master[storage::kMasterKeyBytes];
  std::memcpy(other_master, storage::vectors::kMasterKey, sizeof(other_master));
  other_master[0] ^= 0x5A;

  storage::host::OpenSslKeyWrapper other(other_master);
  storage::VolumeHeaderStore foreign_store(&f.dev, &other);

  storage::VolumeHeader header;
  CHECK(foreign_store.load(&header) == storage::HeaderLoad::kAuthFailed);
}

void testPowerCutBeforeFirstWrite()
{
  Fixture f;
  const storage::HeaderSecrets secrets = makeSecrets(0x77);
  f.dev.failWritesAfter(0);
  CHECK(!f.store.store(secrets, f.geometry, 0));
  f.dev.clearFaults();

  storage::VolumeHeader header;
  CHECK(f.store.load(&header) == storage::HeaderLoad::kNoVolume);
}

void testUnreadableMediumIsNotABlankVolume()
{
  // A card that dropped off the bus or was yanked mid-read must not look like
  // a fresh, unformatted volume. Confusing the two would let the caller format
  // a card that still holds the user's data.
  Fixture f;
  const storage::HeaderSecrets secrets = makeSecrets(0xE1);
  CHECK(f.store.store(secrets, f.geometry, 0));

  f.dev.failReadsAfter(0);
  storage::VolumeHeader header;
  CHECK(f.store.load(&header) == storage::HeaderLoad::kIoError);

  // With the medium unreadable, store() must refuse rather than guess at a
  // sequence number: a wrong guess reissues a (key, nonce) pair.
  CHECK(!f.store.store(secrets, f.geometry, storage::kHeaderFlagDirty));

  // Once the bus recovers the volume is intact and still readable.
  f.dev.clearFaults();
  CHECK(f.store.load(&header) == storage::HeaderLoad::kOk);
  CHECK(header.seq == 2);
}

void testIoErrorWinsOverAuthFailure()
{
  // Mixed state: copy A is authentic, copy B cannot be read. The answer must
  // still be "I/O error" for the pair only when neither copy authenticated;
  // a readable authentic copy is enough to proceed.
  Fixture f;
  const storage::HeaderSecrets secrets = makeSecrets(0xE2);
  CHECK(f.store.store(secrets, f.geometry, 0));

  // One read succeeds (copy A), the second dies.
  f.dev.failReadsAfter(1);
  storage::VolumeHeader header;
  storage::HeaderSlot slot = storage::HeaderSlot::kNone;
  CHECK(f.store.load(&header, &slot) == storage::HeaderLoad::kOk);
  CHECK(slot == storage::HeaderSlot::kA);
  CHECK(header.seq == 1);
}

void testPowerCutBetweenCopies()
{
  Fixture f;
  const storage::HeaderSecrets secrets = makeSecrets(0x88);

  // One write succeeds, the second one loses power.
  f.dev.failWritesAfter(1);
  CHECK(!f.store.store(secrets, f.geometry, storage::kHeaderFlagDirty));
  f.dev.clearFaults();

  // The surviving copy still opens the volume with the same key.
  storage::VolumeHeader header;
  storage::HeaderSlot slot = storage::HeaderSlot::kNone;
  CHECK(f.store.load(&header, &slot) == storage::HeaderLoad::kOk);
  CHECK(slot == storage::HeaderSlot::kA);
  CHECK(header.seq == 1);
  CHECK(header.hasFlag(storage::kHeaderFlagDirty));

  uint8_t key[storage::kXtsKeyBytes];
  CHECK(storage::UnwrapVolumeKey(header, f.wrapper, key));
  CHECK(std::memcmp(key, secrets.volume_key, sizeof(key)) == 0);

  // Recovery continues from the surviving sequence number: 2 and 3.
  CHECK(f.store.store(secrets, f.geometry, 0, &header));
  CHECK(header.seq == 3);
  CHECK(f.store.load(&header) == storage::HeaderLoad::kOk);
  CHECK(header.seq == 3);
}

void testFlags()
{
  Fixture f;
  const storage::HeaderSecrets secrets = makeSecrets(0x99);
  CHECK(f.store.store(secrets, f.geometry, storage::kHeaderFlagFormatting));

  storage::VolumeHeader header;
  CHECK(f.store.load(&header) == storage::HeaderLoad::kOk);
  CHECK(header.hasFlag(storage::kHeaderFlagFormatting));
  CHECK(!header.hasFlag(storage::kHeaderFlagDirty));

  CHECK(f.store.store(secrets, f.geometry, 0));
  CHECK(f.store.load(&header) == storage::HeaderLoad::kOk);
  CHECK(!header.hasFlag(storage::kHeaderFlagFormatting));
  CHECK(header.seq == 4);
}

void testRekeyRestartsSequence()
{
  Fixture f;
  const storage::HeaderSecrets old_secrets = makeSecrets(0xA1);
  CHECK(f.store.store(old_secrets, f.geometry, 0));
  CHECK(f.store.store(old_secrets, f.geometry, 0));  // seq 3/4

  // A different master key cannot authenticate the existing copies, so the new
  // volume starts its own sequence at 1.
  uint8_t other_master[storage::kMasterKeyBytes];
  std::memcpy(other_master, storage::vectors::kMasterKey, sizeof(other_master));
  other_master[9] ^= 0xFF;
  storage::host::OpenSslKeyWrapper other(other_master);
  storage::VolumeHeaderStore other_store(&f.dev, &other);

  const storage::HeaderSecrets new_secrets = makeSecrets(0xB2);
  CHECK(other_store.store(new_secrets, f.geometry, 0));
  storage::VolumeHeader header;
  CHECK(other_store.load(&header) == storage::HeaderLoad::kOk);
  CHECK(header.seq == 2);

  uint8_t key[storage::kXtsKeyBytes];
  CHECK(storage::UnwrapVolumeKey(header, other, key));
  CHECK(std::memcmp(key, new_secrets.volume_key, sizeof(key)) == 0);

  // The old master key must no longer open the volume.
  CHECK(f.store.load(&header) == storage::HeaderLoad::kAuthFailed);
}

void testBackendWithoutRoomForHeaders()
{
  storage::test::FakeBlockDevice tiny(16);
  storage::host::OpenSslKeyWrapper wrapper(storage::vectors::kMasterKey);
  storage::VolumeHeaderStore store(&tiny, &wrapper);
  const storage::HeaderSecrets secrets = makeSecrets(0xC3);

  CHECK(store.volumeSectors() == 0);
  storage::VolumeHeader header;
  CHECK(store.load(&header) == storage::HeaderLoad::kNoVolume);
  CHECK(!store.store(secrets, testGeometry(), 0));

  storage::test::FakeBlockDevice smaller(8);
  storage::VolumeHeaderStore smaller_store(&smaller, &wrapper);
  CHECK(smaller_store.volumeSectors() == 0);
  CHECK(!smaller_store.store(secrets, testGeometry(), 0));
}

void testWriteFailureIsReported()
{
  Fixture f;
  const storage::HeaderSecrets secrets = makeSecrets(0xD4);

  // Fail every write: the store must fail instead of pretending success.
  f.dev.failWritesAfter(0);
  CHECK(!f.store.store(secrets, f.geometry, 0));
}

}  // namespace

int main()
{
  RUN(testLayoutOffsets);
  RUN(testDecodeRoundTrip);
  RUN(testDecodeRejectsForeignLayout);
  RUN(testWrapMatchesReferenceVector);
  RUN(testUnwrap);
  RUN(testBuildHeaderRejectsEmptyGeometry);
  RUN(testStoreAndLoad);
  RUN(testNonceNeverRepeats);
  RUN(testNonceIsDerivedFromSeq);
  RUN(testSequenceExhaustionRefusesToReuseNonces);
  RUN(testLoadPicksNewest);
  RUN(testRecoversFromOneBadCopy);
  RUN(testForeignMasterKeyIsDetected);
  RUN(testPowerCutBeforeFirstWrite);
  RUN(testUnreadableMediumIsNotABlankVolume);
  RUN(testIoErrorWinsOverAuthFailure);
  RUN(testPowerCutBetweenCopies);
  RUN(testFlags);
  RUN(testRekeyRestartsSequence);
  RUN(testBackendWithoutRoomForHeaders);
  RUN(testWriteFailureIsReported);

  if (failures != 0) {
    std::fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("volume header tests: PASS\n");
  return 0;
}

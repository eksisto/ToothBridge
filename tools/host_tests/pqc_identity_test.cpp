// Host test for the suite-2 identity NVS state machine (docs/FIRMWARE.md,
// "ATECC 身份包装").
//
// Runs the real firmware/components/ble/pqc_identity.cpp against the in-memory
// Preferences stub. Each scenario is a separate process because the module
// keeps one identity in statics. The build with CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP
// uses mock ATECC KEK statuses; the build without it checks the software
// variant's cross-version handling.

#include "pqc_identity.h"

#include "identity_wrap.h"
#include "pairing_label.h"
#include "pqc.h"
#include "pqc_worker.h"

#if defined(CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP)
#include "atecc_kek.h"
#endif

#include <Preferences.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace toothpaste;

static int g_failures = 0;

static void check(bool cond, const char* msg)
{
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        g_failures++;
    }
}

static constexpr size_t kPkLen = PQC_MLDSA65_PUBLICKEYBYTES;
static constexpr size_t kSkLen = PQC_MLDSA65_SECRETKEYBYTES;

static uint8_t pkByte(size_t i) { return static_cast<uint8_t>(0x10u + (i & 0x3fu)); }
static uint8_t skByte(size_t i) { return static_cast<uint8_t>(0x80u + (i & 0x7fu)); }

static std::vector<uint8_t> makePk()
{
    std::vector<uint8_t> v(kPkLen);
    for (size_t i = 0; i < v.size(); ++i) v[i] = pkByte(i);
    return v;
}

static std::vector<uint8_t> makeSk()
{
    std::vector<uint8_t> v(kSkLen);
    for (size_t i = 0; i < v.size(); ++i) v[i] = skByte(i);
    return v;
}

static const uint8_t kSerial[9] = {0x01, 0x23, 0x87, 0xdd, 0x51, 0x07, 0x1d, 0x53, 0xee};

static std::vector<uint8_t> makeKek(uint8_t seed)
{
    std::vector<uint8_t> v(32);
    for (size_t i = 0; i < v.size(); ++i) {
        v[i] = static_cast<uint8_t>(seed + i * 7u);
    }
    return v;
}

// --- NVS helpers -----------------------------------------------------------

static void setVersion(uint32_t version)
{
    Preferences p;
    if (!p.begin("pqcident", false)) return;
    p.putUInt("ver", version);
    p.end();
}

static void setBytes(const char* key, const std::vector<uint8_t>& value)
{
    Preferences p;
    if (!p.begin("pqcident", false)) return;
    p.putBytes(key, value.data(), value.size());
    p.end();
}

static std::vector<uint8_t> getBytes(const char* key)
{
    Preferences p;
    if (!p.begin("pqcident", true)) return {};
    const size_t len = p.getBytesLength(key);
    std::vector<uint8_t> out(len);
    if (len > 0 && p.getBytes(key, out.data(), len) != len) out.clear();
    p.end();
    return out;
}

static bool hasKey(const char* key)
{
    Preferences p;
    if (!p.begin("pqcident", true)) return false;
    const bool present = p.isKey(key);
    p.end();
    return present;
}

static uint32_t getVersion()
{
    Preferences p;
    if (!p.begin("pqcident", true)) return 0;
    const uint32_t v = p.getUInt("ver", 0);
    p.end();
    return v;
}

static void preloadV1()
{
    setBytes("pk", makePk());
    setBytes("sk", makeSk());
    setVersion(1);
}

static std::vector<uint8_t> wrapPattern(const std::vector<uint8_t>& kek)
{
    std::vector<uint8_t> blob(kSkLen + kIdentityWrapOverhead);
    size_t blobLen = 0;
    if (!identityWrap(kek.data(), kSerial, sizeof(kSerial),
                      makeSk().data(), kSkLen,
                      blob.data(), blob.size(), &blobLen)) {
        return {};
    }
    blob.resize(blobLen);
    return blob;
}

static void preloadV2(const std::vector<uint8_t>& kek, bool tamperPk,
                      bool staleSk)
{
    std::vector<uint8_t> pk = makePk();
    if (tamperPk) pk[0] ^= 0x01;
    setBytes("pk", pk);
    setBytes("skw", wrapPattern(kek));
    setVersion(2);
    if (staleSk) setBytes("sk", makeSk());
}

// --- PQC mocks -------------------------------------------------------------

extern "C" int pqc_mldsa65_public_key_matches(const uint8_t* pk, const uint8_t* sk)
{
    if (pk == nullptr || sk == nullptr) return -1;
    return (pk[0] == pkByte(0) && pk[1] == pkByte(1) &&
            sk[0] == skByte(0) && sk[1] == skByte(1)) ? 1 : 0;
}

namespace toothpaste {

int pqcWorkerMldsaKeypair(uint8_t* pk, uint8_t* sk)
{
    if (pk == nullptr || sk == nullptr) return -1;
    for (size_t i = 0; i < kPkLen; ++i) pk[i] = pkByte(i);
    for (size_t i = 0; i < kSkLen; ++i) sk[i] = skByte(i);
    return 0;
}

int pqcWorkerMldsaSign(uint8_t* sig, size_t* sigLen,
                       const uint8_t* msg, size_t msgLen,
                       const uint8_t* sk)
{
    (void)msg;
    (void)msgLen;
    if (sig == nullptr || sigLen == nullptr || sk == nullptr) return -1;
    sig[0] = 0x5a;
    *sigLen = 1;
    return 0;
}

int pqcWorkerMldsaVerify(const uint8_t* sig, size_t sigLen,
                         const uint8_t* msg, size_t msgLen,
                         const uint8_t* pk)
{
    (void)sig;
    (void)sigLen;
    (void)msg;
    (void)msgLen;
    return pk != nullptr ? 0 : -1;
}

}  // namespace toothpaste

bool ateccInitialized() { return true; }

#if defined(CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP)
namespace {
AteccKekStatus g_kekStatus = AteccKekStatus::kOk;
std::vector<uint8_t> g_kekKey = makeKek(0x33);
}  // namespace

namespace toothpaste {
AteccKekStatus ateccKekLoad(AteccKek& out)
{
    out = AteccKek{};
    if (g_kekStatus != AteccKekStatus::kOk) return g_kekStatus;
    std::memcpy(out.key, g_kekKey.data(), sizeof(out.key));
    std::memcpy(out.serial, kSerial, sizeof(kSerial));
    return AteccKekStatus::kOk;
}

const char* ateccKekStatusName(AteccKekStatus status)
{
    switch (status) {
    case AteccKekStatus::kOk: return "ok";
    case AteccKekStatus::kNoSlot: return "no usable KEK slot";
    case AteccKekStatus::kConfigUnlocked: return "config unlocked";
    case AteccKekStatus::kDataUnlocked: return "data unlocked";
    case AteccKekStatus::kIoError: return "io error";
    }
    return "unknown";
}
}  // namespace toothpaste
#endif

static int runScenario(const std::string& scenario)
{
#if defined(CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP)
    const std::vector<uint8_t> kekA = makeKek(0x33);
    const std::vector<uint8_t> kekB = makeKek(0x44);

    if (scenario == "fresh_wrap") {
        check(pqcIdentityInit(), "new identity initializes");
        check(pqcIdentityReady(), "identity ready");
        check(getVersion() == 2, "new identity stored as ver=2");
        check(getBytes("pk") == makePk(), "pk matches generated key");
        check(!hasKey("sk"), "plaintext sk absent");
        const std::vector<uint8_t> skw = getBytes("skw");
        check(skw.size() == kSkLen + kIdentityWrapOverhead, "skw length");
        std::vector<uint8_t> out(kSkLen);
        size_t outLen = 0;
        check(identityUnwrap(kekA.data(), kSerial, sizeof(kSerial),
                             skw.data(), skw.size(),
                             out.data(), out.size(), &outLen) &&
                  outLen == kSkLen && out == makeSk(),
              "skw unwraps to generated sk");
        check(std::strlen(pqcIdentityLabel()) == kPairingLabelHexLen, "label set");
    } else if (scenario == "fresh_no_kek") {
        g_kekStatus = AteccKekStatus::kNoSlot;
        check(!pqcIdentityInit(), "new identity fails closed without KEK");
        check(!pqcIdentityReady(), "identity not ready without KEK");
        check(getVersion() == 0, "no version written on fail-closed");
        check(!hasKey("sk"), "plaintext sk must not be stored");
        check(!hasKey("pk"), "pk must not be stored");
        check(!hasKey("skw"), "no wrapped key written");
    } else if (scenario == "migrate_v1") {
        preloadV1();
        check(pqcIdentityInit(), "v1 identity loads and migrates");
        check(pqcIdentityReady(), "identity ready");
        check(getVersion() == 2, "version advanced to 2");
        check(!hasKey("sk"), "old plaintext sk removed");
        const std::vector<uint8_t> skw = getBytes("skw");
        std::vector<uint8_t> out(kSkLen);
        size_t outLen = 0;
        check(!skw.empty() &&
                  identityUnwrap(kekA.data(), kSerial, sizeof(kSerial),
                                 skw.data(), skw.size(),
                                 out.data(), out.size(), &outLen) &&
                  outLen == kSkLen && out == makeSk(),
              "migrated skw unwraps to original sk");
    } else if (scenario == "migrate_v1_no_kek") {
        preloadV1();
        g_kekStatus = AteccKekStatus::kConfigUnlocked;
        check(pqcIdentityInit(), "v1 identity still loads");
        check(pqcIdentityReady(), "identity ready");
        check(getVersion() == 1, "version stays 1");
        check(getBytes("sk") == makeSk(), "plaintext sk preserved");
        check(!hasKey("skw"), "no wrapped key written");
    } else if (scenario == "migrate_v1_write_fail") {
        preloadV1();
        host_prefs::writeBlocked() = true;
        check(pqcIdentityInit(), "v1 identity still loads after write failure");
        check(pqcIdentityReady(), "identity ready");
        check(getVersion() == 1, "version stays 1 on failed write");
        check(getBytes("sk") == makeSk(), "plaintext sk preserved");
        check(!hasKey("skw"), "no partial skw");
    } else if (scenario == "v2_load_cleanup") {
        preloadV2(kekA, false, true);
        check(hasKey("sk"), "precondition: stale sk exists");
        check(pqcIdentityInit(), "wrapped identity loads");
        check(pqcIdentityReady(), "identity ready");
        check(getVersion() == 2, "version stays 2");
        check(!hasKey("sk"), "stale plaintext sk cleaned up");
        uint8_t sig[8];
        size_t sigLen = 0;
        check(pqcIdentitySign(reinterpret_cast<const uint8_t*>("x"), 1,
                              sig, &sigLen) && sigLen == 1,
              "sign works after unwrap");
    } else if (scenario == "v2_wrong_kek") {
        preloadV2(kekA, false, false);
        const std::vector<uint8_t> pkBefore = getBytes("pk");
        const std::vector<uint8_t> skwBefore = getBytes("skw");
        g_kekKey = kekB;
        check(!pqcIdentityInit(), "wrong KEK fails");
        check(!pqcIdentityReady(), "identity not ready");
        check(getVersion() == 2, "version untouched");
        check(getBytes("pk") == pkBefore, "pk untouched");
        check(getBytes("skw") == skwBefore, "skw untouched");
        check(!hasKey("sk"), "no plaintext sk written");
    } else if (scenario == "v2_missing_kek") {
        preloadV2(kekA, false, false);
        const std::vector<uint8_t> pkBefore = getBytes("pk");
        const std::vector<uint8_t> skwBefore = getBytes("skw");
        g_kekStatus = AteccKekStatus::kNoSlot;
        check(!pqcIdentityInit(), "missing KEK fails for ver=2");
        check(!pqcIdentityReady(), "identity not ready");
        check(getVersion() == 2, "version untouched");
        check(getBytes("pk") == pkBefore, "pk untouched");
        check(getBytes("skw") == skwBefore, "skw untouched");
        check(!hasKey("sk"), "no plaintext sk written");
    } else if (scenario == "v2_pk_mismatch") {
        preloadV2(kekA, true, false);
        const std::vector<uint8_t> pkBefore = getBytes("pk");
        const std::vector<uint8_t> skwBefore = getBytes("skw");
        check(!pqcIdentityInit(), "public key mismatch fails");
        check(!pqcIdentityReady(), "identity not ready");
        check(getVersion() == 2, "version untouched");
        check(getBytes("pk") == pkBefore, "pk untouched");
        check(getBytes("skw") == skwBefore, "skw untouched");
        check(!hasKey("sk"), "no plaintext sk written");
    } else if (scenario == "unknown_version") {
        setBytes("pk", makePk());
        setBytes("sk", makeSk());
        setVersion(3);
        check(!pqcIdentityInit(), "unknown version fails");
        check(!pqcIdentityReady(), "identity not ready");
        check(getVersion() == 3, "unknown version untouched");
        check(getBytes("sk") == makeSk(), "sk untouched");
    } else if (scenario == "v1_corrupt") {
        setBytes("pk", makePk());
        setBytes("sk", std::vector<uint8_t>(10, 0xaa));
        setVersion(1);
        check(!pqcIdentityInit(), "malformed v1 fails");
        check(!pqcIdentityReady(), "identity not ready");
        check(getVersion() == 1, "version untouched");
        check(getBytes("sk").size() == 10, "malformed sk untouched");
    } else
#else
    // Software / non-wrap build.
    const std::vector<uint8_t> kek = makeKek(0x33);

    if (scenario == "software_reads_v2") {
        preloadV2(kek, false, false);
        const std::vector<uint8_t> pkBefore = getBytes("pk");
        const std::vector<uint8_t> skwBefore = getBytes("skw");
        check(!pqcIdentityInit(), "ver=2 is not loadable on software build");
        check(!pqcIdentityReady(), "identity not ready");
        check(getVersion() == 2, "version untouched");
        check(getBytes("pk") == pkBefore, "pk untouched");
        check(getBytes("skw") == skwBefore, "skw untouched");
        check(!hasKey("sk"), "no plaintext sk written");
        check(std::strlen(pqcIdentityLabel()) == 0, "no label");
    } else if (scenario == "software_v1") {
        preloadV1();
        check(pqcIdentityInit(), "v1 identity loads");
        check(pqcIdentityReady(), "identity ready");
        check(getVersion() == 1, "version stays 1");
        check(getBytes("sk") == makeSk(), "sk untouched");
        check(std::strlen(pqcIdentityLabel()) == kPairingLabelHexLen, "label set");
    } else if (scenario == "software_fresh") {
        check(pqcIdentityInit(), "fresh software identity initializes");
        check(pqcIdentityReady(), "identity ready");
        check(getVersion() == 1, "software writes ver=1");
        check(!hasKey("skw"), "software does not write skw");
    } else
#endif
    {
        std::fprintf(stderr, "unknown scenario: %s\n", scenario.c_str());
        return 2;
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "%s: %d failure(s)\n", scenario.c_str(), g_failures);
        return 1;
    }
    std::printf("%s: PASS\n", scenario.c_str());
    return 0;
}

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <scenario>\n", argv[0]);
        return 2;
    }
    host_prefs::resetAll();
    return runScenario(argv[1]);
}

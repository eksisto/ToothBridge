// Host test for the suite-2 identity package format (docs/PQC.md "Suite 2").

#include "identity_package.h"

#include <cstdio>
#include <cstring>

using namespace toothpaste;

static int fail(const char* msg)
{
    std::fprintf(stderr, "FAIL: %s\n", msg);
    return 1;
}

int main()
{
    uint8_t pk[1952];
    for (size_t i = 0; i < sizeof(pk); i++) pk[i] = static_cast<uint8_t>(i);

    uint8_t package[kV3IdentityMaxPackageBytes];
    const size_t len = identityPackageEncode(pk, sizeof(pk), package, sizeof(package));
    if (len != kV3IdentityHeaderBytes + sizeof(pk)) {
        return fail("encoded length is header + public key");
    }
    if (std::memcmp(package, "TPQ1", 4) != 0 ||
        package[4] != kV3IdentityVersion ||
        package[5] != kV3IdentitySigAlgMldsa65 ||
        package[6] != kV3IdentityKemAlgMlkem1024 ||
        package[7] != 0 ||
        package[8] != (sizeof(pk) & 0xff) ||
        package[9] != ((sizeof(pk) >> 8) & 0xff)) {
        return fail("header fields do not match the wire layout");
    }

    IdentityPackageView view;
    if (!identityPackageParse(package, len, view)) return fail("valid package rejected");
    if (view.publicKeyLen != sizeof(pk) ||
        std::memcmp(view.publicKey, pk, sizeof(pk)) != 0 ||
        view.sigAlg != kV3IdentitySigAlgMldsa65 ||
        view.kemAlg != kV3IdentityKemAlgMlkem1024) {
        return fail("parsed view does not match the encoded key");
    }

    // Truncated input, wrong magic, wrong version, wrong algorithm and a
    // length mismatch must all be rejected.
    if (identityPackageParse(package, len - 1, view)) return fail("truncated package accepted");
    uint8_t bad[kV3IdentityMaxPackageBytes];
    std::memcpy(bad, package, len);
    bad[0] ^= 0xff;
    if (identityPackageParse(bad, len, view)) return fail("bad magic accepted");
    std::memcpy(bad, package, len);
    bad[4] = 2;
    if (identityPackageParse(bad, len, view)) return fail("unknown version accepted");
    std::memcpy(bad, package, len);
    bad[5] = 9;
    if (identityPackageParse(bad, len, view)) return fail("unknown signature algorithm accepted");
    std::memcpy(bad, package, len);
    bad[6] = 9;
    if (identityPackageParse(bad, len, view)) return fail("unknown KEM algorithm accepted");
    std::memcpy(bad, package, len);
    bad[8] = (bad[8] + 1) & 0xff;
    if (identityPackageParse(bad, len, view)) return fail("length mismatch accepted");

    // Oversized public keys must be refused rather than truncated.
    if (identityPackageEncode(pk, 0xffff, package, sizeof(package)) != 0) {
        return fail("oversized key accepted");
    }
    if (identityPackageEncode(pk, sizeof(pk), package, 100) != 0) {
        return fail("short output buffer accepted");
    }

    std::puts("identity package: PASS");
    return 0;
}

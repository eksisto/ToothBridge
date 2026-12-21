#include "pqc.h"

#include <cstring>

#include "toothRng.h"
extern "C" {
#include "mlkem768/kem.h"
}

namespace {
constexpr size_t kKeypairCoins = 2 * 32;  // d || z (FIPS 203 keygen)
constexpr size_t kEncapsCoins = 32;       // m

void wipe(void* p, size_t n)
{
    volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
    while (n--) *v++ = 0;
}
}  // namespace

extern "C" int pqc_keypair(uint8_t* pk, uint8_t* sk)
{
    if (pk == nullptr || sk == nullptr) return -1;

    uint8_t coins[kKeypairCoins];
    if (toothRngFill(coins, sizeof(coins)) != TOOTH_RNG_OK) {
        wipe(coins, sizeof(coins));
        return -1;
    }
    int rc = PQCLEAN_MLKEM768_CLEAN_crypto_kem_keypair_derand(pk, sk, coins);
    wipe(coins, sizeof(coins));
    return rc;
}

extern "C" int pqc_encaps(uint8_t* ct, uint8_t* ss, const uint8_t* pk)
{
    if (ct == nullptr || ss == nullptr || pk == nullptr) return -1;

    uint8_t coins[kEncapsCoins];
    if (toothRngFill(coins, sizeof(coins)) != TOOTH_RNG_OK) {
        wipe(coins, sizeof(coins));
        return -1;
    }
    int rc = PQCLEAN_MLKEM768_CLEAN_crypto_kem_enc_derand(ct, ss, pk, coins);
    wipe(coins, sizeof(coins));
    return rc;
}

extern "C" int pqc_decaps(uint8_t* ss, const uint8_t* ct, const uint8_t* sk)
{
    if (ss == nullptr || ct == nullptr || sk == nullptr) return -1;
    return PQCLEAN_MLKEM768_CLEAN_crypto_kem_dec(ss, ct, sk);
}

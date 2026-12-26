#pragma once
// Host-test stub for the PSA Crypto types used by SecureSession's software
// branch. The SecureSession host tests exercise HKDF, session-key gating and
// connection generations, none of which call PSA. The stubs keep every
// software-branch function compilable.

#include <cstddef>
#include <cstdint>

typedef uint32_t psa_key_id_t;
typedef int32_t psa_status_t;

#define PSA_SUCCESS 0
#define PSA_ERROR_GENERIC_ERROR -132
#define PSA_ECC_FAMILY_SECP_R1 0x12u
#define PSA_KEY_TYPE_ECC_KEY_PAIR(family) (0x7100u | ((family) << 8))
#define PSA_KEY_USAGE_DERIVE 0x00040000u
#define PSA_KEY_USAGE_EXPORT 0x00000002u
#define PSA_ALG_ECDH ((uint32_t)0x09020000u)

typedef struct {
    uint32_t type;
    size_t bits;
    uint32_t usage;
    uint32_t algorithm;
} psa_key_attributes_t;

#define PSA_KEY_ATTRIBUTES_INIT {0, 0, 0, 0}

inline void psa_set_key_type(psa_key_attributes_t*, uint32_t) {}
inline void psa_set_key_bits(psa_key_attributes_t*, size_t) {}
inline void psa_set_key_usage_flags(psa_key_attributes_t*, uint32_t) {}
inline void psa_set_key_algorithm(psa_key_attributes_t*, uint32_t) {}

inline psa_status_t psa_crypto_init() { return PSA_SUCCESS; }
inline psa_status_t psa_destroy_key(psa_key_id_t) { return PSA_SUCCESS; }

inline psa_status_t psa_generate_key(const psa_key_attributes_t*,
                                     psa_key_id_t* id)
{
    if (id != nullptr) *id = 0;
    return PSA_ERROR_GENERIC_ERROR;
}

inline psa_status_t psa_export_public_key(psa_key_id_t, uint8_t*, size_t,
                                          size_t* out_len)
{
    if (out_len != nullptr) *out_len = 0;
    return PSA_ERROR_GENERIC_ERROR;
}

inline psa_status_t psa_raw_key_agreement(uint32_t, psa_key_id_t,
                                          const uint8_t*, size_t, uint8_t*,
                                          size_t, size_t* out_len)
{
    if (out_len != nullptr) *out_len = 0;
    return PSA_ERROR_GENERIC_ERROR;
}

inline psa_status_t psa_generate_random(uint8_t*, size_t)
{
    return PSA_ERROR_GENERIC_ERROR;
}

inline psa_status_t psa_import_key(const psa_key_attributes_t*,
                                   const uint8_t*, size_t, psa_key_id_t* id)
{
    if (id != nullptr) *id = 0;
    return PSA_ERROR_GENERIC_ERROR;
}

inline psa_status_t psa_export_key(psa_key_id_t, uint8_t*, size_t,
                                   size_t* out_len)
{
    if (out_len != nullptr) *out_len = 0;
    return PSA_ERROR_GENERIC_ERROR;
}

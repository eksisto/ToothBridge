// Host-side CLI over the suite-2 PQClean implementations.
//
// Used by tools/test_pq_interop.sh to check C <-> TypeScript <-> Python
// compatibility. Not part of the firmware build.
//
//   pqc_cli kem-keygen <seed_hex(64B)>       -> pk= sk=
//   pqc_cli kem-encaps <pk_hex> <m_hex(32)>  -> ct= ss=
//   pqc_cli kem-decaps <ct_hex> <sk_hex>     -> ss=
//   pqc_cli dsa-keygen <seed_hex(32B)>       -> pk= sk=
//   pqc_cli dsa-sign <sk_hex> <msg_hex>      -> sig=
//   pqc_cli dsa-verify <pk_hex> <msg_hex> <sig_hex> -> ok=1|0

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mlkem1024/kem.h"
#include "mldsa65/sign.h"

// ML-DSA keygen draws one 32-byte seed from randombytes(). The CLI makes that
// deterministic so C, TypeScript and Python can compare the resulting keys.
static const uint8_t* g_seed = NULL;
static size_t g_seed_len = 0;

int PQCLEAN_randombytes(uint8_t* output, size_t n)
{
    if (g_seed != NULL && n <= g_seed_len) {
        memcpy(output, g_seed, n);
    } else {
        memset(output, 0, n);
    }
    return 0;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t parse_hex(const char* hex, uint8_t* out, size_t max)
{
    size_t len = strlen(hex);
    if (len % 2 != 0 || len / 2 > max) return 0;
    for (size_t i = 0; i < len / 2; i++) {
        int hi = hex_nibble(hex[2 * i]);
        int lo = hex_nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return 0;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return len / 2;
}

static void print_hex(const char* name, const uint8_t* data, size_t len)
{
    printf("%s=", name);
    for (size_t i = 0; i < len; i++) printf("%02x", data[i]);
    printf("\n");
}

int main(int argc, char** argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s kem-keygen|kem-encaps|kem-decaps|dsa-keygen|dsa-sign|dsa-verify ...\n", argv[0]);
        return 2;
    }

    if (strcmp(argv[1], "kem-keygen") == 0 && argc == 3) {
        uint8_t seed[64];
        if (parse_hex(argv[2], seed, sizeof(seed)) != sizeof(seed)) return 2;
        uint8_t pk[PQCLEAN_MLKEM1024_CLEAN_CRYPTO_PUBLICKEYBYTES];
        uint8_t sk[PQCLEAN_MLKEM1024_CLEAN_CRYPTO_SECRETKEYBYTES];
        if (PQCLEAN_MLKEM1024_CLEAN_crypto_kem_keypair_derand(pk, sk, seed) != 0) return 1;
        print_hex("pk", pk, sizeof(pk));
        print_hex("sk", sk, sizeof(sk));
        return 0;
    }

    if (strcmp(argv[1], "kem-encaps") == 0 && argc == 4) {
        uint8_t pk[PQCLEAN_MLKEM1024_CLEAN_CRYPTO_PUBLICKEYBYTES];
        uint8_t m[32];
        if (parse_hex(argv[2], pk, sizeof(pk)) != sizeof(pk)) return 2;
        if (parse_hex(argv[3], m, sizeof(m)) != sizeof(m)) return 2;
        uint8_t ct[PQCLEAN_MLKEM1024_CLEAN_CRYPTO_CIPHERTEXTBYTES];
        uint8_t ss[PQCLEAN_MLKEM1024_CLEAN_CRYPTO_BYTES];
        if (PQCLEAN_MLKEM1024_CLEAN_crypto_kem_enc_derand(ct, ss, pk, m) != 0) return 1;
        print_hex("ct", ct, sizeof(ct));
        print_hex("ss", ss, sizeof(ss));
        return 0;
    }

    if (strcmp(argv[1], "kem-decaps") == 0 && argc == 4) {
        uint8_t ct[PQCLEAN_MLKEM1024_CLEAN_CRYPTO_CIPHERTEXTBYTES];
        uint8_t sk[PQCLEAN_MLKEM1024_CLEAN_CRYPTO_SECRETKEYBYTES];
        if (parse_hex(argv[2], ct, sizeof(ct)) != sizeof(ct)) return 2;
        if (parse_hex(argv[3], sk, sizeof(sk)) != sizeof(sk)) return 2;
        uint8_t ss[PQCLEAN_MLKEM1024_CLEAN_CRYPTO_BYTES];
        if (PQCLEAN_MLKEM1024_CLEAN_crypto_kem_dec(ss, ct, sk) != 0) return 1;
        print_hex("ss", ss, sizeof(ss));
        return 0;
    }

    if (strcmp(argv[1], "dsa-keygen") == 0 && argc == 3) {
        uint8_t seed[32];
        if (parse_hex(argv[2], seed, sizeof(seed)) != sizeof(seed)) return 2;
        g_seed = seed;
        g_seed_len = sizeof(seed);
        uint8_t pk[PQCLEAN_MLDSA65_CLEAN_CRYPTO_PUBLICKEYBYTES];
        uint8_t sk[PQCLEAN_MLDSA65_CLEAN_CRYPTO_SECRETKEYBYTES];
        if (PQCLEAN_MLDSA65_CLEAN_crypto_sign_keypair(pk, sk) != 0) return 1;
        print_hex("pk", pk, sizeof(pk));
        print_hex("sk", sk, sizeof(sk));
        return 0;
    }

    if (strcmp(argv[1], "dsa-sign") == 0 && argc == 4) {
        uint8_t sk[PQCLEAN_MLDSA65_CLEAN_CRYPTO_SECRETKEYBYTES];
        if (parse_hex(argv[2], sk, sizeof(sk)) != sizeof(sk)) return 2;
        size_t msg_len = strlen(argv[3]) / 2;
        uint8_t* msg = malloc(msg_len == 0 ? 1 : msg_len);
        if (msg == NULL || parse_hex(argv[3], msg, msg_len) != msg_len) return 2;
        uint8_t sig[PQCLEAN_MLDSA65_CLEAN_CRYPTO_BYTES];
        size_t sig_len = 0;
        int rc = PQCLEAN_MLDSA65_CLEAN_crypto_sign_signature(sig, &sig_len, msg, msg_len, sk);
        free(msg);
        if (rc != 0) return 1;
        print_hex("sig", sig, sig_len);
        return 0;
    }

    if (strcmp(argv[1], "dsa-verify") == 0 && argc == 5) {
        uint8_t pk[PQCLEAN_MLDSA65_CLEAN_CRYPTO_PUBLICKEYBYTES];
        if (parse_hex(argv[2], pk, sizeof(pk)) != sizeof(pk)) return 2;
        size_t msg_len = strlen(argv[3]) / 2;
        uint8_t* msg = malloc(msg_len == 0 ? 1 : msg_len);
        if (msg == NULL || parse_hex(argv[3], msg, msg_len) != msg_len) return 2;
        size_t sig_len = strlen(argv[4]) / 2;
        uint8_t* sig = malloc(sig_len == 0 ? 1 : sig_len);
        if (sig == NULL || parse_hex(argv[4], sig, sig_len) != sig_len) return 2;
        int rc = PQCLEAN_MLDSA65_CLEAN_crypto_sign_verify(sig, sig_len, msg, msg_len, pk);
        free(msg);
        free(sig);
        printf("ok=%d\n", rc == 0 ? 1 : 0);
        return 0;
    }

    fprintf(stderr, "unknown command\n");
    return 2;
}

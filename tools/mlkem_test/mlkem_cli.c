// Host-side CLI over the vendored ML-KEM-768 implementation.
//
// Used by tools/test_mlkem_interop.sh to check C <-> TypeScript <-> Python
// compatibility with deterministic inputs. Not part of the firmware build.
//
// Commands:
//   mlkem_cli keygen <seed_hex(64B)>          -> pk=<hex>\nsk=<hex>
//   mlkem_cli encaps <pk_hex(1184B)> <m_hex(32B)> -> ct=<hex>\nss=<hex>
//   mlkem_cli decaps <ct_hex(1088B)> <sk_hex(2400B)> -> ss=<hex>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kem.h"
#include "randombytes.h"

// PQClean's non-derand entry points reference randombytes(); the CLI only
// uses the derand functions, so a deterministic stub is enough.
int randombytes(uint8_t* output, size_t n)
{
    memset(output, 0, n);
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
        fprintf(stderr, "usage: %s keygen|encaps|decaps ...\n", argv[0]);
        return 2;
    }

    if (strcmp(argv[1], "keygen") == 0 && argc == 3) {
        uint8_t seed[64];
        if (parse_hex(argv[2], seed, sizeof(seed)) != sizeof(seed)) {
            fprintf(stderr, "seed must be 64 bytes of hex\n");
            return 2;
        }
        uint8_t pk[PQCLEAN_MLKEM768_CLEAN_CRYPTO_PUBLICKEYBYTES];
        uint8_t sk[PQCLEAN_MLKEM768_CLEAN_CRYPTO_SECRETKEYBYTES];
        if (PQCLEAN_MLKEM768_CLEAN_crypto_kem_keypair_derand(pk, sk, seed) != 0) return 1;
        print_hex("pk", pk, sizeof(pk));
        print_hex("sk", sk, sizeof(sk));
        return 0;
    }

    if (strcmp(argv[1], "encaps") == 0 && argc == 4) {
        uint8_t pk[PQCLEAN_MLKEM768_CLEAN_CRYPTO_PUBLICKEYBYTES];
        uint8_t m[32];
        if (parse_hex(argv[2], pk, sizeof(pk)) != sizeof(pk)) {
            fprintf(stderr, "public key must be 1184 bytes of hex\n");
            return 2;
        }
        if (parse_hex(argv[3], m, sizeof(m)) != sizeof(m)) {
            fprintf(stderr, "message must be 32 bytes of hex\n");
            return 2;
        }
        uint8_t ct[PQCLEAN_MLKEM768_CLEAN_CRYPTO_CIPHERTEXTBYTES];
        uint8_t ss[PQCLEAN_MLKEM768_CLEAN_CRYPTO_BYTES];
        if (PQCLEAN_MLKEM768_CLEAN_crypto_kem_enc_derand(ct, ss, pk, m) != 0) return 1;
        print_hex("ct", ct, sizeof(ct));
        print_hex("ss", ss, sizeof(ss));
        return 0;
    }

    if (strcmp(argv[1], "decaps") == 0 && argc == 4) {
        uint8_t ct[PQCLEAN_MLKEM768_CLEAN_CRYPTO_CIPHERTEXTBYTES];
        uint8_t sk[PQCLEAN_MLKEM768_CLEAN_CRYPTO_SECRETKEYBYTES];
        if (parse_hex(argv[2], ct, sizeof(ct)) != sizeof(ct)) {
            fprintf(stderr, "ciphertext must be 1088 bytes of hex\n");
            return 2;
        }
        if (parse_hex(argv[3], sk, sizeof(sk)) != sizeof(sk)) {
            fprintf(stderr, "secret key must be 2400 bytes of hex\n");
            return 2;
        }
        uint8_t ss[PQCLEAN_MLKEM768_CLEAN_CRYPTO_BYTES];
        if (PQCLEAN_MLKEM768_CLEAN_crypto_kem_dec(ss, ct, sk) != 0) return 1;
        print_hex("ss", ss, sizeof(ss));
        return 0;
    }

    fprintf(stderr, "invalid command\n");
    return 2;
}

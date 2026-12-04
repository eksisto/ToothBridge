# ML-KEM-768 reference implementation (PQC_PLAN.md batch 2).
#
# The vendored PQClean tree is compiled as-is; pqc.cpp is the only wrapper
# exposed to the rest of the firmware. Keep the source list explicit so a
# newer PQClean drop is a reviewable diff.

idf_component_register(
    SRCS
        "pqc.cpp"
        "pqc_randombytes.c"
        "common/fips202.c"
        "mlkem768/cbd.c"
        "mlkem768/indcpa.c"
        "mlkem768/kem.c"
        "mlkem768/ntt.c"
        "mlkem768/poly.c"
        "mlkem768/polyvec.c"
        "mlkem768/reduce.c"
        "mlkem768/symmetric-shake.c"
        "mlkem768/verify.c"
    INCLUDE_DIRS
        "."
        "common"
        "mlkem768"
    REQUIRES esp_hw_support
)

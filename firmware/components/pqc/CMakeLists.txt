# PQClean reference implementations (docs/PQC.md "旧套件（兼容窗口）" and "Suite 2").
#
# The vendored PQClean trees are compiled as-is; the pqc*.cpp files are the
# only wrappers exposed to the rest of the firmware. Keep the source list
# explicit so a newer PQClean drop is a reviewable diff. ML-KEM-768 and
# ML-KEM-1024 define the same KYBER_* macros and therefore live in separate
# translation units.

idf_component_register(
    SRCS
        "pqc.cpp"
        "pqc_kem1024.cpp"
        "pqc_mldsa65.cpp"
        "pqc_worker.cpp"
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
        "mlkem1024/cbd.c"
        "mlkem1024/indcpa.c"
        "mlkem1024/kem.c"
        "mlkem1024/ntt.c"
        "mlkem1024/poly.c"
        "mlkem1024/polyvec.c"
        "mlkem1024/reduce.c"
        "mlkem1024/symmetric-shake.c"
        "mlkem1024/verify.c"
        "mldsa65/ntt.c"
        "mldsa65/packing.c"
        "mldsa65/poly.c"
        "mldsa65/polyvec.c"
        "mldsa65/reduce.c"
        "mldsa65/rounding.c"
        "mldsa65/sign.c"
        "mldsa65/symmetric-shake.c"
    INCLUDE_DIRS
        "."
        "common"
    REQUIRES esp_hw_support toothRng
    PRIV_REQUIRES secureMem
)

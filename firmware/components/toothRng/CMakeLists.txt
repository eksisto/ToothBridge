# Firmware RNG source selection.
#
# Software-crypto builds keep esp_fill_random() and do not depend on
# esp-cryptoauthlib. ATECC builds only compile the atcab_random() backend.

if(CONFIG_TOOTHPASTE_SOFTWARE_CRYPTO)
    set(tooth_rng_srcs "toothRng_soft.cpp")
    set(tooth_rng_requires "esp_hw_support")
else()
    set(tooth_rng_srcs "toothRng_atecc.cpp")
    set(tooth_rng_requires "esp-cryptoauthlib")
endif()

idf_component_register(
    SRCS "toothRng_status.c" ${tooth_rng_srcs}
    INCLUDE_DIRS "."
    REQUIRES ${tooth_rng_requires}
)

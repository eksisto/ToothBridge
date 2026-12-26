# The storage stack is only compiled into the MSC / file-transfer build. Other
# variants keep the component in the build graph so its headers stay reachable,
# but get no sources (and therefore no XTS, FatFS or esp_partition code).
#
# Register exactly once. A second idf_component_register() call in the same
# CMakeLists.txt overwrites the recorded REQUIRES of the first one, which
# silently drops mbedtls/esp_partition include directories. Conditioning SRCS
# instead keeps a single registration for every variant.

# Which storage sources are platform-neutral. Shared with tools/test_storage.sh
# so the host tests compile the same list the device does.
include(${CMAKE_CURRENT_LIST_DIR}/storage_sources.cmake)

if(CONFIG_TOOTHPASTE_MSC_SPIKE)
    list(TRANSFORM STORAGE_PORTABLE_SRC PREPEND "${CMAKE_CURRENT_LIST_DIR}/")
    # Only these four need IDF; the host build replaces them with shims.
    set(storage_srcs
        ${STORAGE_PORTABLE_SRC}
        "${CMAKE_CURRENT_LIST_DIR}/src/MbedTlsCrypto.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/PartitionFlashRegion.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/StorageCryptoSelfTest.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/StorageManagerDevice.cpp"
    )
else()
    set(storage_srcs "")
endif()

# REQUIRES (not PRIV_REQUIRES) is required here: MbedTlsCrypto.h and
# PartitionFlashRegion.h include mbedtls/ and esp_partition/ headers, so the
# include directories have to propagate to consumers of this component.
#
# arduino-esp32 is PRIV_REQUIRES: it is used by KeyStore.cpp (Preferences/NVS)
# and nothing in this component's public headers includes an Arduino header, so
# the include path does not need to reach consumers. Keeping it private is what
# lets KeyStore.h stay platform-neutral for the host tests.
#
# SDMMC and GPIO are only needed when the SD backend is enabled. Conditioning the
# list keeps HID-only images from pulling those components into the build graph.
set(storage_priv_requires arduino-esp32 toothRng secureMem)
if(CONFIG_TOOTHBRIDGE_SD_ENABLE)
    list(APPEND storage_priv_requires esp_driver_sdmmc sdmmc esp_driver_gpio)
endif()
if(CONFIG_TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC)
    # esp_hmac_calculate() lives in esp_hw_support.
    list(APPEND storage_priv_requires esp_hw_support)
endif()

idf_component_register(
    SRCS ${storage_srcs}
    INCLUDE_DIRS "include"
    REQUIRES mbedtls esp_partition
    PRIV_REQUIRES ${storage_priv_requires}
)

# The Kconfig choice is resolved in KeyStore.cpp only. Defining the macros on
# the component target keeps KeyStore.h platform-neutral for the host tests and
# keeps the key-block number out of every consumer.
if(CONFIG_TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC=1
        TOOTHBRIDGE_HMAC_KEY_ID=${CONFIG_TOOTHBRIDGE_KEYSTORE_EFUSE_HMAC_KEY_ID}
    )
endif()

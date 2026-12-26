# Automatically register all .c and .cpp files in this component
file(GLOB_RECURSE component_sources 
     "${CMAKE_CURRENT_LIST_DIR}/*.c"
     "${CMAKE_CURRENT_LIST_DIR}/*.cpp"
)

# Identity wrapping is a build-time optional feature: software builds and
# non-wrap ATECC builds must not link the wrap/KEK code at all.
if(NOT CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP)
    list(FILTER component_sources EXCLUDE REGEX
         "(^|/)(identity_wrap|identity_wrap_crypto_mbedtls|atecc_kek)\\.(c|cpp)$")
endif()

set(CRYPTO_REQUIRES "")
if(CONFIG_TOOTHPASTE_ATECC_IDENTITY_WRAP)
    list(APPEND CRYPTO_REQUIRES esp-cryptoauthlib)
endif()

# Register the component with ESP-IDF
idf_component_register(
    SRCS ${component_sources}           # All source files found
    INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}"  # Header search path
    REQUIRES arduino-esp32 espHID SecureSession rgbRMT stateManager bt toothPacket mscSpike storage pqc toothRng ${CRYPTO_REQUIRES}
    PRIV_REQUIRES bootloader_support secureMem
)
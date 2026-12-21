# Automatically register all .c and .cpp files in this component
file(GLOB_RECURSE component_sources
     "${CMAKE_CURRENT_LIST_DIR}/*.c"
     "${CMAKE_CURRENT_LIST_DIR}/*.cpp"
)

if(CONFIG_TOOTHPASTE_SOFTWARE_CRYPTO)
    set(CRYPTO_REQUIRES "")
else()
    set(CRYPTO_REQUIRES "esp-cryptoauthlib")
endif()

idf_component_register(
    SRCS ${component_sources}
    INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}"
    REQUIRES arduino-esp32 nvs_flash toothPacket stateManager espHID rgbRMT toothRng ${CRYPTO_REQUIRES}
)

if(CONFIG_TOOTHPASTE_SOFTWARE_CRYPTO)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC USE_SOFTWARE_CRYPTO)
endif()

# Off by default: prints the ECDH shared secret and the session salt (Kconfig help).
if(CONFIG_TOOTHPASTE_LOG_UNSAFE_CRYPTO_SECRETS)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC LOG_UNSAFE_CRYPTO_SECRETS)
endif()
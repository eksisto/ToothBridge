# The storage stack is only compiled into the MSC / file-transfer build. Other
# variants keep the component in the build graph so its headers stay reachable,
# but get no sources.
#
# Register exactly once. A second idf_component_register() call in the same
# CMakeLists.txt overwrites the recorded REQUIRES of the first one, which
# silently drops the dependency include directories. Conditioning SRCS instead
# keeps a single registration for every variant.
if(CONFIG_TOOTHPASTE_MSC_SPIKE)
    # Platform-neutral sources come from the shared list that
    # tools/test_storage.sh also reads.
    include(${CMAKE_CURRENT_LIST_DIR}/storage_sources.cmake)
    list(TRANSFORM STORAGE_PORTABLE_SRC PREPEND "${CMAKE_CURRENT_LIST_DIR}/")

    set(storage_srcs
        ${STORAGE_PORTABLE_SRC}
        "${CMAKE_CURRENT_LIST_DIR}/src/MbedTlsCrypto.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/StorageCryptoSelfTest.cpp"
    )
else()
    set(storage_srcs "")
endif()

# REQUIRES (not PRIV_REQUIRES): MbedTlsCrypto.h includes mbedtls/ headers, so
# the include directories have to propagate to consumers of this component.
idf_component_register(
    SRCS ${storage_srcs}
    INCLUDE_DIRS "include"
    REQUIRES mbedtls
)

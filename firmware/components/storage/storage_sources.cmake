# Which storage sources are platform-neutral.
#
# Two builds consume this list: the firmware component (CMakeLists.txt in this
# directory) and tools/test_storage.sh, which compiles the same files natively
# against an OpenSSL crypto backend. Keeping the list in one file is what makes
# "the host tests run the same code as the device" true rather than aspirational:
# a new source file is added here once and shows up in both.
#
# Files that need IDF (MbedTlsCrypto.cpp) are listed separately by each build,
# because each replaces them with a host shim.
set(STORAGE_PORTABLE_SRC
    src/SecureBlockDevice.cpp
    src/StorageCrypto.cpp
    src/VolumeHeader.cpp
)

# Which storage sources are platform-neutral.
#
# Two builds consume this list: the firmware component (the CMakeLists.txt in
# this directory) and tools/test_storage.sh, which compiles the same files
# natively against an OpenSSL crypto backend. Keeping the list in one file is
# what makes "the host tests run the same code as the device" true rather than
# aspirational: a new source file is added here once and shows up in both.
#
# Files that need IDF (MbedTlsCrypto.cpp, PartitionFlashRegion.cpp) are listed
# separately by each build, because they are replaced by host shims.
set(STORAGE_PORTABLE_SRC
    src/CardWatcher.cpp
    src/InternalBackend.cpp
    src/KeyStore.cpp
    src/SdBackend.cpp
    src/SecureBlockDevice.cpp
    src/StagingArea.cpp
    src/StorageCrypto.cpp
    src/StorageError.cpp
    src/StorageManager.cpp
    src/VolumeHeader.cpp
)

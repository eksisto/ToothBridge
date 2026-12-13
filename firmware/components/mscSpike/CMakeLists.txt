set(msc_spike_srcs
    "mscSpike.cpp"
    "mscSpikeDiskio.cpp"
    "mscSpikeTestFiles.cpp"
)

set(msc_spike_register_args
    INCLUDE_DIRS "."
    REQUIRES esp_tinyusb espressif__tinyusb fatfs mbedtls esp_timer storage
)

if(CONFIG_TOOTHPASTE_MSC_SPIKE)
    # The storage paths only exist in the MSC build. The HID-only build keeps
    # mscSpike.cpp, which carries the public entry points and their stubs.
    list(APPEND msc_spike_srcs
        "mscSpikeMsc.cpp"
        "mscSpikeStorage.cpp"
        "mscSpikeTransfer.cpp"
    )
    # TinyUSB's MSC class calls tud_msc_*_cb() by symbol. This archive is
    # scanned before the TinyUSB objects that reference them, and that first
    # scan only pulls mscSpike.cpp for its public entry points, so the callbacks
    # in mscSpikeMsc.cpp would stay undefined. Force-link the whole archive.
    list(APPEND msc_spike_register_args WHOLE_ARCHIVE)
endif()

idf_component_register(
    SRCS ${msc_spike_srcs}
    ${msc_spike_register_args}
)

if(CONFIG_TOOTHPASTE_MSC_SPIKE)
    # Enable the MSC class inside the TinyUSB library without enabling
    # CONFIG_TINYUSB_MSC_ENABLED in Kconfig. That keeps esp_tinyusb's own
    # tusb_msc_storage.c out of the build, so this component owns the MSC
    # callbacks (and can make the LUN read-only).
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        CONFIG_TINYUSB_MSC_ENABLED=1
        CONFIG_TINYUSB_MSC_BUFSIZE=4096
    )

    idf_component_get_property(tusb_lib espressif__tinyusb COMPONENT_LIB)
    if(NOT tusb_lib)
        idf_component_get_property(tusb_lib tinyusb COMPONENT_LIB)
    endif()
    if(tusb_lib)
        target_compile_definitions(${tusb_lib} PRIVATE
            CONFIG_TINYUSB_MSC_ENABLED=1
            CONFIG_TINYUSB_MSC_BUFSIZE=4096
        )
    else()
        message(WARNING "mscSpike: TinyUSB library target not found; MSC class will not be compiled")
    endif()
endif()

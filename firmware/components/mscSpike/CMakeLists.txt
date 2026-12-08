idf_component_register(
    SRCS "mscSpike.cpp" "mscSpikeDiskio.cpp" "mscSpikeTestFiles.cpp"
    INCLUDE_DIRS "."
    REQUIRES esp_tinyusb espressif__tinyusb fatfs mbedtls esp_timer storage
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

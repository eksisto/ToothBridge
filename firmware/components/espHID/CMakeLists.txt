# Automatically register all .c and .cpp files in this component
file(GLOB_RECURSE component_sources
     "${CMAKE_CURRENT_LIST_DIR}/*.c"
     "${CMAKE_CURRENT_LIST_DIR}/*.cpp"
)

# Register the component with ESP-IDF
idf_component_register(
    SRCS ${component_sources}           # All source files found
    INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}" # Header search path
    REQUIRES arduino-esp32 esp_tinyusb espressif__tinyusb esp_driver_gpio IDF_USB toothPacket mscSpike
)

if(CONFIG_TOOTHPASTE_MSC_SPIKE)
    # Must match the definition applied to the TinyUSB library in mscSpike/CMakeLists.txt,
    # otherwise tusb_config.h would compile this component with CFG_TUD_MSC=0 and the
    # MSC descriptor would be missing from the composite configuration.
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        CONFIG_TINYUSB_MSC_ENABLED=1
        CONFIG_TINYUSB_MSC_BUFSIZE=4096
    )
endif()

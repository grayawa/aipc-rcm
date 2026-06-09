set(embed_files)

if(CONFIG_AIPC_UPLOAD_PAYLOAD)
    if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/payload.bin")
        message(FATAL_ERROR "CONFIG_AIPC_UPLOAD_PAYLOAD is enabled, but main/payload.bin is missing")
    endif()
    list(APPEND embed_files "payload.bin")
endif()

if(CONFIG_AIPC_BOOT_AIPC_IPL)
    foreach(required_bin ddr_init.bin ipl.bin)
        if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/${required_bin}")
            message(FATAL_ERROR "CONFIG_AIPC_BOOT_AIPC_IPL is enabled, but main/${required_bin} is missing.")
        endif()
        list(APPEND embed_files "${required_bin}")
    endforeach()
endif()

idf_component_register(
    SRCS
        "main.c"
        "ak7802_protocol.c"
        "ak7802_usbboot.c"
    INCLUDE_DIRS "."
    EMBED_FILES ${embed_files}
    REQUIRES usb esp_driver_gpio esp_timer
)

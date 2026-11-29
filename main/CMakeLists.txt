idf_component_register(
    SRCS
        "main.c"
        "app_prefs.c"
        "board_i2c.c"
        "board_display.c"
        "board_audio.c"
        "board_sdcard.c"
        "board_usb_hid.c"
        "board_wifi.c"
        "board_ble.c"
        "board_camera.c"
        "tts_engine.c"
        "stt_engine.c"
        "remote_display.c"
        "ssh_client.c"
        "pocketpy.c"
        "py_engine.c"
        "ui_editor.c"
        "ui_python.c"
        "ui_ssh_term.c"
        "ui_dashboard.c"
    INCLUDE_DIRS
        "."
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    PK_ENABLE_OS=0
    PK_ENABLE_THREADS=0
    PK_ENABLE_WATCHDOG=1
    PK_VM_STACK_SIZE=4096
)

set_source_files_properties(pocketpy.c PROPERTIES
    COMPILE_OPTIONS "-Wno-error;-Wno-int-to-pointer-cast;-Wno-pointer-to-int-cast;-Wno-unused-function;-Wno-unused-const-variable;-Wno-char-subscripts;-Wno-parentheses;-Wno-implicit-fallthrough;-Wno-format;-Wno-maybe-uninitialized"
)

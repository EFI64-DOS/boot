add_executable(BOOTX64.EFI src/main.c src/ohci_keyboard.c src/pe_loader.c)
target_include_directories(BOOTX64.EFI PRIVATE include ../efs/include)
target_link_libraries(BOOTX64.EFI PRIVATE boot_headers)
target_compile_definitions(BOOTX64.EFI PRIVATE GNU_EFI_USE_MS_ABI)
target_compile_options(BOOTX64.EFI PRIVATE ${COMMON_CFLAGS})
target_link_options(BOOTX64.EFI PRIVATE
        -subsystem:efi_application
        -entry:efi_main
)

cmake_minimum_required(VERSION 3.13)
project(usb_aio_handler C)

set(CMAKE_C_STANDARD 11)

# 内存预算：-Os + gc-sections，动态链接 musl
add_compile_options(-Os -Wall -Wextra -ffunction-sections -fdata-sections)
add_link_options(-Wl,--gc-sections)
add_compile_definitions(_GNU_SOURCE)

# mtp（uMTP-Responder）：单独 OBJECT 库，include 目录不外溢（mtp.h 等通用头名）
file(GLOB MTP_CORE_SRC src/funcs/mtp/*.c src/funcs/mtp/mtp_operations/*.c)
add_library(mtp_core OBJECT ${MTP_CORE_SRC})
target_include_directories(mtp_core PRIVATE src/funcs/mtp src)
# 三方代码，不修上游的风格告警
target_compile_options(mtp_core PRIVATE -Wno-unused-parameter -Wno-sign-compare -Wno-type-limits -Wno-missing-field-initializers)
target_link_libraries(mtp_core PRIVATE pthread)

# fido（fido_authn 协议层）：同样 OBJECT 库隔离通用头名（cbor.h/crypto.h/storage.h）
add_library(fido_core OBJECT
    src/funcs/fido/fido_module.c
    src/funcs/fido/fido_ui_ipc.c
    src/funcs/fido/ffs_hid.c
    src/funcs/fido/ctaphid.c
    src/funcs/fido/ctap2.c
    src/funcs/fido/u2f.c
    src/funcs/fido/u2f_attestation.c
    src/funcs/fido/cbor.c
    src/funcs/fido/crypto.c
    src/funcs/fido/storage.c
    src/funcs/fido/third_party/sha256.c
    src/funcs/fido/third_party/micro-ecc/uECC.c
)
target_include_directories(fido_core PRIVATE
    src/funcs/fido src/funcs/fido/third_party src/funcs/fido/third_party/micro-ecc src)
target_compile_definitions(fido_core PRIVATE uECC_PLATFORM=0)
target_link_libraries(fido_core PRIVATE pthread)

add_executable(usb_aio_handler
    src/main.c
    src/manager.c
    src/gadget.c
    src/ctl_sock.c
    src/ui_ipc.c
    src/aio_log.c
    src/aio_util.c
    src/func_table.c
    src/funcs/greeter/greeter.c
    src/funcs/epass/epass_module.c
    src/funcs/epass/responder.c
    src/funcs/epass/protocol.c
    src/funcs/epass/file_ops.c
    src/funcs/epass/functionfs_descriptors.c
    src/funcs/epass/io_utils.c
    src/funcs/epass/shell_exec.c
    src/funcs/epass/crc32.c
)
target_include_directories(usb_aio_handler PRIVATE src)
option(EPASS_OPERATOR_CATALOG "Enable the ePass Next operator catalog protocol" OFF)
if(EPASS_OPERATOR_CATALOG)
    target_compile_definitions(usb_aio_handler PRIVATE EPASS_OPERATOR_CATALOG)
endif()
target_link_libraries(usb_aio_handler pthread mtp_core fido_core)

add_executable(usbaioctl tools/usbaioctl.c)

# 可单独制包的后台应用，固件只安装服务和控制工具。
add_executable(usb_ble
    src/funcs/ble/ble_main.c
    src/funcs/ble/ble_module.c
    src/usb_plugin.c
    src/gadget.c
    src/aio_util.c
    src/aio_log.c
)
target_include_directories(usb_ble PRIVATE src)
target_link_libraries(usb_ble PRIVATE pthread)

install(TARGETS usb_aio_handler usbaioctl RUNTIME DESTINATION sbin)

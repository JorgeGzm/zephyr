# Copyright (c) 2026 Jorge Guzman
# SPDX-License-Identifier: Apache-2.0

if(NOT CONFIG_FP_HARDABI)
  message(FATAL_ERROR "The GD32W51x Wi-Fi library uses the hard-float ABI: "
                      "enable CONFIG_FPU (CONFIG_FP_HARDABI)")
endif()

include(${CMAKE_CURRENT_LIST_DIR}/sdk.cmake)

set(sdk ${GD32W51X_WIFI_SDK})
set(iot ${sdk}/NSPE/WIFI_IOT)
set(fw ${sdk}/NSPE/Firmware)
set(spl ${fw}/GD32W51x_standard_peripheral)

# Zephyr half: network interface, Wi-Fi management and the OS facade, built
# with the Zephyr headers only.
zephyr_library()
zephyr_library_sources(
  gd32w51x_wifi.c
  gd32w51x_wifi_os.c
)

# SDK half: the driver half that drives the library, and the SDK sources the
# library needs, built with the SDK headers. It uses the CMSIS headers and
# peripheral library of the SDK, which the library was validated with and
# which differ from the ones of the hal_gigadevice module (eFuse API of the
# RF calibration, PKCAU, PLLDIG). It is built as a library of its own,
# linked into one object whose only global symbols are the ones the rest of
# the image uses (keep_symbols.cmake): its peripheral library stays private.
set(own_srcs gd32w51x_wifi_sdk.c)
set(vendor_srcs
  ${iot}/common/wrapper_os.c
  ${iot}/common/wakelock.c
  ${iot}/common/dlist.c
  # bsp_wlan.c includes bsp_gd32w51x.c
  ${iot}/bsp/bsp_wlan.c
  ${iot}/bsp/rf_efuse.c
)

foreach(f rcu pmu cau cau_aes hau hau_sha_md5 misc rtc exti dma efuse usart pkcau)
  list(APPEND vendor_srcs ${spl}/Source/gd32w51x_${f}.c)
endforeach()

# CMSIS DSP functions of the RF calibration of the MAC library
foreach(f arm_bitreversal arm_bitreversal2 arm_cfft_f32 arm_cfft_radix2_f32
          arm_cfft_radix4_f32 arm_cfft_radix8_f32 arm_common_tables arm_const_structs
          arm_cos_f32 arm_sin_cos_f32 arm_sin_f32)
  list(APPEND vendor_srcs ${fw}/CMSIS/DSP_Lib_v1.16.2/source/${f}.c)
endforeach()

set(sdk_incs
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${sdk}/config
  ${sdk}/ROM-EXPORT/source
  ${sdk}/ROM-EXPORT/platform
  ${iot}/app
  ${iot}/bsp
  ${iot}/common
  ${iot}/wifi
  ${fw}/CMSIS/GD/GD32W51x/Include
  ${fw}/CMSIS/ARM/cmsis
  ${fw}/CMSIS/DSP_Lib_v1.16.2/include
  ${spl}/Include
  ${spl}/Source
  ${fw}/GD32W51x_wifi_driver/osal
  ${fw}/GD32W51x_wifi_driver/inc
  ${fw}/GD32W51x_wifi_driver/cmn
  ${fw}/GD32W51x_wifi_driver/soc
)

# WPA3 (SAE): the big number and elliptic curve helpers of the library on
# the parts of the mbedTLS copy of the SDK they use, with its configuration.
# Its PKCAU acceleration is selected at run time (mbedtls_hwpka_flag), off:
# software.
if(CONFIG_WIFI_GD32W51X_WPA3)
  set(mbedtls ${iot}/network/mbedtls)
  list(APPEND sdk_incs ${mbedtls}/include ${mbedtls}/library)
  list(APPEND vendor_srcs ${iot}/wifi/wpas_sae_crypto_mbedtls.c)
  foreach(f bignum bignum_core ecp ecp_curves constant_time platform platform_util)
    list(APPEND vendor_srcs ${mbedtls}/library/${f}.c)
  endforeach()
else()
  list(APPEND own_srcs gd32w51x_wifi_nosae.c)
endif()

add_library(gd32w51x_wifi_sdk STATIC EXCLUDE_FROM_ALL ${own_srcs} ${vendor_srcs})
target_link_libraries(gd32w51x_wifi_sdk PRIVATE zephyr_interface)

# The library is built with int-sized enums (-fno-short-enums, like the whole
# vendor demo), while the Zephyr ARM toolchain uses variable size enums:
# everything that shares the structures of the library must use int-sized
# enums too. Only plain types cross to the Zephyr half.
#
# The SDK directories go in with -iquote: the SDK has headers named like
# system ones (malloc.h, ...) which must not shadow the C library.
set(sdk_opts
  -DPLATFORM_OS_ZEPHYR
  -fno-short-enums
  -include${CMAKE_CURRENT_SOURCE_DIR}/gd32w51x_wifi_sdk_prefix.h
)
foreach(dir ${sdk_incs})
  list(APPEND sdk_opts -iquote${dir})
endforeach()
target_compile_options(gd32w51x_wifi_sdk PRIVATE ${sdk_opts})

# The SDK sources are not warning-clean
set_property(SOURCE ${vendor_srcs} APPEND PROPERTY COMPILE_OPTIONS
  -Wno-undef -Wno-format -Wno-format-security -Wno-shadow -Wno-strict-prototypes -Wno-unused-function
  -Wno-unused-variable -Wno-unused-but-set-variable -Wno-double-promotion
  -Wno-return-type
)

# The MAC library. Some of its printf() calls run in interrupt context: a copy
# with them renamed to gd32w51x_wifi_printf() (to printk) is linked instead.
set(lib_in ${sdk}/${GD32W51X_WIFI_LIB})
set(lib_out ${CMAKE_CURRENT_BINARY_DIR}/libgd32w51x_wifi.a)

add_custom_command(
  OUTPUT ${lib_out}
  COMMAND ${CMAKE_OBJCOPY} --redefine-sym printf=gd32w51x_wifi_printf ${lib_in} ${lib_out}
  DEPENDS ${lib_in}
  COMMENT "Renaming printf in libgd32w51x_wifi.a"
)

# One object with the SDK half, its private symbols made local
set(sdk_partial ${CMAKE_CURRENT_BINARY_DIR}/gd32w51x_wifi_sdk_partial.o)
set(sdk_object ${CMAKE_CURRENT_BINARY_DIR}/gd32w51x_wifi_sdk.o)
set(sdk_keep ${CMAKE_CURRENT_BINARY_DIR}/gd32w51x_wifi_sdk_keep.txt)
set(sdk_lib ${CMAKE_CURRENT_BINARY_DIR}/libgd32w51x_wifi_sdk_local.a)

add_custom_command(
  OUTPUT ${sdk_lib}
  COMMAND ${CMAKE_LINKER} -r --whole-archive $<TARGET_FILE:gd32w51x_wifi_sdk>
          -o ${sdk_partial}
  COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DOBJ=${sdk_partial} -DBLOB=${lib_in}
          -DOUT=${sdk_keep} -P ${CMAKE_CURRENT_SOURCE_DIR}/keep_symbols.cmake
  COMMAND ${CMAKE_OBJCOPY} --keep-global-symbols=${sdk_keep} ${sdk_partial} ${sdk_object}
  COMMAND ${CMAKE_COMMAND} -E remove -f ${sdk_lib}
  COMMAND ${CMAKE_AR} rcs ${sdk_lib} ${sdk_object}
  DEPENDS gd32w51x_wifi_sdk ${lib_in} ${CMAKE_CURRENT_SOURCE_DIR}/keep_symbols.cmake
  COMMENT "Linking the SDK half of the GD32W51x Wi-Fi driver"
)

add_custom_target(gd32w51x_wifi_libs DEPENDS ${sdk_lib} ${lib_out})
add_dependencies(${ZEPHYR_CURRENT_LIBRARY} gd32w51x_wifi_libs)

zephyr_library_link_libraries(${sdk_lib} ${lib_out})

# The int-sized enums of the SDK half are deliberate (see above), as in the
# link of the vendor demo
zephyr_link_libraries(-Wl,--no-enum-size-warning)

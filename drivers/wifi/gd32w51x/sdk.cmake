# Copyright (c) 2026 Jorge Guzman
# SPDX-License-Identifier: Apache-2.0

# Locates the GigaDevice GD32W51x Wi-Fi SDK and sets GD32W51X_WIFI_SDK.
#
# By default the SDK is fetched at configure time into the user cache,
# pinned to a validated commit: a shallow fetch of that commit only, since
# the full history is about 290 MB. The copy survives pristine builds and
# carries the patches of patches/ (the stamp file records which ones).
# CONFIG_WIFI_GD32W51X_SDK_PATH overrides it with a local copy, which must
# already carry these patches.
#
# The MAC firmware is the prebuilt libgd32w51x_wifi.a: the driver depends
# on its ABI (structure layout, sys_* facade), so the commit is pinned and
# the checksum of the library is checked.

set(GD32W51X_WIFI_SDK_URL https://github.com/Jue2026/GD32W51x_WIFI_SDK.git)
set(GD32W51X_WIFI_SDK_VERSION 5e33e005b08fc2f79a2e1166d454af8cbf24aba5)
set(GD32W51X_WIFI_LIB NSPE/WIFI_IOT/lib/GCC/libgd32w51x_wifi.a)
set(GD32W51X_WIFI_LIB_SHA256
    314090d0a9fb5c792a48f541ed220db85d29fd3a2b2b3c0b013fd4db13fef2ea)

file(GLOB GD32W51X_WIFI_PATCHES ${CMAKE_CURRENT_LIST_DIR}/patches/*.patch)
list(SORT GD32W51X_WIFI_PATCHES)

if(CONFIG_WIFI_GD32W51X_SDK_PATH STREQUAL "")
  set(sdk ${USER_CACHE_DIR}/gd32w51x_wifi_sdk/${GD32W51X_WIFI_SDK_VERSION})

  set(patch_ids "")
  foreach(patch ${GD32W51X_WIFI_PATCHES})
    file(SHA256 ${patch} id)
    string(APPEND patch_ids "${id}\n")
  endforeach()

  set(stamp_ok FALSE)
  if(EXISTS ${sdk}/.zephyr-patches)
    file(READ ${sdk}/.zephyr-patches stamp)
    if(stamp STREQUAL patch_ids)
      set(stamp_ok TRUE)
    endif()
  endif()

  if(NOT stamp_ok)
    # Fetch and patch in a temporary directory, renamed at the end: an
    # interrupted or failed fetch leaves no SDK to build from.
    message(STATUS "Fetching the GigaDevice GD32W51x Wi-Fi SDK "
                   "(${GD32W51X_WIFI_SDK_VERSION})")
    find_package(Git REQUIRED)
    set(tmp ${sdk}.tmp)
    file(REMOVE_RECURSE ${tmp} ${sdk})
    execute_process(COMMAND ${GIT_EXECUTABLE} init --quiet ${tmp}
                    RESULT_VARIABLE ret)
    foreach(try RANGE 1 5)
      execute_process(
        COMMAND ${GIT_EXECUTABLE} -C ${tmp} fetch --quiet --depth 1
                ${GD32W51X_WIFI_SDK_URL} ${GD32W51X_WIFI_SDK_VERSION}
        RESULT_VARIABLE ret)
      if(ret EQUAL 0)
        break()
      endif()
    endforeach()
    if(NOT ret EQUAL 0)
      file(REMOVE_RECURSE ${tmp})
      message(FATAL_ERROR "Cannot fetch ${GD32W51X_WIFI_SDK_URL} "
                          "${GD32W51X_WIFI_SDK_VERSION}")
    endif()
    execute_process(COMMAND ${GIT_EXECUTABLE} -C ${tmp} checkout --quiet FETCH_HEAD
                    RESULT_VARIABLE ret)
    foreach(patch ${GD32W51X_WIFI_PATCHES})
      if(ret EQUAL 0)
        execute_process(COMMAND ${GIT_EXECUTABLE} -C ${tmp} apply ${patch}
                        RESULT_VARIABLE ret)
      endif()
    endforeach()
    if(NOT ret EQUAL 0)
      file(REMOVE_RECURSE ${tmp})
      message(FATAL_ERROR "Cannot check out or patch the GD32W51x Wi-Fi SDK")
    endif()
    file(WRITE ${tmp}/.zephyr-patches "${patch_ids}")
    file(RENAME ${tmp} ${sdk})
  endif()
else()
  set(sdk ${CONFIG_WIFI_GD32W51X_SDK_PATH})
  file(STRINGS ${sdk}/NSPE/WIFI_IOT/common/wrapper_os.h zephyr_port
       REGEX "PLATFORM_OS_ZEPHYR")
  if(NOT zephyr_port)
    message(FATAL_ERROR
      "${sdk} lacks the Zephyr patches: apply them with\n"
      "  git -C ${sdk} apply ${CMAKE_CURRENT_LIST_DIR}/patches/*.patch")
  endif()
endif()

if(NOT EXISTS ${sdk}/${GD32W51X_WIFI_LIB})
  message(FATAL_ERROR "${sdk}/${GD32W51X_WIFI_LIB} not found")
endif()

# Another build of the library may build, but its ABI is unknown: say so
# instead of failing later in a way that does not point at the cause.
file(SHA256 ${sdk}/${GD32W51X_WIFI_LIB} lib_sha256)
if(NOT lib_sha256 STREQUAL GD32W51X_WIFI_LIB_SHA256)
  message(WARNING "${GD32W51X_WIFI_LIB} is not the validated build "
                  "(sha256 ${GD32W51X_WIFI_LIB_SHA256})")
endif()

set(GD32W51X_WIFI_SDK ${sdk})

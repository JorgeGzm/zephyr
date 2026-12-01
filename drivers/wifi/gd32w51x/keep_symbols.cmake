# Copyright (c) 2026 Jorge Guzman
# SPDX-License-Identifier: Apache-2.0

# cmake -DNM=<nm> -DOBJ=<partial link> -DBLOB=<library> -DOUT=<list> -P keep_symbols.cmake
#
# Lists the global symbols of the SDK half (OBJ) that the rest of the image
# uses: the ones the prebuilt MAC library leaves undefined and the
# gd32w51x_wifi_sdk_* entry points of the Zephyr half. objcopy keeps them
# global and makes every other symbol of the SDK half local, the vendor
# peripheral library among them, so that it cannot clash with the copy of
# the hal_gigadevice module.

cmake_minimum_required(VERSION 3.20)

execute_process(COMMAND ${NM} --defined-only --extern-only ${OBJ}
                OUTPUT_VARIABLE defined RESULT_VARIABLE ret)
if(NOT ret EQUAL 0)
  message(FATAL_ERROR "${NM} failed on ${OBJ}")
endif()

execute_process(COMMAND ${NM} --undefined-only ${BLOB}
                OUTPUT_VARIABLE undefined RESULT_VARIABLE ret)
if(NOT ret EQUAL 0)
  message(FATAL_ERROR "${NM} failed on ${BLOB}")
endif()

string(REGEX MATCHALL "U [A-Za-z_][A-Za-z0-9_]*" undefined "${undefined}")
string(REPLACE "U " "" undefined "${undefined}")

string(REGEX MATCHALL "[A-Za-z] [A-Za-z_][A-Za-z0-9_]*\n" defined "${defined}")
set(keep "")
foreach(entry ${defined})
  string(REGEX REPLACE "^[A-Za-z] " "" sym "${entry}")
  string(STRIP "${sym}" sym)
  if(sym MATCHES "^gd32w51x_wifi_sdk_" OR sym IN_LIST undefined)
    string(APPEND keep "${sym}\n")
  endif()
endforeach()

file(WRITE ${OUT} "${keep}")

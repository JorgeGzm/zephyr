# Copyright (c) 2026 Jorge Guzman
# SPDX-License-Identifier: Apache-2.0

# The on-board GD-Link (CMSIS-DAP, SWD) needs the GigaDevice OpenOCD, which
# has the gd32w51x flash driver:
#   west flash --openocd /path/to/gigadevice/openocd
#   west debug --openocd /path/to/gigadevice/openocd
# The board ships with TrustZone disabled (TZEN = 0): the flash is at its
# Non-secure alias (0x08000000), where the ELF is linked.
board_runner_args(openocd "--cmd-load=flash write_image erase")
board_runner_args(jlink "--device=GD32W515PI" "--iface=swd" "--speed=4000")

include(${ZEPHYR_BASE}/boards/common/openocd.board.cmake)
include(${ZEPHYR_BASE}/boards/common/jlink.board.cmake)

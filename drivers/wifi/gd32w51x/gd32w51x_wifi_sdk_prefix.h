/*
 * Copyright (c) 2026 Jorge Guzman
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Included first in every SDK side unit of the Wi-Fi driver (CMakeLists.txt),
 * after the Zephyr configuration macros. The SDK configuration headers test
 * some CONFIG_* names of their own that Zephyr also defines: drop the Zephyr
 * ones, which the SDK sources do not use.
 */

#ifndef ZEPHYR_DRIVERS_WIFI_GD32W51X_GD32W51X_WIFI_SDK_PREFIX_H_
#define ZEPHYR_DRIVERS_WIFI_GD32W51X_GD32W51X_WIFI_SDK_PREFIX_H_

#undef CONFIG_BOARD
#undef CONFIG_LITTLE_ENDIAN

#endif /* ZEPHYR_DRIVERS_WIFI_GD32W51X_GD32W51X_WIFI_SDK_PREFIX_H_ */

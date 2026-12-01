/*
 * Copyright (c) 2026 Jorge Guzman
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Zephyr flavour of the OS wrapper types of the GigaDevice GD32W51x Wi-Fi
 * SDK. The SDK header NSPE/WIFI_IOT/common/wrapper_os.h includes this file
 * when PLATFORM_OS_ZEPHYR is defined (see patches/), in place of
 * os/wrapper_freertos.h.
 *
 * The prebuilt libgd32w51x_wifi.a was compiled against the FreeRTOS
 * wrapper: every type it stores in its own structures must keep the size it
 * has there. The semaphore, mutex, timer and queue handles are pointers in
 * both; os_task_t (a FreeRTOS StaticTask_t there) only ever reaches
 * sys_task_create() as a NULL static TCB.
 *
 * Only C library headers here: the SDK sources that include it are built
 * without the Zephyr headers.
 */

#ifndef ZEPHYR_DRIVERS_WIFI_GD32W51X_WRAPPER_ZEPHYR_H_
#define ZEPHYR_DRIVERS_WIFI_GD32W51X_WRAPPER_ZEPHYR_H_

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

#include "app_type.h"

/*
 * Task priorities as the SDK sees them: 0 (idle) .. 55, a higher value is
 * more urgent; the values are those of the FreeRTOS wrapper, which the
 * prebuilt library was compiled with.
 */
#define TASK_PRIO_APP_BASE  16
#define TASK_PRIO_WIFI_BASE 16
#define TASK_PRIO_IDLE      0
#define TASK_PRIO_HIGHER(n) (n)
#define TASK_PRIO_LOWER(n)  (-(n))

/* The SDK counts time in milliseconds, one per FreeRTOS tick */
#define OS_TICK_RATE_HZ 1000
#define OS_MS_PER_TICK  1

#define SYS_SVC_HANDLER
#define SYS_PENDSV_HANDLER
#define SYS_SYSTICK_HANDLER

#define sys_int_enter()
#define sys_int_exit()

typedef void *os_sema_t;
typedef void *os_mutex_t;
typedef void *os_timer_t;
typedef void *os_queue_t;

/* Only used as the (always NULL) static TCB of sys_task_create() */
typedef void *os_task_t;

typedef void (*task_func_t)(void *argv);
typedef void (*timer_func_t)(void *p_tmr, void *p_arg);

#endif /* ZEPHYR_DRIVERS_WIFI_GD32W51X_WRAPPER_ZEPHYR_H_ */

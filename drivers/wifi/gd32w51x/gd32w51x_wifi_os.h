/*
 * Copyright (c) 2026 Jorge Guzman
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The sys_* OS facade of the GigaDevice GD32W51x Wi-Fi SDK, as declared by
 * NSPE/WIFI_IOT/common/wrapper_os.h, without the SDK headers: the facade
 * (gd32w51x_wifi_os.c) is built with the Zephyr headers, which collide with
 * the SDK ones. gd32w51x_wifi_sdk.c includes both this file and
 * wrapper_os.h, so the compiler checks that the declarations agree.
 */

#ifndef ZEPHYR_DRIVERS_WIFI_GD32W51X_GD32W51X_WIFI_OS_H_
#define ZEPHYR_DRIVERS_WIFI_GD32W51X_GD32W51X_WIFI_OS_H_

#include <stddef.h>
#include <stdint.h>

/* Return values of the facade (wrapper_os.h) */
#define GD32W51X_WIFI_OS_OK      0
#define GD32W51X_WIFI_OS_ERROR   (-1)
#define GD32W51X_WIFI_OS_TIMEOUT (-2)

/* Same types as wrapper_zephyr.h */
typedef void *os_sema_t;
typedef void *os_mutex_t;
typedef void *os_timer_t;
typedef void *os_queue_t;
typedef void *os_task_t;
typedef void (*task_func_t)(void *argv);
typedef void (*timer_func_t)(void *p_tmr, void *p_arg);

void *sys_malloc(size_t size);
void *sys_calloc(size_t count, size_t size);
void sys_mfree(void *ptr);
void *sys_realloc(void *mem, size_t size);
int32_t sys_free_heap_size(void);
int32_t sys_min_free_heap_size(void);
uint16_t sys_heap_block_size(void);
void sys_memset(void *s, uint8_t c, uint32_t count);
void sys_memcpy(void *des, const void *src, uint32_t n);
void sys_memmove(void *des, const void *src, uint32_t n);
int32_t sys_memcmp(const void *buf1, const void *buf2, uint32_t count);

void *sys_task_create(void *static_tcb, const uint8_t *name, uint32_t *stack_base,
		      uint32_t stack_size, uint32_t queue_size, uint32_t priority, task_func_t func,
		      void *ctx);
void sys_task_delete(void *task);
void sys_task_list(char *pwrite_buf);
int32_t sys_task_wait(uint32_t timeout_ms, void *msg_ptr);
int32_t sys_task_post(void *receiver_task, void *msg_ptr, uint8_t from_isr);
void sys_task_msg_flush(void *task);
int32_t sys_task_msg_num(void *task, uint8_t from_isr);
os_task_t *sys_idle_task_handle_get(void);
os_task_t *sys_timer_task_handle_get(void);
uint32_t sys_stack_free_get(void *task);
uint8_t sys_task_exist(const uint8_t *name);

int32_t sys_sema_init(os_sema_t *sema, int32_t init_val);
void sys_sema_free(os_sema_t *sema);
void sys_sema_up(os_sema_t *sema);
void sys_sema_up_from_isr(os_sema_t *sema);
int32_t sys_sema_down(os_sema_t *sema, uint32_t timeout_ms);

void sys_mutex_init(os_mutex_t *mutex);
void sys_mutex_free(os_mutex_t *mutex);
void sys_mutex_get(os_mutex_t *mutex);
void sys_mutex_put(os_mutex_t *mutex);

int32_t sys_queue_init(os_queue_t *queue, int32_t queue_size, uint32_t item_size);
void sys_queue_free(os_queue_t *queue);
int32_t sys_queue_post(os_queue_t *queue, void *msg);
int32_t sys_queue_fetch(os_queue_t *queue, void *msg, uint32_t timeout_ms, uint8_t is_blocking);

uint32_t sys_current_time_get(void);
uint32_t sys_time_get(void *p);
void sys_ms_sleep(uint32_t ms);
void sys_us_delay(uint32_t nus);
void sys_yield(void);
void sys_sched_lock(void);
void sys_sched_unlock(void);
int32_t sys_random_bytes_get(void *dst, uint32_t size);

void sys_timer_init(os_timer_t *timer, const uint8_t *name, uint32_t delay, uint8_t periodic,
		    timer_func_t func, void *arg);
void sys_timer_delete(os_timer_t *timer);
void sys_timer_start(os_timer_t *timer, uint8_t from_isr);
void sys_timer_start_ext(os_timer_t *timer, uint32_t delay, uint8_t from_isr);
uint8_t sys_timer_stop(os_timer_t *timer, uint8_t from_isr);
uint8_t sys_timer_pending(os_timer_t *timer);

void sys_os_init(void);
void sys_os_misc_init(void);
void sys_os_start(void);

#endif /* ZEPHYR_DRIVERS_WIFI_GD32W51X_GD32W51X_WIFI_OS_H_ */

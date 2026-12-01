/*
 * Copyright (c) 2026 Jorge Guzman
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Zephyr backend of the OS wrapper of the GigaDevice GD32W51x Wi-Fi SDK (the
 * sys_* facade declared in NSPE/WIFI_IOT/common/wrapper_os.h).
 *
 * The prebuilt libgd32w51x_wifi.a only reaches the OS through these
 * functions. Their behaviour follows os/wrapper_freertos.c of the SDK, which
 * the library was built and tested with:
 *
 *  - task stack sizes are given in 32-bit words;
 *  - each task created with a queue size gets a mailbox of pointer-sized
 *    messages: sys_task_post() copies the pointer msg_ptr points to and
 *    sys_task_wait() stores it back;
 *  - a timeout of 0 means "wait forever" for sys_sema_down(),
 *    sys_task_wait() and the blocking sys_queue_fetch();
 *  - sys_queue_post() and sys_task_post() never block;
 *  - sys_timer_stop() returns 1 on success;
 *  - timer callbacks run in thread context, in a thread standing for the
 *    FreeRTOS timer daemon (above the Wi-Fi tasks), and receive the timer
 *    handle and the user argument.
 *
 * The library has no critical section of its own (no cpsid, no basepri):
 * the Wi-Fi interrupts are ordinary kernel interrupts.
 */

#include <stdarg.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/sys_heap.h>

#include "gd32w51x_wifi_os.h"

LOG_MODULE_REGISTER(gd32w51x_wifi_os, CONFIG_WIFI_LOG_LEVEL);

#define GD32W51X_WIFI_MAX_TASKS 16
#define GD32W51X_WIFI_NAME_SIZE 16

/* Room for the exception and floating point frames of Zephyr */
#define GD32W51X_WIFI_STACK_MARGIN 512U

/* Wi-Fi base priority of the SDK (TASK_PRIO_WIFI_BASE), FreeRTOS timer daemon */
#define GD32W51X_WIFI_SDK_PRIO_BASE  16
#define GD32W51X_WIFI_SDK_PRIO_TIMER 20

#define GD32W51X_WIFI_TIMER_STACK 3072
#define GD32W51X_WIFI_TIMER_QUEUE 32

/* A task created by sys_task_create(), with its mailbox */
struct gd32w51x_wifi_task {
	struct k_thread thread;
	k_thread_stack_t *stack;
	struct k_msgq mbox;
	char *mbox_buf; /* NULL without a mailbox */
	task_func_t func;
	void *ctx;
	char name[GD32W51X_WIFI_NAME_SIZE];
	struct k_work reap;
};

/* A timer: the expiry (interrupt context) hands it to the timer thread */
struct gd32w51x_wifi_timer {
	sys_snode_t node;
	struct k_timer ktimer;
	uint32_t delay_ms;
	bool periodic;
	volatile bool active;
	volatile bool fire;
	volatile bool posted;
	timer_func_t func;
	void *arg;
};

extern struct k_heap _system_heap;

static struct gd32w51x_wifi_task *g_tasks[GD32W51X_WIFI_MAX_TASKS];
static struct k_spinlock g_tasks_lock;

static sys_slist_t g_timers = SYS_SLIST_STATIC_INIT(&g_timers);
static struct k_spinlock g_timers_lock;
K_MUTEX_DEFINE(g_timer_cb_lock);
K_MSGQ_DEFINE(g_timer_q, sizeof(struct gd32w51x_wifi_timer *), GD32W51X_WIFI_TIMER_QUEUE, 4);
K_THREAD_STACK_DEFINE(g_timer_stack, GD32W51X_WIFI_TIMER_STACK);
static struct k_thread g_timer_thread;
static atomic_t g_os_started;

/*
 * SDK priorities are 0 (idle) .. 55, a higher value is more urgent; Zephyr
 * preemptive priorities go the other way. The Wi-Fi base priority of the SDK
 * maps two levels above the lowest application priority, and each SDK level
 * above it one Zephyr level higher, down to the highest application priority.
 */
static int gd32w51x_wifi_prio(uint32_t prio)
{
	int zprio =
		K_LOWEST_APPLICATION_THREAD_PRIO - 2 - ((int)prio - GD32W51X_WIFI_SDK_PRIO_BASE);

	return CLAMP(zprio, K_HIGHEST_APPLICATION_THREAD_PRIO, K_LOWEST_APPLICATION_THREAD_PRIO);
}

static k_timeout_t gd32w51x_wifi_timeout(uint32_t timeout_ms)
{
	return timeout_ms == 0U ? K_FOREVER : K_MSEC(timeout_ms);
}

static struct gd32w51x_wifi_task *gd32w51x_wifi_task_find(void *task)
{
	k_tid_t tid = task == NULL ? k_current_get() : (k_tid_t)task;
	struct gd32w51x_wifi_task *found = NULL;
	k_spinlock_key_t key = k_spin_lock(&g_tasks_lock);

	for (int i = 0; i < GD32W51X_WIFI_MAX_TASKS; i++) {
		if (g_tasks[i] != NULL && &g_tasks[i]->thread == tid) {
			found = g_tasks[i];
			break;
		}
	}

	k_spin_unlock(&g_tasks_lock, key);
	return found;
}

static bool gd32w51x_wifi_task_register(struct gd32w51x_wifi_task *t)
{
	k_spinlock_key_t key = k_spin_lock(&g_tasks_lock);
	bool done = false;

	for (int i = 0; i < GD32W51X_WIFI_MAX_TASKS; i++) {
		if (g_tasks[i] == NULL) {
			g_tasks[i] = t;
			done = true;
			break;
		}
	}

	k_spin_unlock(&g_tasks_lock, key);
	return done;
}

static void gd32w51x_wifi_task_unregister(struct gd32w51x_wifi_task *t)
{
	k_spinlock_key_t key = k_spin_lock(&g_tasks_lock);

	for (int i = 0; i < GD32W51X_WIFI_MAX_TASKS; i++) {
		if (g_tasks[i] == t) {
			g_tasks[i] = NULL;
			break;
		}
	}

	k_spin_unlock(&g_tasks_lock, key);
}

/* Free a task whose thread has ended */
static void gd32w51x_wifi_task_free(struct gd32w51x_wifi_task *t)
{
	if (t->stack != NULL) {
		(void)k_thread_stack_free(t->stack);
	}

	k_free(t->mbox_buf);
	k_free(t);
}

/* A task that deleted itself is freed here, once its thread has ended */
static void gd32w51x_wifi_task_reap(struct k_work *work)
{
	struct gd32w51x_wifi_task *t = CONTAINER_OF(work, struct gd32w51x_wifi_task, reap);

	(void)k_thread_join(&t->thread, K_FOREVER);
	gd32w51x_wifi_task_free(t);
}

static void gd32w51x_wifi_task_exit(struct gd32w51x_wifi_task *t)
{
	gd32w51x_wifi_task_unregister(t);
	k_work_init(&t->reap, gd32w51x_wifi_task_reap);
	k_work_submit(&t->reap);
	k_thread_abort(k_current_get());
}

static void gd32w51x_wifi_task_entry(void *p1, void *p2, void *p3)
{
	struct gd32w51x_wifi_task *t = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	t->func(t->ctx);

	/* The entry function returned: same as sys_task_delete(NULL) */
	gd32w51x_wifi_task_exit(t);
}

static bool gd32w51x_wifi_timer_registered(struct gd32w51x_wifi_timer *t)
{
	struct gd32w51x_wifi_timer *it;

	SYS_SLIST_FOR_EACH_CONTAINER(&g_timers, it, node) {
		if (it == t) {
			return true;
		}
	}

	return false;
}

static void gd32w51x_wifi_timer_expiry(struct k_timer *ktimer)
{
	struct gd32w51x_wifi_timer *t = CONTAINER_OF(ktimer, struct gd32w51x_wifi_timer, ktimer);
	k_spinlock_key_t key = k_spin_lock(&g_timers_lock);
	bool post = false;

	if (t->active) {
		if (!t->periodic) {
			t->active = false;
		}

		t->fire = true;
		if (!t->posted) {
			t->posted = true;
			post = true;
		}
	}

	k_spin_unlock(&g_timers_lock, key);

	if (post && k_msgq_put(&g_timer_q, &t, K_NO_WAIT) != 0) {
		key = k_spin_lock(&g_timers_lock);
		t->posted = false;
		k_spin_unlock(&g_timers_lock, key);
	}
}

/*
 * Timer daemon. The callback runs with g_timer_cb_lock held: a timer deleted
 * from another thread waits for its running callback, while a callback may
 * delete its own timer (the mutex is recursive). Nothing touches the timer
 * after the callback.
 */
static void gd32w51x_wifi_timer_thread(void *p1, void *p2, void *p3)
{
	struct gd32w51x_wifi_timer *t;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		k_spinlock_key_t key;
		bool call = false;

		(void)k_msgq_get(&g_timer_q, &t, K_FOREVER);
		(void)k_mutex_lock(&g_timer_cb_lock, K_FOREVER);

		key = k_spin_lock(&g_timers_lock);
		if (gd32w51x_wifi_timer_registered(t)) {
			t->posted = false;
			call = t->fire;
			t->fire = false;
		}
		k_spin_unlock(&g_timers_lock, key);

		if (call) {
			t->func(t, t->arg);
		}

		(void)k_mutex_unlock(&g_timer_cb_lock);
	}
}

static void gd32w51x_wifi_timer_arm(struct gd32w51x_wifi_timer *t)
{
	k_timeout_t delay = K_MSEC(MAX(t->delay_ms, 1U));
	k_spinlock_key_t key;

	k_timer_stop(&t->ktimer);

	key = k_spin_lock(&g_timers_lock);
	t->fire = false;
	t->active = true;
	k_spin_unlock(&g_timers_lock, key);

	k_timer_start(&t->ktimer, delay, t->periodic ? delay : K_NO_WAIT);
}

/* Heap */

void *sys_malloc(size_t size)
{
	return k_malloc(size);
}

void *sys_calloc(size_t count, size_t size)
{
	return k_calloc(count, size);
}

void *sys_realloc(void *mem, size_t size)
{
	return k_realloc(mem, size);
}

void sys_mfree(void *ptr)
{
	k_free(ptr);
}

int32_t sys_free_heap_size(void)
{
	struct sys_memory_stats stats;

	if (sys_heap_runtime_stats_get(&_system_heap.heap, &stats) != 0) {
		return 0;
	}

	return (int32_t)stats.free_bytes;
}

int32_t sys_min_free_heap_size(void)
{
	struct sys_memory_stats stats;

	if (sys_heap_runtime_stats_get(&_system_heap.heap, &stats) != 0) {
		return 0;
	}

	return (int32_t)(stats.free_bytes + stats.allocated_bytes - stats.max_allocated_bytes);
}

uint16_t sys_heap_block_size(void)
{
	/* Chunk header and granularity of the Zephyr heap */
	return 16U;
}

/* Memory */

void sys_memset(void *s, uint8_t c, uint32_t count)
{
	memset(s, c, count);
}

void sys_memcpy(void *des, const void *src, uint32_t n)
{
	memcpy(des, src, n);
}

void sys_memmove(void *des, const void *src, uint32_t n)
{
	memmove(des, src, n);
}

int32_t sys_memcmp(const void *buf1, const void *buf2, uint32_t count)
{
	return memcmp(buf1, buf2, count);
}

/* Tasks */

void *sys_task_create(void *static_tcb, const uint8_t *name, uint32_t *stack_base,
		      uint32_t stack_size, uint32_t queue_size, uint32_t priority, task_func_t func,
		      void *ctx)
{
	size_t stack_bytes = stack_size * sizeof(uint32_t) + GD32W51X_WIFI_STACK_MARGIN;
	struct gd32w51x_wifi_task *t;

	/* The library never passes a static TCB or stack */
	ARG_UNUSED(static_tcb);
	ARG_UNUSED(stack_base);

	t = k_calloc(1, sizeof(*t));
	if (t == NULL) {
		return NULL;
	}

	strncpy(t->name, (const char *)name, sizeof(t->name) - 1);
	t->func = func;
	t->ctx = ctx;

	if (queue_size > 0U) {
		t->mbox_buf = k_malloc(queue_size * sizeof(void *));
		if (t->mbox_buf == NULL) {
			goto fail;
		}

		k_msgq_init(&t->mbox, t->mbox_buf, sizeof(void *), queue_size);
	}

	t->stack = k_thread_stack_alloc(stack_bytes, 0);
	if (t->stack == NULL) {
		goto fail;
	}

	(void)k_thread_create(&t->thread, t->stack, stack_bytes, gd32w51x_wifi_task_entry, t, NULL,
			      NULL, gd32w51x_wifi_prio(priority), 0, K_FOREVER);
	(void)k_thread_name_set(&t->thread, t->name);

	/* Registered before it runs: it may post to or wait on the mailbox at once */
	if (!gd32w51x_wifi_task_register(t)) {
		k_thread_abort(&t->thread);
		goto fail;
	}

	LOG_DBG("task %s: %u words, queue %u, priority %u -> %d", t->name, stack_size, queue_size,
		priority, gd32w51x_wifi_prio(priority));

	k_thread_start(&t->thread);
	return &t->thread;

fail:
	LOG_ERR("task %s (%u words) not created", t->name, stack_size);
	gd32w51x_wifi_task_free(t);
	return NULL;
}

void sys_task_delete(void *task)
{
	struct gd32w51x_wifi_task *t = gd32w51x_wifi_task_find(task);

	if (t == NULL) {
		return;
	}

	if (&t->thread == k_current_get()) {
		gd32w51x_wifi_task_exit(t);
	}

	/* Another task: k_thread_abort() returns once it has ended */
	gd32w51x_wifi_task_unregister(t);
	k_thread_abort(&t->thread);
	gd32w51x_wifi_task_free(t);
}

void sys_task_list(char *pwrite_buf)
{
	if (pwrite_buf != NULL) {
		*pwrite_buf = '\0';
	}
}

int32_t sys_task_wait(uint32_t timeout_ms, void *msg_ptr)
{
	struct gd32w51x_wifi_task *t = gd32w51x_wifi_task_find(NULL);

	if (t == NULL || t->mbox_buf == NULL) {
		return GD32W51X_WIFI_OS_ERROR;
	}

	if (k_msgq_get(&t->mbox, msg_ptr, gd32w51x_wifi_timeout(timeout_ms)) != 0) {
		return GD32W51X_WIFI_OS_TIMEOUT;
	}

	return GD32W51X_WIFI_OS_OK;
}

int32_t sys_task_post(void *receiver_task, void *msg_ptr, uint8_t from_isr)
{
	struct gd32w51x_wifi_task *t = gd32w51x_wifi_task_find(receiver_task);

	ARG_UNUSED(from_isr);

	if (t == NULL || t->mbox_buf == NULL) {
		return GD32W51X_WIFI_OS_ERROR;
	}

	return k_msgq_put(&t->mbox, msg_ptr, K_NO_WAIT) == 0 ? GD32W51X_WIFI_OS_OK
							     : GD32W51X_WIFI_OS_ERROR;
}

void sys_task_msg_flush(void *task)
{
	struct gd32w51x_wifi_task *t = gd32w51x_wifi_task_find(task);

	if (t != NULL && t->mbox_buf != NULL) {
		k_msgq_purge(&t->mbox);
	}
}

int32_t sys_task_msg_num(void *task, uint8_t from_isr)
{
	struct gd32w51x_wifi_task *t = gd32w51x_wifi_task_find(task);

	ARG_UNUSED(from_isr);

	if (t == NULL || t->mbox_buf == NULL) {
		return GD32W51X_WIFI_OS_ERROR;
	}

	return (int32_t)k_msgq_num_used_get(&t->mbox);
}

os_task_t *sys_idle_task_handle_get(void)
{
	return NULL;
}

os_task_t *sys_timer_task_handle_get(void)
{
	return NULL;
}

uint32_t sys_stack_free_get(void *task)
{
#if defined(CONFIG_THREAD_STACK_INFO) && defined(CONFIG_INIT_STACKS)
	k_tid_t tid = task == NULL ? k_current_get() : (k_tid_t)task;
	size_t unused;

	if (k_thread_stack_space_get(tid, &unused) == 0) {
		return unused / sizeof(uint32_t);
	}
#else
	ARG_UNUSED(task);
#endif

	return 0;
}

uint8_t sys_task_exist(const uint8_t *name)
{
	k_spinlock_key_t key = k_spin_lock(&g_tasks_lock);
	uint8_t found = 0;

	for (int i = 0; i < GD32W51X_WIFI_MAX_TASKS; i++) {
		if (g_tasks[i] != NULL && strncmp(g_tasks[i]->name, (const char *)name,
						  GD32W51X_WIFI_NAME_SIZE - 1) == 0) {
			found = 1;
			break;
		}
	}

	k_spin_unlock(&g_tasks_lock, key);
	return found;
}

/* Semaphores */

int32_t sys_sema_init(os_sema_t *sema, int32_t init_val)
{
	struct k_sem *s = k_malloc(sizeof(*s));

	if (s == NULL) {
		*sema = NULL;
		return GD32W51X_WIFI_OS_ERROR;
	}

	(void)k_sem_init(s, init_val, K_SEM_MAX_LIMIT);
	*sema = s;
	return GD32W51X_WIFI_OS_OK;
}

void sys_sema_free(os_sema_t *sema)
{
	if (sema != NULL && *sema != NULL) {
		k_free(*sema);
		*sema = NULL;
	}
}

void sys_sema_up(os_sema_t *sema)
{
	k_sem_give(*sema);
}

void sys_sema_up_from_isr(os_sema_t *sema)
{
	k_sem_give(*sema);
}

int32_t sys_sema_down(os_sema_t *sema, uint32_t timeout_ms)
{
	if (k_sem_take(*sema, gd32w51x_wifi_timeout(timeout_ms)) != 0) {
		return GD32W51X_WIFI_OS_TIMEOUT;
	}

	return GD32W51X_WIFI_OS_OK;
}

/* Mutexes (recursive, as k_mutex is) */

void sys_mutex_init(os_mutex_t *mutex)
{
	struct k_mutex *m = k_malloc(sizeof(*m));

	if (m != NULL) {
		(void)k_mutex_init(m);
	}

	*mutex = m;
}

void sys_mutex_free(os_mutex_t *mutex)
{
	if (mutex != NULL && *mutex != NULL) {
		k_free(*mutex);
		*mutex = NULL;
	}
}

void sys_mutex_get(os_mutex_t *mutex)
{
	(void)k_mutex_lock(*mutex, K_FOREVER);
}

void sys_mutex_put(os_mutex_t *mutex)
{
	if (mutex != NULL && *mutex != NULL) {
		(void)k_mutex_unlock(*mutex);
	}
}

/* Message queues */

int32_t sys_queue_init(os_queue_t *queue, int32_t queue_size, uint32_t item_size)
{
	struct k_msgq *q;
	char *buf;

	*queue = NULL;

	if (queue_size <= 0 || item_size == 0U) {
		return GD32W51X_WIFI_OS_ERROR;
	}

	q = k_malloc(sizeof(*q));
	buf = k_malloc((size_t)queue_size * item_size);
	if (q == NULL || buf == NULL) {
		k_free(q);
		k_free(buf);
		return GD32W51X_WIFI_OS_ERROR;
	}

	k_msgq_init(q, buf, item_size, queue_size);
	*queue = q;
	return GD32W51X_WIFI_OS_OK;
}

void sys_queue_free(os_queue_t *queue)
{
	struct k_msgq *q;

	if (queue == NULL || *queue == NULL) {
		return;
	}

	q = *queue;
	*queue = NULL;
	k_free(q->buffer_start);
	k_free(q);
}

int32_t sys_queue_post(os_queue_t *queue, void *msg)
{
	return k_msgq_put(*queue, msg, K_NO_WAIT) == 0 ? GD32W51X_WIFI_OS_OK
						       : GD32W51X_WIFI_OS_ERROR;
}

int32_t sys_queue_fetch(os_queue_t *queue, void *msg, uint32_t timeout_ms, uint8_t is_blocking)
{
	k_timeout_t timeout = K_NO_WAIT;

	if (is_blocking != 0U && !k_is_in_isr()) {
		timeout = gd32w51x_wifi_timeout(timeout_ms);
	}

	return k_msgq_get(*queue, msg, timeout) == 0 ? GD32W51X_WIFI_OS_OK
						     : GD32W51X_WIFI_OS_TIMEOUT;
}

/* Time */

uint32_t sys_current_time_get(void)
{
	return k_uptime_get_32();
}

uint32_t sys_time_get(void *p)
{
	ARG_UNUSED(p);

	return sys_current_time_get();
}

void sys_ms_sleep(uint32_t ms)
{
	/* At least one tick, as vTaskDelay() of the FreeRTOS wrapper */
	(void)k_msleep(MAX(ms, 1U));
}

void sys_us_delay(uint32_t nus)
{
	if (k_is_in_isr()) {
		k_busy_wait(nus);
		return;
	}

	k_sched_lock();
	k_busy_wait(nus);
	k_sched_unlock();
}

void sys_yield(void)
{
	k_yield();
}

void sys_sched_lock(void)
{
	k_sched_lock();
}

void sys_sched_unlock(void)
{
	k_sched_unlock();
}

int32_t sys_random_bytes_get(void *dst, uint32_t size)
{
#ifdef CONFIG_CSPRNG_ENABLED
	if (sys_csrand_get(dst, size) != 0) {
		return GD32W51X_WIFI_OS_ERROR;
	}
#else
	sys_rand_get(dst, size);
#endif

	return GD32W51X_WIFI_OS_OK;
}

/* Timers */

void sys_timer_init(os_timer_t *timer, const uint8_t *name, uint32_t delay, uint8_t periodic,
		    timer_func_t func, void *arg)
{
	struct gd32w51x_wifi_timer *t = k_calloc(1, sizeof(*t));
	k_spinlock_key_t key;

	ARG_UNUSED(name);

	*timer = t;
	if (t == NULL) {
		return;
	}

	k_timer_init(&t->ktimer, gd32w51x_wifi_timer_expiry, NULL);
	t->delay_ms = delay;
	t->periodic = periodic != 0U;
	t->func = func;
	t->arg = arg;

	key = k_spin_lock(&g_timers_lock);
	sys_slist_append(&g_timers, &t->node);
	k_spin_unlock(&g_timers_lock, key);
}

void sys_timer_delete(os_timer_t *timer)
{
	struct gd32w51x_wifi_timer *t;
	k_spinlock_key_t key;

	if (timer == NULL || *timer == NULL) {
		return;
	}

	t = *timer;
	*timer = NULL;

	/* Wait for a running callback, unless it is the caller */
	(void)k_mutex_lock(&g_timer_cb_lock, K_FOREVER);
	k_timer_stop(&t->ktimer);

	key = k_spin_lock(&g_timers_lock);
	(void)sys_slist_find_and_remove(&g_timers, &t->node);
	k_spin_unlock(&g_timers_lock, key);

	k_free(t);
	(void)k_mutex_unlock(&g_timer_cb_lock);
}

void sys_timer_start(os_timer_t *timer, uint8_t from_isr)
{
	ARG_UNUSED(from_isr);

	gd32w51x_wifi_timer_arm(*timer);
}

void sys_timer_start_ext(os_timer_t *timer, uint32_t delay, uint8_t from_isr)
{
	struct gd32w51x_wifi_timer *t = *timer;

	ARG_UNUSED(from_isr);

	t->delay_ms = delay;
	gd32w51x_wifi_timer_arm(t);
}

uint8_t sys_timer_stop(os_timer_t *timer, uint8_t from_isr)
{
	struct gd32w51x_wifi_timer *t = *timer;
	k_spinlock_key_t key;

	ARG_UNUSED(from_isr);

	k_timer_stop(&t->ktimer);

	key = k_spin_lock(&g_timers_lock);
	t->active = false;
	t->fire = false;
	k_spin_unlock(&g_timers_lock, key);

	return 1;
}

uint8_t sys_timer_pending(os_timer_t *timer)
{
	struct gd32w51x_wifi_timer *t = *timer;

	return t->active ? 1U : 0U;
}

/* OS */

void sys_os_init(void)
{
	if (!atomic_cas(&g_os_started, 0, 1)) {
		return;
	}

	(void)k_thread_create(&g_timer_thread, g_timer_stack, K_THREAD_STACK_SIZEOF(g_timer_stack),
			      gd32w51x_wifi_timer_thread, NULL, NULL, NULL,
			      gd32w51x_wifi_prio(GD32W51X_WIFI_SDK_PRIO_TIMER), 0, K_NO_WAIT);
	(void)k_thread_name_set(&g_timer_thread, "gd32w51x_wifi_tmr");
}

void sys_os_misc_init(void)
{
}

void sys_os_start(void)
{
	/* The Zephyr scheduler is already running */
}

/*
 * Services the SDK sources and the library take from the vendor platform
 * code. The build renames the printf() references of libgd32w51x_wifi.a to
 * gd32w51x_wifi_printf(): some of them run in interrupt context.
 */

int gd32w51x_wifi_printf(const char *format, ...)
{
	va_list ap;

	va_start(ap, format);
	vprintk(format, ap);
	va_end(ap);
	return 0;
}

int co_printf(const char *format, ...)
{
	va_list ap;

	va_start(ap, format);
	vprintk(format, ap);
	va_end(ap);
	return 0;
}

/* Busy wait that the SDK implements on the SysTick, owned by the kernel here */
void systick_udelay(uint32_t us)
{
	k_busy_wait(us);
}

#ifdef CONFIG_WIFI_GD32W51X_WPA3
/* Random numbers for the SAE helpers (wpas_sae_crypto_mbedtls.c) */
int random_get(unsigned char *output, unsigned int len)
{
	return sys_random_bytes_get(output, len) == GD32W51X_WIFI_OS_OK ? 0 : -1;
}
#endif

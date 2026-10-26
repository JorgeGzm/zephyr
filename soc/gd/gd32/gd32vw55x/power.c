/*
 * Copyright (c) 2026 Jorge Guzman
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Deep-sleep support.
 *
 * The suspend-to-idle state is the PMU deep-sleep mode: the core clocks
 * stop, SRAM and peripheral registers keep their contents, and the system
 * comes back on the IRC16M. The RTC keeps running from the 32 kHz clock
 * and provides both the wake-up and the time accounting:
 *
 * - The wake-up timer of the RTC is loaded with the time left until the
 *   next kernel timeout, read back from the system timer compare register,
 *   and its interrupt goes through EXTI line 21.
 * - The system timer (mtime) stops in deep-sleep, so on the way out the
 *   time spent asleep is measured on the RTC calendar and added to mtime;
 *   the kernel then accounts the elapsed ticks as usual.
 */

#include <zephyr/devicetree.h>
#include <zephyr/drivers/interrupt_controller/gd32_exti.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/pm.h>
#include <zephyr/sys/util.h>

#include <gd32vw55x.h>

/* Wake-up timer clock: the RTC clock divided by 16, 16-bit reload */
#define GD32_PM_WUT_DIV   16U
#define GD32_PM_WUT_MAX   0xFFFFU
#define GD32_PM_IRC32K_HZ 32000U
#define GD32_PM_LXTAL_HZ  32768U

#define GD32_PM_EXTI_LINE_RTC_WAKEUP 21U

#define GD32_PM_SECONDS_PER_DAY 86400U

/* Longest wait for the next sub-second unit: 20 ms of system timer */
#define GD32_PM_RTC_EDGE_TIMEOUT (CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC / 50U)

#define GD32_PM_IRC16M_MHZ      16U
#define GD32_PM_HXTAL_SETTLE_US 1000U

/* Vendor helper that rebuilds the PLLDIG clock tree, also used by SystemInit() */
extern void system_clock_config(void);

static uint32_t gd32_pm_rtc_hz(void)
{
	return ((RCU_BDCTL & RCU_BDCTL_RTCSRC) == RCU_RTCSRC_LXTAL) ? GD32_PM_LXTAL_HZ
								    : GD32_PM_IRC32K_HZ;
}

/*
 * Time of day in sub-second units, 1 / (synchronous prescaler + 1) of a
 * second, at the start of the next unit.
 *
 * The wake-up comes at a fixed point of a unit, so a time read anywhere in a
 * unit would leave a bias of up to one unit for every sleep: both times are
 * taken when a unit starts. They are read from the calendar counters, not
 * from the shadow registers, which are only updated every two RTC clocks,
 * not in deep-sleep, and must not be read again sooner. The counters may
 * change between two reads: they are read until the same values come twice.
 */
static uint32_t gd32_pm_rtc_now(void)
{
	uint32_t sync_prescaler = RTC_PSC & RTC_PSC_FACTOR_S;
	uint64_t start = SysTimer_GetLoadValue();
	uint32_t subsecond;
	uint32_t prev_subsecond;
	uint32_t time;
	uint32_t prev_time;
	uint32_t seconds;

	RTC_WPK = RTC_UNLOCK_KEY1;
	RTC_WPK = RTC_UNLOCK_KEY2;
	RTC_CTL |= RTC_CTL_BPSHAD;

	prev_subsecond = RTC_SS;
	while (RTC_SS == prev_subsecond &&
	       SysTimer_GetLoadValue() - start < GD32_PM_RTC_EDGE_TIMEOUT) {
	}

	subsecond = RTC_SS;
	time = RTC_TIME;
	for (int i = 0; i < 3; i++) {
		prev_subsecond = subsecond;
		prev_time = time;
		subsecond = RTC_SS;
		time = RTC_TIME;
		if (subsecond == prev_subsecond && time == prev_time) {
			break;
		}
	}

	RTC_CTL &= ~RTC_CTL_BPSHAD;
	RTC_WPK = RTC_LOCK_KEY;

	seconds = (uint32_t)bcd2bin((time >> 16) & 0x3FU) * 3600U +
		  (uint32_t)bcd2bin((time >> 8) & 0x7FU) * 60U + (uint32_t)bcd2bin(time & 0x7FU);

	if (subsecond > sync_prescaler) {
		subsecond = sync_prescaler;
	}

	return seconds * (sync_prescaler + 1U) + (sync_prescaler - subsecond);
}

/* Wait for the console to finish sending, so nothing is cut by the sleep */
static void gd32_pm_console_flush(void)
{
#if DT_HAS_CHOSEN(zephyr_console) && DT_NODE_HAS_COMPAT(DT_CHOSEN(zephyr_console), gd_gd32_usart)
	uint32_t usart = DT_REG_ADDR(DT_CHOSEN(zephyr_console));

	if ((USART_CTL0(usart) & USART_CTL0_UEN) != 0U) {
		while (usart_flag_get(usart, USART_FLAG_TC) == RESET) {
		}
	}
#endif
}

/*
 * The HXTAL stable flag never sets, and the clock setup of the firmware
 * library does not wait for the crystal: the PLL locked to the crystal while
 * it starts runs about 12 percent slow for about 0.5 ms, and so does the
 * system timer. Start the crystal and wait for it on the IRC16M first,
 * counted by the system timer on the IRC16M.
 */
static void gd32_pm_hxtal_start(void)
{
	uint64_t start;

	RCU_CTL |= RCU_CTL_HXTALPU;
	RCU_CTL |= RCU_CTL_HXTALEN;
	SysTimer_SetControlValue(SysTimer_GetControlValue() | SysTimer_MTIMECTL_CLKSRC_Msk);

	start = SysTimer_GetLoadValue();
	while (SysTimer_GetLoadValue() - start < GD32_PM_HXTAL_SETTLE_US * GD32_PM_IRC16M_MHZ) {
	}
}

static void gd32_pm_rtc_wakeup_isr(uint8_t line, void *user)
{
	ARG_UNUSED(line);
	ARG_UNUSED(user);

	rtc_flag_clear(RTC_STAT_WTF);
}

static void gd32_pm_deep_sleep(void)
{
	uint64_t now = SysTimer_GetLoadValue();
	uint64_t compare = SysTimer_GetCompareValue();
	uint32_t sync_prescaler = RTC_PSC & RTC_PSC_FACTOR_S;
	uint32_t wut_hz = gd32_pm_rtc_hz() / GD32_PM_WUT_DIV;
	uint64_t wut_ticks;
	uint32_t rtc_before;
	uint32_t rtc_after;
	uint32_t rtc_elapsed;
	uint64_t elapsed_cycles;
	uint64_t awake_cycles;

	/* Nothing to wait for: let the kernel run */
	if (compare <= now) {
		return;
	}

	wut_ticks = ((compare - now) * wut_hz) / CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC;
	if (wut_ticks == 0U) {
		return;
	}
	if (wut_ticks > GD32_PM_WUT_MAX) {
		wut_ticks = GD32_PM_WUT_MAX;
	}

	gd32_pm_console_flush();

	/* The system timer counts until the calendar is read */
	rtc_before = gd32_pm_rtc_now();
	now = SysTimer_GetLoadValue();

	/* The timer counts the reload value plus one clock down to zero */
	(void)rtc_wakeup_disable();
	(void)rtc_wakeup_clock_set(WAKEUP_RTCCK_DIV16);
	(void)rtc_wakeup_timer_set((uint16_t)(wut_ticks - 1U));
	rtc_flag_clear(RTC_STAT_WTF);
	rtc_interrupt_enable(RTC_INT_WAKEUP);
	rtc_wakeup_enable();

	gd32_exti_trigger(GD32_PM_EXTI_LINE_RTC_WAKEUP, GD32_EXTI_TRIG_RISING);
	gd32_exti_enable(GD32_PM_EXTI_LINE_RTC_WAKEUP);

	pmu_to_deepsleepmode(PMU_LDO_LOWPOWER, PMU_LOWDRIVER_ENABLE, WFI_CMD);

	/* Back on the IRC16M: rebuild the clock tree the boot set up */
	if (rcu_system_clock_source_get() != RCU_SCSS_PLLDIG) {
		gd32_pm_hxtal_start();
		system_clock_config();
	}
	SysTimer_SetControlValue(SysTimer_GetControlValue() | SysTimer_MTIMECTL_CLKSRC_Msk);

	gd32_exti_disable(GD32_PM_EXTI_LINE_RTC_WAKEUP);
	rtc_interrupt_disable(RTC_INT_WAKEUP);
	(void)rtc_wakeup_disable();
	rtc_flag_clear(RTC_STAT_WTF);

	/* Credit the system timer with the time it did not count */
	rtc_after = gd32_pm_rtc_now();
	rtc_elapsed = rtc_after - rtc_before;
	if (rtc_after < rtc_before) {
		rtc_elapsed += GD32_PM_SECONDS_PER_DAY * (sync_prescaler + 1U);
	}
	elapsed_cycles = ((uint64_t)rtc_elapsed * CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC) /
			 (sync_prescaler + 1U);
	awake_cycles = SysTimer_GetLoadValue() - now;
	if (elapsed_cycles > awake_cycles) {
		SysTimer_SetLoadValue(SysTimer_GetLoadValue() + (elapsed_cycles - awake_cycles));
	}
}

void pm_state_set(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(substate_id);

	if (state == PM_STATE_SUSPEND_TO_IDLE) {
		gd32_pm_deep_sleep();
	}
}

void pm_state_exit_post_ops(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(state);
	ARG_UNUSED(substate_id);
}

/*
 * The wake-up timer needs the RTC clock. The RTC driver, when present, sets
 * it up the same way; the selection is latched in the backup domain, the
 * IRC32K enable is not.
 */
static int gd32_pm_init(void)
{
	uint32_t selected;
	rcu_osci_type_enum osci;

	rcu_periph_clock_enable(RCU_PMU);
	pmu_backup_write_enable();

	selected = RCU_BDCTL & RCU_BDCTL_RTCSRC;
	if ((RCU_BDCTL & RCU_BDCTL_RTCEN) == 0U || selected == RCU_RTCSRC_NONE) {
		osci = RCU_IRC32K;
		selected = RCU_RTCSRC_IRC32K;
	} else {
		osci = (selected == RCU_RTCSRC_LXTAL) ? RCU_LXTAL : RCU_IRC32K;
	}

	rcu_osci_on(osci);
	if (rcu_osci_stab_wait(osci) != SUCCESS) {
		return -EIO;
	}

	if ((RCU_BDCTL & RCU_BDCTL_RTCEN) == 0U) {
		rcu_rtc_clock_config(selected);
		rcu_periph_clock_enable(RCU_RTC);
	}

	return gd32_exti_configure(GD32_PM_EXTI_LINE_RTC_WAKEUP, gd32_pm_rtc_wakeup_isr, NULL);
}

SYS_INIT(gd32_pm_init, PRE_KERNEL_2, 0);

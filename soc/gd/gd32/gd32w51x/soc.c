/*
 * Copyright (c) 2026 Jorge Guzman
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/sys/util.h>

#include <soc.h>
#include <gd32w51x_rcu.h>

#define GD32W51X_CPU_FREQ DT_PROP(DT_NODELABEL(cpu0), clock_frequency)

/*
 * SystemInit() runs the PLL at 180 MHz (VCO 360 MHz). 168 MHz (VCO 336 MHz)
 * is the clock the USBFS needs: 336 MHz / 7 = 48 MHz.
 */
BUILD_ASSERT(GD32W51X_CPU_FREQ == MHZ(180) || GD32W51X_CPU_FREQ == MHZ(168),
	     "The GD32W51x runs at 180 MHz or 168 MHz");

/* Move the PLL from 180 MHz to 168 MHz, running from HXTAL meanwhile */
static void gd32w51x_pll_168mhz(void)
{
	RCU_CFG0 = (RCU_CFG0 & ~RCU_CFG0_SCS) | RCU_CKSYSSRC_HXTAL;
	while ((RCU_CFG0 & RCU_CFG0_SCSS) != RCU_SCSS_HXTAL) {
	}

	RCU_CTL &= ~RCU_CTL_PLLEN;
	while ((RCU_CTL & RCU_CTL_PLLSTB) != 0U) {
	}

	/* 1 MHz PLL input, N = 336, P = 2: same prescalers as at 180 MHz */
	RCU_PLL = (HXTAL_VALUE / MHZ(1)) | (336U << 6U) | RCU_PLLSRC_HXTAL;
	RCU_CTL |= RCU_CTL_PLLEN;
	while ((RCU_CTL & RCU_CTL_PLLSTB) == 0U) {
	}

	RCU_CFG0 = (RCU_CFG0 & ~RCU_CFG0_SCS) | RCU_CKSYSSRC_PLLP;
	while ((RCU_CFG0 & RCU_CFG0_SCSS) != RCU_SCSS_PLLP) {
	}

	SystemCoreClock = MHZ(168);
}

/*
 * With the TrustZone option bit (TZEN) set, Zephyr runs as a Secure-only
 * image with the SAU disabled, so every bus transaction is Secure. The
 * peripherals (TZSPC) and the RCU are Non-secure out of reset and answer on
 * their Non-secure aliases (0x4xxxxxxx); the GPIO driver releases the pins
 * to the Non-secure peripherals. With TZEN clear the core runs Non-secure
 * and the security attribution registers are inactive
 * (gd32w51x_tzen_enabled()).
 */
void soc_early_init_hook(void)
{
	/* Clocks (PLL at 180 MHz from HXTAL) and instruction cache */
	SystemInit();

	if (GD32W51X_CPU_FREQ == MHZ(168)) {
		gd32w51x_pll_168mhz();
	}
}

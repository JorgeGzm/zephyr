/*
 * Copyright (c) 2026 Jorge Guzman
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/init.h>

#include <soc.h>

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
}

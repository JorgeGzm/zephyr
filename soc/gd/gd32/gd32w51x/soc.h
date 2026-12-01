/*
 * Copyright (c) 2026 Jorge Guzman
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _SOC_ARM_GIGADEVICE_GD32W51X_SOC_H_
#define _SOC_ARM_GIGADEVICE_GD32W51X_SOC_H_

#ifndef _ASMLANGUAGE

#include <stdbool.h>

#include <gd32w51x.h>

/** FMC_OBR, the option byte register, and its TrustZone enable bit */
#define GD32W51X_FMC_OBR      REG32(FMC_BASE + 0x40U)
#define GD32W51X_FMC_OBR_TZEN BIT(15)

/**
 * @brief Tell whether the TrustZone option bit (TZEN) is set.
 *
 * With TZEN set the core boots in Secure state and Zephyr runs Secure-only.
 * With TZEN clear the core runs in Non-secure state: every security
 * attribution register (FMC Secure set, GPIOx_SCFG, DMA_CHxSCTL) reads as
 * zero and ignores writes, and the flash is erased and programmed through
 * the Non-secure register set of the FMC.
 *
 * @retval true TZEN is set.
 * @retval false TZEN is clear.
 */
static inline bool gd32w51x_tzen_enabled(void)
{
	return (GD32W51X_FMC_OBR & GD32W51X_FMC_OBR_TZEN) != 0U;
}

#endif /* _ASMLANGUAGE */

#endif /* _SOC_ARM_GIGADEVICE_GD32W51X_SOC_H_ */

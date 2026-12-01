/*
 * Copyright (c) 2026 Jorge Guzman
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_USB_UDC_DWC2_GD32W51X_USBFS_H
#define ZEPHYR_DRIVERS_USB_UDC_DWC2_GD32W51X_USBFS_H

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/gd32.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <gd32_rcu.h>
#include <usb_dwc2_hw.h>

/*
 * GCCFG (GGPIO) of the GigaDevice USBFS: PHY power on, VBUS comparators on
 * and VBUS ignored. The pull-up on D+ only shows with the comparators on.
 */
#define GD32W51X_USBFS_GCCFG_PWRON   BIT(16)
#define GD32W51X_USBFS_GCCFG_VBUSACEN BIT(18)
#define GD32W51X_USBFS_GCCFG_VBUSBCEN BIT(19)
#define GD32W51X_USBFS_GCCFG_VBUSIG  BIT(21)
#define GD32W51X_USBFS_GCCFG                                                                   \
	(GD32W51X_USBFS_GCCFG_PWRON | GD32W51X_USBFS_GCCFG_VBUSACEN |                          \
	 GD32W51X_USBFS_GCCFG_VBUSBCEN | GD32W51X_USBFS_GCCFG_VBUSIG)

/*
 * The USBFS clock is the PLL VCO, twice the CPU clock, divided by 1 to 32:
 * it must reach 48 MHz exactly, which a 168 MHz CPU clock gives (VCO 336 MHz
 * divided by 7) and 180 MHz does not.
 */
#define GD32W51X_USBFS_CLK     MHZ(48)
#define GD32W51X_USBFS_VCO     (2U * DT_PROP(DT_NODELABEL(cpu0), clock_frequency))
#define GD32W51X_USBFS_PLL_DIV (GD32W51X_USBFS_VCO / GD32W51X_USBFS_CLK)

BUILD_ASSERT(GD32W51X_USBFS_VCO % GD32W51X_USBFS_CLK == 0U &&
		     GD32W51X_USBFS_PLL_DIV >= 1U && GD32W51X_USBFS_PLL_DIV <= 32U,
	     "The USBFS needs a 48 MHz clock: run the CPU at 168 MHz");

struct gd32w51x_usbfs_config {
	uint16_t clkid;
	struct reset_dt_spec reset;
};

static inline int gd32w51x_usbfs_enable_clk(const struct gd32w51x_usbfs_config *const cfg)
{
	RCU_ADDCTL = (RCU_ADDCTL & ~(RCU_ADDCTL_USBFSSEL | RCU_ADDCTL_USBFSDIV)) |
		     RCU_USBFSSRC_PLL | ADDCTL_USBFSDIV(GD32W51X_USBFS_PLL_DIV - 1U);

	(void)clock_control_on(GD32_CLOCK_CONTROLLER, (clock_control_subsys_t)&cfg->clkid);

	return reset_line_toggle_dt(&cfg->reset);
}

static inline int gd32w51x_usbfs_enable_phy(const struct device *dev)
{
	struct usb_dwc2_reg *const base = dwc2_get_base(dev);

	/* No VBUS sensing: the board does not wire VBUS to the controller */
	sys_set_bits((mem_addr_t)&base->ggpio, GD32W51X_USBFS_GCCFG);

	return 0;
}

static inline int gd32w51x_usbfs_disable_phy(const struct device *dev)
{
	struct usb_dwc2_reg *const base = dwc2_get_base(dev);

	sys_clear_bits((mem_addr_t)&base->ggpio, GD32W51X_USBFS_GCCFG);

	return 0;
}

#define QUIRK_GD32W51X_USBFS_DEFINE(n)						\
	static const struct gd32w51x_usbfs_config gd32w51x_usbfs_cfg_##n = {	\
		.clkid = DT_INST_CLOCKS_CELL(n, id),				\
		.reset = RESET_DT_SPEC_INST_GET(n),				\
	};									\
										\
	static int gd32w51x_usbfs_pre_enable_##n(const struct device *dev)	\
	{									\
		ARG_UNUSED(dev);						\
										\
		return gd32w51x_usbfs_enable_clk(&gd32w51x_usbfs_cfg_##n);	\
	}									\
										\
	const struct dwc2_vendor_quirks dwc2_vendor_quirks_##n = {		\
		.pre_enable = gd32w51x_usbfs_pre_enable_##n,			\
		.post_enable = gd32w51x_usbfs_enable_phy,			\
		.disable = gd32w51x_usbfs_disable_phy,				\
	};

DT_INST_FOREACH_STATUS_OKAY(QUIRK_GD32W51X_USBFS_DEFINE)

#endif /* ZEPHYR_DRIVERS_USB_UDC_DWC2_GD32W51X_USBFS_H */

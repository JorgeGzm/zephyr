/*
 * Copyright (c) 2026 Jorge Guzman
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT gd_gd32_tsi

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/gd32.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(input_gd32_tsi, CONFIG_INPUT_LOG_LEVEL);

/* Registers */
#define GD32_TSI_CTL0    0x000U
#define GD32_TSI_INTC    0x008U
#define GD32_TSI_INTF    0x00cU
#define GD32_TSI_PHM     0x010U
#define GD32_TSI_SAMPCFG 0x020U
#define GD32_TSI_CHCFG   0x028U
#define GD32_TSI_GCTL    0x030U
#define GD32_TSI_GCYCN0  0x034U
#define GD32_TSI_CTL1    0x300U

#define GD32_TSI_CTL0_TSIEN      BIT(0)
#define GD32_TSI_CTL0_TSIS       BIT(1)
#define GD32_TSI_CTL0_MCN(n)     ((n) << 5)
#define GD32_TSI_CTL0_CTCDIV(n)  (((n) & 0x7U) << 12)
#define GD32_TSI_CTL0_CTDT(n)    (((n) - 1U) << 24)
#define GD32_TSI_CTL0_CDT(n)     (((n) - 1U) << 28)
#define GD32_TSI_CTL1_CTCDIV(n)  (((n) & 0x8U) << 21)
#define GD32_TSI_INT_CTCF        BIT(0)
#define GD32_TSI_INT_MNERR       BIT(1)
#define GD32_TSI_GCYCN_MASK      0x3fffU
#define GD32_TSI_PIN(group, pin) BIT((group) * 4U + (pin))

/*
 * Pulse generator: CTCLK = HCLK / 64 (2.8 MHz at 180 MHz), 4 CTCLK of charge
 * and 8 CTCLK of transfer per cycle, at most 8191 cycles (about 35 ms) per
 * sequence.
 */
#define GD32_TSI_CTCDIV   6U
#define GD32_TSI_CHARGE   4U
#define GD32_TSI_TRANSFER 8U
#define GD32_TSI_MCN      5U

/* Discharge time before a sequence, polling period and timeout */
#define GD32_TSI_DISCHARGE_US 1000
#define GD32_TSI_POLL_US      500
#define GD32_TSI_TIMEOUT_US   100000

/* Samples of the reference at boot: the highest one is kept */
#define GD32_TSI_CALIB_SAMPLES 8

/* Weight of an untouched sample in the reference: 1 / 2^n */
#define GD32_TSI_DRIFT_SHIFT 4

struct gd32_tsi_key_config {
	uint8_t group;
	uint8_t sample_pin;
	uint8_t channel_pin;
	uint16_t code;
};

struct gd32_tsi_key_data {
	uint32_t reference; /* untouched count, x 2^GD32_TSI_DRIFT_SHIFT */
	bool touched;
};

struct gd32_tsi_config {
	mem_addr_t reg;
	uint16_t clkid;
	struct reset_dt_spec reset;
	const struct pinctrl_dev_config *pcfg;
	const struct gd32_tsi_key_config *keys;
	struct gd32_tsi_key_data *key_data;
	uint8_t num_keys;
	uint16_t interval_ms;
	uint8_t touch_percent;
	uint8_t release_percent;
};

struct gd32_tsi_data {
	const struct device *dev;
	struct k_work_delayable work;
};

/* Run one charge transfer sequence on a key and return its cycle count */
static int gd32_tsi_acquire(const struct device *dev, const struct gd32_tsi_key_config *key,
			    uint16_t *count)
{
	const struct gd32_tsi_config *cfg = dev->config;
	uint32_t chpin = GD32_TSI_PIN(key->group, key->channel_pin);
	uint32_t intf = 0U;
	int ret;

	/* Select the electrode and let the capacitors discharge */
	sys_write32(sys_read32(cfg->reg + GD32_TSI_PHM) & ~chpin, cfg->reg + GD32_TSI_PHM);
	sys_write32(chpin, cfg->reg + GD32_TSI_CHCFG);
	k_usleep(GD32_TSI_DISCHARGE_US);

	sys_write32(GD32_TSI_INT_CTCF | GD32_TSI_INT_MNERR, cfg->reg + GD32_TSI_INTC);
	sys_write32(sys_read32(cfg->reg + GD32_TSI_CTL0) | GD32_TSI_CTL0_TSIS,
		    cfg->reg + GD32_TSI_CTL0);

	for (int elapsed = 0; elapsed < GD32_TSI_TIMEOUT_US; elapsed += GD32_TSI_POLL_US) {
		intf = sys_read32(cfg->reg + GD32_TSI_INTF);
		if ((intf & (GD32_TSI_INT_CTCF | GD32_TSI_INT_MNERR)) != 0U) {
			break;
		}
		k_usleep(GD32_TSI_POLL_US);
	}

	if ((intf & GD32_TSI_INT_MNERR) != 0U) {
		ret = -ERANGE;
	} else if ((intf & GD32_TSI_INT_CTCF) == 0U) {
		sys_write32(sys_read32(cfg->reg + GD32_TSI_CTL0) & ~GD32_TSI_CTL0_TSIS,
			    cfg->reg + GD32_TSI_CTL0);
		ret = -ETIMEDOUT;
	} else {
		*count = sys_read32(cfg->reg + GD32_TSI_GCYCN0 + key->group * 4U) &
			 GD32_TSI_GCYCN_MASK;
		ret = 0;
	}

	sys_write32(GD32_TSI_INT_CTCF | GD32_TSI_INT_MNERR, cfg->reg + GD32_TSI_INTC);
	sys_write32(0U, cfg->reg + GD32_TSI_CHCFG);

	return ret;
}

static void gd32_tsi_sample(const struct device *dev, uint8_t idx)
{
	const struct gd32_tsi_config *cfg = dev->config;
	const struct gd32_tsi_key_config *key = &cfg->keys[idx];
	struct gd32_tsi_key_data *kd = &cfg->key_data[idx];
	uint32_t reference = kd->reference >> GD32_TSI_DRIFT_SHIFT;
	uint16_t count;
	bool touched = kd->touched;

	if (gd32_tsi_acquire(dev, key, &count) < 0) {
		return;
	}

	if (kd->touched) {
		if (count * 100U > reference * cfg->release_percent) {
			touched = false;
		}
	} else if (count * 100U < reference * cfg->touch_percent) {
		touched = true;
	} else if (count * 100U > reference * cfg->release_percent) {
		/* Untouched: follow the slow drifts of the reference */
		kd->reference += count - reference;
	}

	if (touched != kd->touched) {
		kd->touched = touched;
		LOG_DBG("key %u: count %u, reference %u, %s", idx, count, reference,
			touched ? "touched" : "released");
		input_report_key(dev, key->code, touched ? 1 : 0, true, K_NO_WAIT);
	}
}

static void gd32_tsi_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct gd32_tsi_data *data = CONTAINER_OF(dwork, struct gd32_tsi_data, work);
	const struct gd32_tsi_config *cfg = data->dev->config;

	for (uint8_t i = 0U; i < cfg->num_keys; i++) {
		gd32_tsi_sample(data->dev, i);
	}

	k_work_reschedule(&data->work, K_MSEC(cfg->interval_ms));
}

static int gd32_tsi_init(const struct device *dev)
{
	const struct gd32_tsi_config *cfg = dev->config;
	struct gd32_tsi_data *data = dev->data;
	uint32_t samplepins = 0U;
	uint32_t groups = 0U;
	int ret;

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	(void)clock_control_on(GD32_CLOCK_CONTROLLER, (clock_control_subsys_t)&cfg->clkid);
	(void)reset_line_toggle_dt(&cfg->reset);

	for (uint8_t i = 0U; i < cfg->num_keys; i++) {
		samplepins |= GD32_TSI_PIN(cfg->keys[i].group, cfg->keys[i].sample_pin);
		groups |= BIT(cfg->keys[i].group);
	}

	/* Software trigger mode, pins driven low when idle to discharge */
	sys_write32(GD32_TSI_CTL0_CDT(GD32_TSI_CHARGE) | GD32_TSI_CTL0_CTDT(GD32_TSI_TRANSFER) |
			    GD32_TSI_CTL0_CTCDIV(GD32_TSI_CTCDIV) | GD32_TSI_CTL0_MCN(GD32_TSI_MCN),
		    cfg->reg + GD32_TSI_CTL0);
	sys_write32(GD32_TSI_CTL1_CTCDIV(GD32_TSI_CTCDIV), cfg->reg + GD32_TSI_CTL1);

	/* No Schmitt trigger on the sampling pins, as recommended */
	sys_write32(sys_read32(cfg->reg + GD32_TSI_PHM) & ~samplepins, cfg->reg + GD32_TSI_PHM);
	sys_write32(samplepins, cfg->reg + GD32_TSI_SAMPCFG);
	sys_write32(0U, cfg->reg + GD32_TSI_CHCFG);
	sys_write32(groups, cfg->reg + GD32_TSI_GCTL);
	sys_write32(sys_read32(cfg->reg + GD32_TSI_CTL0) | GD32_TSI_CTL0_TSIEN,
		    cfg->reg + GD32_TSI_CTL0);

	/* Reference: the highest count, in case a finger is near a key */
	for (uint8_t i = 0U; i < cfg->num_keys; i++) {
		uint32_t reference = 0U;
		uint16_t count;

		for (int n = 0; n < GD32_TSI_CALIB_SAMPLES; n++) {
			if (gd32_tsi_acquire(dev, &cfg->keys[i], &count) == 0) {
				reference = MAX(reference, count);
			}
		}

		if (reference == 0U) {
			LOG_ERR("key %u: no count", i);
			return -EIO;
		}

		LOG_DBG("key %u: reference %u", i, reference);
		cfg->key_data[i].reference = reference << GD32_TSI_DRIFT_SHIFT;
		cfg->key_data[i].touched = false;
	}

	data->dev = dev;
	k_work_init_delayable(&data->work, gd32_tsi_work);
	k_work_reschedule(&data->work, K_MSEC(cfg->interval_ms));

	return 0;
}

#define GD32_TSI_KEY(node_id)                                                                      \
	{                                                                                          \
		.group = DT_PROP(node_id, group),                                                  \
		.sample_pin = DT_PROP(node_id, sample_pin),                                        \
		.channel_pin = DT_PROP(node_id, channel_pin),                                      \
		.code = DT_PROP(node_id, zephyr_code),                                             \
	},

#define GD32_TSI_INIT(n)                                                                           \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
                                                                                                   \
	static const struct gd32_tsi_key_config gd32_tsi_keys_##n[] = {                            \
		DT_INST_FOREACH_CHILD_STATUS_OKAY(n, GD32_TSI_KEY)};                               \
	static struct gd32_tsi_key_data gd32_tsi_key_data_##n[ARRAY_SIZE(gd32_tsi_keys_##n)];      \
                                                                                                   \
	static const struct gd32_tsi_config gd32_tsi_config_##n = {                                \
		.reg = DT_INST_REG_ADDR(n),                                                        \
		.clkid = DT_INST_CLOCKS_CELL(n, id),                                               \
		.reset = RESET_DT_SPEC_INST_GET(n),                                                \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
		.keys = gd32_tsi_keys_##n,                                                         \
		.key_data = gd32_tsi_key_data_##n,                                                 \
		.num_keys = ARRAY_SIZE(gd32_tsi_keys_##n),                                         \
		.interval_ms = DT_INST_PROP(n, sampling_interval_ms),                              \
		.touch_percent = DT_INST_PROP(n, touch_threshold_percent),                         \
		.release_percent = DT_INST_PROP(n, release_threshold_percent),                     \
	};                                                                                         \
	static struct gd32_tsi_data gd32_tsi_data_##n;                                             \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, gd32_tsi_init, NULL, &gd32_tsi_data_##n, &gd32_tsi_config_##n,    \
			      POST_KERNEL, CONFIG_INPUT_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(GD32_TSI_INIT)

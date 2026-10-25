/*
 * Copyright (c) 2021 Teslabs Engineering S.L.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT gd_gd32_pwm

#include <errno.h>

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/gd32.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/irq.h>
#include <zephyr/sys/util_macro.h>

#include <gd32_timer.h>

#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(pwm_gd32, CONFIG_PWM_LOG_LEVEL);

#ifdef CONFIG_PWM_CAPTURE
/** Capture state. */
struct pwm_gd32_capture_data {
	pwm_capture_callback_handler_t callback;
	void *user_data;
	uint32_t channel;
	bool continuous;
	bool capture_period;
	bool capture_pulse;
	/** Captures to drop: the first one follows an arbitrary counter value */
	uint8_t skip;
	/** The counter wrapped since the last capture */
	bool overflow;
};
#endif

/** PWM data. */
struct pwm_gd32_data {
	/** Timer clock (Hz). */
	uint32_t tim_clk;
#ifdef CONFIG_PWM_CAPTURE
	struct pwm_gd32_capture_data capture;
#endif
};

/** PWM configuration. */
struct pwm_gd32_config {
	/** Timer register. */
	uint32_t reg;
	/** Number of channels */
	uint8_t channels;
	/** Flag to indicate if timer has 32-bit counter */
	bool is_32bit;
	/** Flag to indicate if timer is advanced */
	bool is_advanced;
	/** Prescaler. */
	uint16_t prescaler;
	/** Clock id. */
	uint16_t clkid;
	/** Reset. */
	struct reset_dt_spec reset;
	/** pinctrl configurations. */
	const struct pinctrl_dev_config *pcfg;
#ifdef CONFIG_PWM_CAPTURE
	/** Interrupt configuration, NULL when the timer has no usable IRQ. */
	void (*irq_config)(void);
#endif
};

/** Obtain channel enable bit for the given channel */
#define TIMER_CHCTL2_CHXEN(ch) BIT(4U * (ch))
/** Obtain polarity bit for the given channel */
#define TIMER_CHCTL2_CHXP(ch) BIT(1U + (4U * (ch)))
/** Obtain CHCTL0/1 mask for the given channel (0 or 1) */
#define TIMER_CHCTLX_MSK(ch) (0xFU << (8U * (ch)))

/** Obtain RCU register offset from RCU clock value */
#define RCU_CLOCK_OFFSET(rcu_clock) ((rcu_clock) >> 6U)

static int pwm_gd32_set_cycles(const struct device *dev, uint32_t channel,
			      uint32_t period_cycles, uint32_t pulse_cycles,
			      pwm_flags_t flags)
{
	const struct pwm_gd32_config *config = dev->config;

	if (channel >= config->channels) {
		return -EINVAL;
	}

	/* 16-bit timers can count up to UINT16_MAX */
	if (!config->is_32bit && (period_cycles > UINT16_MAX)) {
		return -ENOTSUP;
	}

	/* disable channel output if period is zero */
	if (period_cycles == 0U) {
		TIMER_CHCTL2(config->reg) &= ~TIMER_CHCTL2_CHXEN(channel);
		return 0;
	}

	/* update polarity */
	if ((flags & PWM_POLARITY_INVERTED) != 0U) {
		TIMER_CHCTL2(config->reg) |= TIMER_CHCTL2_CHXP(channel);
	} else {
		TIMER_CHCTL2(config->reg) &= ~TIMER_CHCTL2_CHXP(channel);
	}

	/* update pulse */
	switch (channel) {
	case 0U:
		TIMER_CH0CV(config->reg) = pulse_cycles;
		break;
	case 1U:
		TIMER_CH1CV(config->reg) = pulse_cycles;
		break;
	case 2U:
		TIMER_CH2CV(config->reg) = pulse_cycles;
		break;
	case 3U:
		TIMER_CH3CV(config->reg) = pulse_cycles;
		break;
	default:
		__ASSERT_NO_MSG(NULL);
		break;
	}

	/* update period */
	TIMER_CAR(config->reg) = period_cycles;

	/* channel not enabled: configure it */
	if ((TIMER_CHCTL2(config->reg) & TIMER_CHCTL2_CHXEN(channel)) == 0U) {
		volatile uint32_t *chctl;

		/*
		 * Select PWM mode 0 (output active while the counter is below the
		 * compare value), enable OC shadowing
		 */
		if (channel < 2U) {
			chctl = &TIMER_CHCTL0(config->reg);
		} else {
			chctl = &TIMER_CHCTL1(config->reg);
		}

		*chctl &= ~TIMER_CHCTLX_MSK(channel);
		*chctl |= (TIMER_OC_MODE_PWM0 | TIMER_OC_SHADOW_ENABLE) << (8U * (channel % 2U));

		/* enable channel output */
		TIMER_CHCTL2(config->reg) |= TIMER_CHCTL2_CHXEN(channel);

		/* generate update event (to load shadow values) */
		TIMER_SWEVG(config->reg) |= TIMER_SWEVG_UPG;
	}

	return 0;
}

static int pwm_gd32_get_cycles_per_sec(const struct device *dev,
				       uint32_t channel, uint64_t *cycles)
{
	struct pwm_gd32_data *data = dev->data;
	const struct pwm_gd32_config *config = dev->config;

	*cycles = (uint64_t)(data->tim_clk / (config->prescaler + 1U));

	return 0;
}

#ifdef CONFIG_PWM_CAPTURE
/*
 * Capture on channel 0 or 1: both channels of the pair look at the input of
 * the channel, one captures the edge that ends the period, the other the edge
 * that ends the pulse, and the slave mode controller restarts the counter on
 * each period edge.
 */
#define PWM_GD32_CAPTURE_SKIP 1U

/** Channel mode selection: input on its own pin (01) or on the other (10) */
#define TIMER_CHCTL0_MS_DIRECT(ch)   (1U << (8U * (ch)))
#define TIMER_CHCTL0_MS_INDIRECT(ch) (2U << (8U * (ch)))

static int pwm_gd32_configure_capture(const struct device *dev, uint32_t channel, pwm_flags_t flags,
				      pwm_capture_callback_handler_t cb, void *user_data)
{
	const struct pwm_gd32_config *config = dev->config;
	struct pwm_gd32_data *data = dev->data;
	struct pwm_gd32_capture_data *cpt = &data->capture;
	uint32_t other = channel ^ 1U;
	bool inverted = (flags & PWM_POLARITY_INVERTED) != 0U;

	if (config->irq_config == NULL || channel > 1U) {
		LOG_ERR("capture only on channels 0 and 1 of a timer with an IRQ");
		return -ENOTSUP;
	}

	if ((flags & PWM_CAPTURE_TYPE_MASK) == 0U) {
		return -EINVAL;
	}

	if ((TIMER_DMAINTEN(config->reg) & (TIMER_DMAINTEN_CH0IE | TIMER_DMAINTEN_CH1IE)) != 0U) {
		return -EBUSY;
	}

	cpt->callback = cb;
	cpt->user_data = user_data;
	cpt->channel = channel;
	cpt->continuous = (flags & PWM_CAPTURE_MODE_MASK) == PWM_CAPTURE_MODE_CONTINUOUS;
	cpt->capture_period = (flags & PWM_CAPTURE_TYPE_PERIOD) != 0U;
	cpt->capture_pulse = (flags & PWM_CAPTURE_TYPE_PULSE) != 0U;

	TIMER_CHCTL2(config->reg) &= ~(TIMER_CHCTL2_CHXEN(0U) | TIMER_CHCTL2_CHXEN(1U) |
				       TIMER_CHCTL2_CHXP(0U) | TIMER_CHCTL2_CHXP(1U));

	/* Both channels in input mode, no prescaler and no filter */
	TIMER_CHCTL0(config->reg) =
		TIMER_CHCTL0_MS_DIRECT(channel) | TIMER_CHCTL0_MS_INDIRECT(other);

	/* The channel captures the period edge, the other one the pulse edge */
	if (inverted) {
		TIMER_CHCTL2(config->reg) |= TIMER_CHCTL2_CHXP(channel);
	} else {
		TIMER_CHCTL2(config->reg) |= TIMER_CHCTL2_CHXP(other);
	}

	/* Restart the counter on the filtered input of the channel */
	TIMER_SMCFG(config->reg) =
		(channel == 0U ? TIMER_SMCFG_TRGSEL_CI0FE0 : TIMER_SMCFG_TRGSEL_CI1FE1) |
		TIMER_SLAVE_MODE_RESTART;

	/*
	 * Count up to the end of the counter. Only an overflow raises the
	 * update flag: the restart of the counter on each period edge must not.
	 */
	TIMER_CTL0(config->reg) |= TIMER_CTL0_UPS;
	TIMER_CAR(config->reg) = config->is_32bit ? UINT32_MAX : UINT16_MAX;
	TIMER_SWEVG(config->reg) |= TIMER_SWEVG_UPG;

	return 0;
}

static int pwm_gd32_enable_capture(const struct device *dev, uint32_t channel)
{
	const struct pwm_gd32_config *config = dev->config;
	struct pwm_gd32_data *data = dev->data;
	struct pwm_gd32_capture_data *cpt = &data->capture;

	if (config->irq_config == NULL || channel != cpt->channel) {
		return -EINVAL;
	}

	if (cpt->callback == NULL) {
		return -EINVAL;
	}

	if ((TIMER_DMAINTEN(config->reg) & (TIMER_DMAINTEN_CH0IE | TIMER_DMAINTEN_CH1IE)) != 0U) {
		return -EBUSY;
	}

	cpt->skip = PWM_GD32_CAPTURE_SKIP;
	cpt->overflow = false;

	TIMER_INTF(config->reg) = 0U;
	TIMER_CHCTL2(config->reg) |= TIMER_CHCTL2_CHXEN(0U) | TIMER_CHCTL2_CHXEN(1U);
	TIMER_DMAINTEN(config->reg) |=
		(channel == 0U ? TIMER_DMAINTEN_CH0IE : TIMER_DMAINTEN_CH1IE) | TIMER_DMAINTEN_UPIE;

	return 0;
}

static int pwm_gd32_disable_capture(const struct device *dev, uint32_t channel)
{
	const struct pwm_gd32_config *config = dev->config;
	struct pwm_gd32_data *data = dev->data;

	if (config->irq_config == NULL || channel != data->capture.channel) {
		return -EINVAL;
	}

	TIMER_DMAINTEN(config->reg) &=
		~(TIMER_DMAINTEN_CH0IE | TIMER_DMAINTEN_CH1IE | TIMER_DMAINTEN_UPIE);
	TIMER_CHCTL2(config->reg) &= ~(TIMER_CHCTL2_CHXEN(0U) | TIMER_CHCTL2_CHXEN(1U));

	return 0;
}

static void pwm_gd32_isr(const struct device *dev)
{
	const struct pwm_gd32_config *config = dev->config;
	struct pwm_gd32_data *data = dev->data;
	struct pwm_gd32_capture_data *cpt = &data->capture;
	uint32_t ch_flag = cpt->channel == 0U ? TIMER_INTF_CH0IF : TIMER_INTF_CH1IF;
	uint32_t intf = TIMER_INTF(config->reg);
	uint32_t period;
	uint32_t pulse;
	int status = 0;

	if ((intf & TIMER_INTF_UPIF) != 0U) {
		TIMER_INTF(config->reg) = ~TIMER_INTF_UPIF;
		cpt->overflow = true;
	}

	if ((intf & ch_flag) == 0U) {
		return;
	}

	/* Reading the capture values clears the flags */
	if (cpt->channel == 0U) {
		period = TIMER_CH0CV(config->reg);
		pulse = TIMER_CH1CV(config->reg);
	} else {
		period = TIMER_CH1CV(config->reg);
		pulse = TIMER_CH0CV(config->reg);
	}
	TIMER_INTF(config->reg) =
		~(TIMER_INTF_CH0IF | TIMER_INTF_CH1IF | TIMER_INTF_CH0OF | TIMER_INTF_CH1OF);

	if (cpt->skip > 0U) {
		cpt->skip--;
		cpt->overflow = false;
		return;
	}

	if (cpt->overflow) {
		status = -ERANGE;
		cpt->overflow = false;
	}

	if (!cpt->continuous) {
		(void)pwm_gd32_disable_capture(dev, cpt->channel);
	}

	cpt->callback(dev, cpt->channel, cpt->capture_period ? period + 1U : 0U,
		      cpt->capture_pulse ? pulse + 1U : 0U, status, cpt->user_data);
}
#endif /* CONFIG_PWM_CAPTURE */

static DEVICE_API(pwm, pwm_gd32_driver_api) = {
	.set_cycles = pwm_gd32_set_cycles,
	.get_cycles_per_sec = pwm_gd32_get_cycles_per_sec,
#ifdef CONFIG_PWM_CAPTURE
	.configure_capture = pwm_gd32_configure_capture,
	.enable_capture = pwm_gd32_enable_capture,
	.disable_capture = pwm_gd32_disable_capture,
#endif
};

static int pwm_gd32_init(const struct device *dev)
{
	const struct pwm_gd32_config *config = dev->config;
	struct pwm_gd32_data *data = dev->data;
	int ret;

	(void)clock_control_on(GD32_CLOCK_CONTROLLER,
			       (clock_control_subsys_t)&config->clkid);

	(void)reset_line_toggle_dt(&config->reset);

	/* apply pin configuration */
	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	/* cache timer clock value */
	(void)clock_control_get_rate(GD32_CLOCK_CONTROLLER,
				     (clock_control_subsys_t)&config->clkid,
				     &data->tim_clk);

	/* basic timer operation: edge aligned, up counting, shadowed CAR */
	TIMER_CTL0(config->reg) = TIMER_CKDIV_DIV1 | TIMER_COUNTER_EDGE |
				  TIMER_COUNTER_UP | TIMER_CTL0_ARSE;
	TIMER_PSC(config->reg) = config->prescaler;

	/* enable primary output for advanced timers */
	if (config->is_advanced) {
		TIMER_CCHP(config->reg) |= TIMER_CCHP_POEN;
	}

	/* enable timer counter */
	TIMER_CTL0(config->reg) |= TIMER_CTL0_CEN;

#ifdef CONFIG_PWM_CAPTURE
	if (config->irq_config != NULL) {
		config->irq_config();
	}
#endif

	return 0;
}

/* Capture interrupt: "cc" on the advanced timers, "global" on the others */
#define PWM_GD32_IRQ_NAME(i) COND_CODE_1(DT_IRQ_HAS_NAME(DT_INST_PARENT(i), cc), (cc), (global))

#define PWM_GD32_HAS_IRQ(i)                                                                        \
	UTIL_OR(DT_IRQ_HAS_NAME(DT_INST_PARENT(i), cc), DT_IRQ_HAS_NAME(DT_INST_PARENT(i), global))

#define PWM_GD32_IRQ_CONFIG(i)                                                                     \
	static void pwm_gd32_irq_config_##i(void)                                                  \
	{                                                                                          \
		IRQ_CONNECT(DT_IRQ_BY_NAME(DT_INST_PARENT(i), PWM_GD32_IRQ_NAME(i), irq),          \
			    DT_IRQ_BY_NAME(DT_INST_PARENT(i), PWM_GD32_IRQ_NAME(i), priority),     \
			    pwm_gd32_isr, DEVICE_DT_INST_GET(i), 0);                               \
		irq_enable(DT_IRQ_BY_NAME(DT_INST_PARENT(i), PWM_GD32_IRQ_NAME(i), irq));          \
	}

#define PWM_GD32_CAPTURE_INIT(i)                                                                   \
	IF_ENABLED(CONFIG_PWM_CAPTURE,						       \
		   (.irq_config = COND_CODE_1(PWM_GD32_HAS_IRQ(i),		       \
					      (pwm_gd32_irq_config_##i), (NULL)),))

#define PWM_GD32_DEFINE(i)                                                                         \
	static struct pwm_gd32_data pwm_gd32_data_##i;                                             \
                                                                                                   \
	PINCTRL_DT_INST_DEFINE(i);                                                                 \
                                                                                                   \
	IF_ENABLED(UTIL_AND(IS_ENABLED(CONFIG_PWM_CAPTURE), PWM_GD32_HAS_IRQ(i)), \
		   (PWM_GD32_IRQ_CONFIG(i)))                \
                                                                                                   \
	static const struct pwm_gd32_config pwm_gd32_config_##i = {                                \
		.reg = DT_REG_ADDR(DT_INST_PARENT(i)),                                             \
		.clkid = DT_CLOCKS_CELL(DT_INST_PARENT(i), id),                                    \
		.reset = RESET_DT_SPEC_GET(DT_INST_PARENT(i)),                                     \
		.prescaler = DT_PROP(DT_INST_PARENT(i), prescaler),                                \
		.channels = DT_PROP(DT_INST_PARENT(i), channels),                                  \
		.is_32bit = DT_PROP(DT_INST_PARENT(i), is_32bit),                                  \
		.is_advanced = DT_PROP(DT_INST_PARENT(i), is_advanced),                            \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(i),                                         \
		PWM_GD32_CAPTURE_INIT(i)};                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(i, &pwm_gd32_init, NULL, &pwm_gd32_data_##i, &pwm_gd32_config_##i,   \
			      POST_KERNEL, CONFIG_PWM_INIT_PRIORITY, &pwm_gd32_driver_api);

DT_INST_FOREACH_STATUS_OKAY(PWM_GD32_DEFINE)

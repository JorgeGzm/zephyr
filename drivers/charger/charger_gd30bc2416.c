/*
 * Copyright (c) 2026 Jorge Guzman
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * GD30BC2416 single cell Li-ion charger with boost output.
 *
 * The chip has no register address byte: it answers on the 7-bit addresses
 * 0x40 to 0x4f, the low four bits select the register, and every register is
 * 16 bits wide, most significant byte first. Without a battery it only answers
 * part of the time, so the transfers are retried on a NACK.
 *
 * Removing the USB supply resets part of the configuration, so the driver
 * writes the requested configuration again before it reads the state.
 */

#define DT_DRV_COMPAT gd_gd30bc2416

#include <zephyr/device.h>
#include <zephyr/drivers/charger.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(gd30bc2416, CONFIG_CHARGER_LOG_LEVEL);

enum gd30bc2416_reg {
	GD30BC2416_FAULT = 0x00,
	GD30BC2416_STAT0 = 0x01,
	GD30BC2416_STAT1 = 0x02,
	GD30BC2416_CTL = 0x03,
	GD30BC2416_USER_CFG0 = 0x04,
	GD30BC2416_USER_CFG1 = 0x05,
	GD30BC2416_USER_CFG2 = 0x06,
	GD30BC2416_WDGT = 0x0b,
	GD30BC2416_LED = 0x0d,
	GD30BC2416_ADC = 0x0e,
	GD30BC2416_DBG = 0x0f,
};

#define GD30BC2416_FAULT_TEMP     BIT(0)
#define GD30BC2416_FAULT_VBAT_UV  BIT(1)
#define GD30BC2416_FAULT_VBAT_OV  BIT(2)
#define GD30BC2416_FAULT_NTC_COLD BIT(3)
#define GD30BC2416_FAULT_NTC_HOT  BIT(4)
#define GD30BC2416_FAULT_VSYS_UV  BIT(5)
#define GD30BC2416_FAULT_VSYS_OV  BIT(6)
#define GD30BC2416_FAULT_VUSB_OV  BIT(9)
#define GD30BC2416_FAULT_VUSB_OC  BIT(10)
#define GD30BC2416_FAULT_WDG      BIT(11)
#define GD30BC2416_FAULT_CH_TO    BIT(12)
#define GD30BC2416_FAULT_PCH_TO   BIT(13)
#define GD30BC2416_FAULT_I2C_ACK  BIT(15)

#define GD30BC2416_STAT0_CCCH_ENDF BIT(5)
#define GD30BC2416_STAT0_CH_ENDF   BIT(6)
#define GD30BC2416_STAT0_USB_PLINF BIT(7)
#define GD30BC2416_STAT0_PCH_ENF   BIT(15)

#define GD30BC2416_STAT1_CH_ENF BIT(0)

#define GD30BC2416_CTL_CH_EN   BIT(3)
#define GD30BC2416_CTL_BST_EN  BIT(4)
#define GD30BC2416_CTL_ADC_EN  BIT(11)
/* Command bits: they read as zero, but are never written back */
#define GD30BC2416_CTL_CMD_MSK (BIT(8) | BIT(9) | BIT(10) | BIT(13))
#define GD30BC2416_CTL_KEEP (GD30BC2416_CTL_CH_EN | GD30BC2416_CTL_BST_EN | GD30BC2416_CTL_ADC_EN)

#define GD30BC2416_USER_CFG1_ICCCH_MSK  GENMASK(3, 2)
#define GD30BC2416_USER_CFG2_VCCCHT_MSK GENMASK(4, 2)

#define GD30BC2416_WDGT_RESERVED_MSK GENMASK(15, 10)

#define GD30BC2416_ADC_DATA_MSK  GENMASK(15, 4)
#define GD30BC2416_ADC_CHSEL_MSK GENMASK(3, 1)
#define GD30BC2416_ADC_FULL_MV   5000
#define GD30BC2416_ADC_DELAY_US  1000

/* Below this the BAT pin is floating */
#define GD30BC2416_VBAT_PRESENT_MV 2500

#define GD30BC2416_NACK_TIMEOUT_MS 1000
#define GD30BC2416_NACK_RETRY_MS   10

/*
 * The charge starts a little after the USB supply comes, without an
 * interrupt: poll the status for a while after a plug in.
 */
#define GD30BC2416_RECHECK_MS    200
#define GD30BC2416_RECHECK_COUNT 10

/* USER_CFG2 VCCCHT codes, in charge voltage order */
static const struct {
	uint32_t uv;
	uint8_t code;
} gd30bc2416_vcccht[] = {
	{4100000, 1}, {4200000, 0}, {4300000, 2}, {4350000, 3}, {4400000, 4},
};

struct gd30bc2416_config {
	struct i2c_dt_spec i2c;
	struct gpio_dt_spec int_gpio;
	uint32_t iset_microamp;
	uint32_t voltage_microvolt;
};

struct gd30bc2416_data {
	const struct device *dev;
	struct k_mutex lock;
	struct gpio_callback int_cb;
	struct k_work_delayable int_work;
	charger_status_notifier_t status_notifier;
	charger_online_notifier_t online_notifier;
	uint16_t ctl;
	uint16_t user_cfg1;
	uint16_t user_cfg2;
	uint16_t last_stat0;
	enum charger_status last_status;
	uint8_t recheck;
};

static int gd30bc2416_transfer(const struct device *dev, uint8_t reg, uint8_t *buf, bool read)
{
	const struct gd30bc2416_config *cfg = dev->config;
	uint16_t addr = cfg->i2c.addr | reg;
	k_timepoint_t end = sys_timepoint_calc(K_MSEC(GD30BC2416_NACK_TIMEOUT_MS));
	int ret;

	do {
		if (read) {
			ret = i2c_read(cfg->i2c.bus, buf, 2, addr);
		} else {
			ret = i2c_write(cfg->i2c.bus, buf, 2, addr);
		}
		if (ret != -EIO) {
			break;
		}
		k_msleep(GD30BC2416_NACK_RETRY_MS);
	} while (!sys_timepoint_expired(end));

	if (ret < 0) {
		LOG_ERR("register 0x%02x %s failed (%d)", reg, read ? "read" : "write", ret);
	}

	return ret;
}

static int gd30bc2416_reg_read(const struct device *dev, uint8_t reg, uint16_t *val)
{
	uint8_t buf[2];
	int ret;

	ret = gd30bc2416_transfer(dev, reg, buf, true);
	if (ret < 0) {
		return ret;
	}

	*val = sys_get_be16(buf);

	return 0;
}

static int gd30bc2416_reg_write(const struct device *dev, uint8_t reg, uint16_t val)
{
	uint8_t buf[2];

	sys_put_be16(val, buf);

	return gd30bc2416_transfer(dev, reg, buf, false);
}

static int gd30bc2416_reg_update(const struct device *dev, uint8_t reg, uint16_t mask, uint16_t val)
{
	uint16_t old;
	uint16_t new;
	int ret;

	ret = gd30bc2416_reg_read(dev, reg, &old);
	if (ret < 0) {
		return ret;
	}

	if (reg == GD30BC2416_CTL) {
		old &= ~GD30BC2416_CTL_CMD_MSK;
	}

	new = (old & ~mask) | (val & mask);
	if (new == old) {
		return 0;
	}

	return gd30bc2416_reg_write(dev, reg, new);
}

/* Write again the configuration the charger loses with the USB supply */
static int gd30bc2416_restore(const struct device *dev)
{
	struct gd30bc2416_data *data = dev->data;
	int ret;

	ret = gd30bc2416_reg_update(dev, GD30BC2416_USER_CFG1, GD30BC2416_USER_CFG1_ICCCH_MSK,
				    data->user_cfg1);
	if (ret < 0) {
		return ret;
	}

	ret = gd30bc2416_reg_update(dev, GD30BC2416_USER_CFG2, GD30BC2416_USER_CFG2_VCCCHT_MSK,
				    data->user_cfg2);
	if (ret < 0) {
		return ret;
	}

	/* Last, so that a charge only starts with the current and voltage in place */
	return gd30bc2416_reg_update(dev, GD30BC2416_CTL, GD30BC2416_CTL_KEEP, data->ctl);
}

static int gd30bc2416_get_vbat(const struct device *dev, uint32_t *mv)
{
	uint16_t val;
	int ret;

	/* Selecting the VBAT channel starts a conversion */
	ret = gd30bc2416_reg_write(dev, GD30BC2416_ADC, FIELD_PREP(GD30BC2416_ADC_CHSEL_MSK, 0));
	if (ret < 0) {
		return ret;
	}

	k_usleep(GD30BC2416_ADC_DELAY_US);

	ret = gd30bc2416_reg_read(dev, GD30BC2416_ADC, &val);
	if (ret < 0) {
		return ret;
	}

	*mv = FIELD_GET(GD30BC2416_ADC_DATA_MSK, val) * GD30BC2416_ADC_FULL_MV /
	      FIELD_GET(GD30BC2416_ADC_DATA_MSK, GD30BC2416_ADC_DATA_MSK);

	return 0;
}

static enum charger_status gd30bc2416_status_decode(uint16_t fault, uint16_t stat0, uint16_t stat1)
{
	if ((stat0 & GD30BC2416_STAT0_USB_PLINF) == 0) {
		return CHARGER_STATUS_DISCHARGING;
	}
	if ((fault & ~GD30BC2416_FAULT_I2C_ACK) != 0) {
		return CHARGER_STATUS_NOT_CHARGING;
	}
	if ((stat0 & GD30BC2416_STAT0_CH_ENDF) != 0) {
		return CHARGER_STATUS_FULL;
	}
	if ((stat1 & GD30BC2416_STAT1_CH_ENF) != 0) {
		return CHARGER_STATUS_CHARGING;
	}

	return CHARGER_STATUS_NOT_CHARGING;
}

static enum charger_health gd30bc2416_health_decode(uint16_t fault)
{
	if ((fault & GD30BC2416_FAULT_TEMP) != 0) {
		return CHARGER_HEALTH_OVERHEAT;
	}
	if ((fault & GD30BC2416_FAULT_NTC_HOT) != 0) {
		return CHARGER_HEALTH_HOT;
	}
	if ((fault & GD30BC2416_FAULT_NTC_COLD) != 0) {
		return CHARGER_HEALTH_COLD;
	}
	if ((fault & (GD30BC2416_FAULT_VBAT_OV | GD30BC2416_FAULT_VUSB_OV)) != 0) {
		return CHARGER_HEALTH_OVERVOLTAGE;
	}
	if ((fault & GD30BC2416_FAULT_WDG) != 0) {
		return CHARGER_HEALTH_WATCHDOG_TIMER_EXPIRE;
	}
	if ((fault & (GD30BC2416_FAULT_CH_TO | GD30BC2416_FAULT_PCH_TO)) != 0) {
		return CHARGER_HEALTH_SAFETY_TIMER_EXPIRE;
	}
	if ((fault & (GD30BC2416_FAULT_VBAT_UV | GD30BC2416_FAULT_VSYS_UV |
		      GD30BC2416_FAULT_VSYS_OV | GD30BC2416_FAULT_VUSB_OC)) != 0) {
		return CHARGER_HEALTH_UNSPEC_FAILURE;
	}

	return CHARGER_HEALTH_GOOD;
}

static int gd30bc2416_read_state(const struct device *dev, uint16_t *fault, uint16_t *stat0,
				 uint16_t *stat1)
{
	int ret;

	ret = gd30bc2416_restore(dev);
	if (ret < 0) {
		return ret;
	}

	ret = gd30bc2416_reg_read(dev, GD30BC2416_FAULT, fault);
	if (ret < 0) {
		return ret;
	}

	ret = gd30bc2416_reg_read(dev, GD30BC2416_STAT0, stat0);
	if (ret < 0) {
		return ret;
	}

	return gd30bc2416_reg_read(dev, GD30BC2416_STAT1, stat1);
}

static int gd30bc2416_get_prop_locked(const struct device *dev, charger_prop_t prop,
				      union charger_propval *val)
{
	const struct gd30bc2416_config *cfg = dev->config;
	struct gd30bc2416_data *data = dev->data;
	uint16_t fault, stat0, stat1;
	uint32_t mv;
	int ret;

	switch (prop) {
	case CHARGER_PROP_CONSTANT_CHARGE_CURRENT_UA:
		if (cfg->iset_microamp == 0) {
			return -ENOTSUP;
		}
		/* 100, 75, 50 and 25 % of the ISET current */
		val->const_charge_current_ua =
			cfg->iset_microamp / 4 *
			(4 - FIELD_GET(GD30BC2416_USER_CFG1_ICCCH_MSK, data->user_cfg1));
		return 0;
	case CHARGER_PROP_CONSTANT_CHARGE_VOLTAGE_UV:
		ARRAY_FOR_EACH(gd30bc2416_vcccht, i) {
			if (FIELD_GET(GD30BC2416_USER_CFG2_VCCCHT_MSK, data->user_cfg2) ==
			    gd30bc2416_vcccht[i].code) {
				val->const_charge_voltage_uv = gd30bc2416_vcccht[i].uv;
				return 0;
			}
		}
		return -EIO;
	case CHARGER_PROP_PRESENT:
		ret = gd30bc2416_restore(dev);
		if (ret < 0) {
			return ret;
		}
		ret = gd30bc2416_get_vbat(dev, &mv);
		if (ret < 0) {
			return ret;
		}
		val->present = mv >= GD30BC2416_VBAT_PRESENT_MV;
		return 0;
	default:
		break;
	}

	ret = gd30bc2416_read_state(dev, &fault, &stat0, &stat1);
	if (ret < 0) {
		return ret;
	}

	switch (prop) {
	case CHARGER_PROP_ONLINE:
		val->online = (stat0 & GD30BC2416_STAT0_USB_PLINF) != 0 ? CHARGER_ONLINE_FIXED
									: CHARGER_ONLINE_OFFLINE;
		return 0;
	case CHARGER_PROP_STATUS:
		val->status = gd30bc2416_status_decode(fault, stat0, stat1);
		return 0;
	case CHARGER_PROP_CHARGE_TYPE:
		if (gd30bc2416_status_decode(fault, stat0, stat1) != CHARGER_STATUS_CHARGING) {
			val->charge_type = CHARGER_CHARGE_TYPE_NONE;
		} else if ((stat0 & GD30BC2416_STAT0_PCH_ENF) != 0) {
			val->charge_type = CHARGER_CHARGE_TYPE_TRICKLE;
		} else {
			val->charge_type = CHARGER_CHARGE_TYPE_FAST;
		}
		return 0;
	case CHARGER_PROP_HEALTH:
		val->health = gd30bc2416_health_decode(fault);
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int gd30bc2416_get_prop(const struct device *dev, charger_prop_t prop,
			       union charger_propval *val)
{
	struct gd30bc2416_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = gd30bc2416_get_prop_locked(dev, prop, val);
	k_mutex_unlock(&data->lock);

	return ret;
}

static int gd30bc2416_set_charge_current(const struct device *dev, uint32_t ua)
{
	const struct gd30bc2416_config *cfg = dev->config;
	struct gd30bc2416_data *data = dev->data;
	uint32_t quarters;

	if (cfg->iset_microamp == 0) {
		return -ENOTSUP;
	}

	/* Round down to a quarter of the ISET current, 25 % at least */
	quarters = CLAMP(ua / (cfg->iset_microamp / 4), 1, 4);
	data->user_cfg1 = FIELD_PREP(GD30BC2416_USER_CFG1_ICCCH_MSK, 4 - quarters);

	return gd30bc2416_restore(dev);
}

static int gd30bc2416_set_charge_voltage(const struct device *dev, uint32_t uv)
{
	struct gd30bc2416_data *data = dev->data;

	ARRAY_FOR_EACH(gd30bc2416_vcccht, i) {
		if (gd30bc2416_vcccht[i].uv == uv) {
			data->user_cfg2 = FIELD_PREP(GD30BC2416_USER_CFG2_VCCCHT_MSK,
						     gd30bc2416_vcccht[i].code);
			return gd30bc2416_restore(dev);
		}
	}

	LOG_ERR("unsupported charge voltage %u uV", uv);

	return -EINVAL;
}

static int gd30bc2416_set_prop(const struct device *dev, charger_prop_t prop,
			       const union charger_propval *val)
{
	const struct gd30bc2416_config *cfg = dev->config;
	struct gd30bc2416_data *data = dev->data;
	int ret;

	switch (prop) {
	case CHARGER_PROP_STATUS_NOTIFICATION:
		if (cfg->int_gpio.port == NULL) {
			return -ENOTSUP;
		}
		data->status_notifier = val->status_notification;
		return 0;
	case CHARGER_PROP_ONLINE_NOTIFICATION:
		if (cfg->int_gpio.port == NULL) {
			return -ENOTSUP;
		}
		data->online_notifier = val->online_notification;
		return 0;
	default:
		break;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	switch (prop) {
	case CHARGER_PROP_CONSTANT_CHARGE_CURRENT_UA:
		ret = gd30bc2416_set_charge_current(dev, val->const_charge_current_ua);
		break;
	case CHARGER_PROP_CONSTANT_CHARGE_VOLTAGE_UV:
		ret = gd30bc2416_set_charge_voltage(dev, val->const_charge_voltage_uv);
		break;
	default:
		ret = -ENOTSUP;
		break;
	}

	k_mutex_unlock(&data->lock);

	return ret;
}

static int gd30bc2416_charge_enable(const struct device *dev, const bool enable)
{
	struct gd30bc2416_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	if (enable) {
		data->ctl |= GD30BC2416_CTL_CH_EN;
	} else {
		data->ctl &= ~GD30BC2416_CTL_CH_EN;
	}
	ret = gd30bc2416_restore(dev);
	k_mutex_unlock(&data->lock);

	return ret;
}

static void gd30bc2416_int_handle(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct gd30bc2416_data *data = CONTAINER_OF(dwork, struct gd30bc2416_data, int_work);
	const struct device *dev = data->dev;
	enum charger_status status;
	uint16_t fault, stat0, stat1;
	uint16_t changed;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = gd30bc2416_read_state(dev, &fault, &stat0, &stat1);
	k_mutex_unlock(&data->lock);
	if (ret < 0) {
		return;
	}

	LOG_DBG("FAULT 0x%04x STAT0 0x%04x STAT1 0x%04x", fault, stat0, stat1);

	changed = data->last_stat0 ^ stat0;
	data->last_stat0 = stat0;

	if ((changed & GD30BC2416_STAT0_USB_PLINF) != 0) {
		if ((stat0 & GD30BC2416_STAT0_USB_PLINF) != 0) {
			data->recheck = GD30BC2416_RECHECK_COUNT;
		}
		if (data->online_notifier != NULL) {
			data->online_notifier((stat0 & GD30BC2416_STAT0_USB_PLINF) != 0
						      ? CHARGER_ONLINE_FIXED
						      : CHARGER_ONLINE_OFFLINE);
		}
	}

	status = gd30bc2416_status_decode(fault, stat0, stat1);
	if (status != data->last_status) {
		data->last_status = status;
		if (data->status_notifier != NULL) {
			data->status_notifier(status);
		}
	}

	if (status == CHARGER_STATUS_NOT_CHARGING && (data->ctl & GD30BC2416_CTL_CH_EN) != 0 &&
	    data->recheck > 0) {
		data->recheck--;
		k_work_schedule(&data->int_work, K_MSEC(GD30BC2416_RECHECK_MS));
	} else {
		data->recheck = 0;
	}
}

static void gd30bc2416_gpio_callback(const struct device *port, struct gpio_callback *cb,
				     uint32_t pins)
{
	struct gd30bc2416_data *data = CONTAINER_OF(cb, struct gd30bc2416_data, int_cb);

	ARG_UNUSED(port);
	ARG_UNUSED(pins);

	k_work_reschedule(&data->int_work, K_NO_WAIT);
}

static DEVICE_API(charger, gd30bc2416_api) = {
	.get_property = gd30bc2416_get_prop,
	.set_property = gd30bc2416_set_prop,
	.charge_enable = gd30bc2416_charge_enable,
};

static int gd30bc2416_init(const struct device *dev)
{
	const struct gd30bc2416_config *cfg = dev->config;
	struct gd30bc2416_data *data = dev->data;
	uint16_t fault, stat1;
	uint16_t val;
	int ret;

	if (!i2c_is_ready_dt(&cfg->i2c)) {
		return -ENODEV;
	}

	data->dev = dev;
	k_mutex_init(&data->lock);

	/* No identification register: the reserved bits of WDGT read as zero */
	ret = gd30bc2416_reg_read(dev, GD30BC2416_WDGT, &val);
	if (ret < 0) {
		return ret;
	}
	if ((val & GD30BC2416_WDGT_RESERVED_MSK) != 0) {
		LOG_ERR("unexpected WDGT 0x%04x", val);
		return -ENODEV;
	}

	data->ctl = GD30BC2416_CTL_ADC_EN | GD30BC2416_CTL_CH_EN;

	ret = gd30bc2416_set_charge_voltage(dev, cfg->voltage_microvolt);
	if (ret < 0) {
		return ret;
	}

	if (cfg->iset_microamp != 0) {
		ret = gd30bc2416_set_charge_current(dev, cfg->iset_microamp);
	} else {
		ret = gd30bc2416_restore(dev);
	}
	if (ret < 0) {
		return ret;
	}

	if (cfg->int_gpio.port == NULL) {
		return 0;
	}

	if (!gpio_is_ready_dt(&cfg->int_gpio)) {
		return -ENODEV;
	}

	ret = gd30bc2416_read_state(dev, &fault, &data->last_stat0, &stat1);
	if (ret < 0) {
		return ret;
	}
	data->last_status = gd30bc2416_status_decode(fault, data->last_stat0, stat1);

	k_work_init_delayable(&data->int_work, gd30bc2416_int_handle);
	gpio_init_callback(&data->int_cb, gd30bc2416_gpio_callback, BIT(cfg->int_gpio.pin));

	ret = gpio_pin_configure_dt(&cfg->int_gpio, GPIO_INPUT);
	if (ret < 0) {
		return ret;
	}

	ret = gpio_add_callback(cfg->int_gpio.port, &data->int_cb);
	if (ret < 0) {
		return ret;
	}

	return gpio_pin_interrupt_configure_dt(&cfg->int_gpio, GPIO_INT_EDGE_TO_ACTIVE);
}

#define GD30BC2416_INIT(inst)                                                                      \
	static const struct gd30bc2416_config gd30bc2416_config_##inst = {                         \
		.i2c = I2C_DT_SPEC_INST_GET(inst),                                                 \
		.int_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, int_gpios, {0}),                        \
		.iset_microamp = DT_INST_PROP(inst, constant_charge_current_max_microamp),         \
		.voltage_microvolt = DT_INST_PROP(inst, constant_charge_voltage_max_microvolt),    \
	};                                                                                         \
	static struct gd30bc2416_data gd30bc2416_data_##inst;                                      \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, gd30bc2416_init, NULL, &gd30bc2416_data_##inst,                \
			      &gd30bc2416_config_##inst, POST_KERNEL,                              \
			      CONFIG_CHARGER_INIT_PRIORITY, &gd30bc2416_api);

DT_INST_FOREACH_STATUS_OKAY(GD30BC2416_INIT)

/*
 * Copyright (c) 2021, ATL Electronics
 * Copyright (c) 2025 Aleksandr Senin <al@meshium.net>
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT gd_gd32_usart

#include <errno.h>

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/gd32.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/irq.h>
#ifdef CONFIG_UART_ASYNC_API
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/dma/dma_gd32.h>
#include <zephyr/kernel.h>
#endif

#include <gd32_usart.h>

/* Unify GD32 HAL USART status register name to USART_STAT */
#ifndef USART_STAT
#define USART_STAT USART_STAT0
#endif

#if defined(CONFIG_UART_INTERRUPT_DRIVEN) || defined(CONFIG_UART_ASYNC_API)
#define USART_GD32_HAS_IRQ 1
#endif

#ifdef CONFIG_UART_ASYNC_API
/* One DMA direction of the asynchronous API */
struct gd32_usart_dma {
	const struct device *dma_dev;
	uint32_t channel;
	uint32_t slot;
	uint32_t priority;
	struct dma_config dma_cfg;
	struct dma_block_config blk;
	uint8_t *buf;
	size_t len;
	/* RX: data already reported */
	size_t offset;
	int32_t timeout;
	struct k_work_delayable timeout_work;
	bool enabled;
};
#endif /* CONFIG_UART_ASYNC_API */

struct gd32_usart_config {
	uint32_t reg;
	uint16_t clkid;
	struct reset_dt_spec reset;
	const struct pinctrl_dev_config *pcfg;
	uint32_t parity;
#ifdef USART_GD32_HAS_IRQ
	uart_irq_config_func_t irq_config_func;
#endif /* USART_GD32_HAS_IRQ */
};

struct gd32_usart_data {
	uint32_t baud_rate;
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	uart_irq_callback_user_data_t user_cb;
	void *user_data;
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	enum uart_config_parity parity;
	enum uart_config_stop_bits stop_bits;
	enum uart_config_data_bits data_bits;
	enum uart_config_flow_control flow_ctrl;
	bool initialized;
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */
#ifdef CONFIG_UART_ASYNC_API
	const struct device *dev;
	uart_callback_t async_cb;
	void *async_user_data;
	struct gd32_usart_dma dma_tx;
	struct gd32_usart_dma dma_rx;
	uint8_t *rx_next_buf;
	size_t rx_next_len;
#endif /* CONFIG_UART_ASYNC_API */
};

#ifdef CONFIG_UART_ASYNC_API
static void usart_gd32_async_isr(const struct device *dev);
#endif

#ifdef USART_GD32_HAS_IRQ
static void usart_gd32_isr(const struct device *dev)
{
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	struct gd32_usart_data *const data = dev->data;

	if (data->user_cb) {
		data->user_cb(dev, data->user_data);
	}
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */
#ifdef CONFIG_UART_ASYNC_API
	usart_gd32_async_isr(dev);
#endif /* CONFIG_UART_ASYNC_API */
}
#endif /* USART_GD32_HAS_IRQ */

#ifdef CONFIG_UART_ASYNC_API
static int usart_gd32_async_init(const struct device *dev);
#endif

static int usart_gd32_init(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	uint32_t word_length;
	uint32_t parity;
	int ret;

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	/**
	 * In order to keep the transfer data size to 8 bits(1 byte),
	 * append word length to 9BIT if parity bit enabled.
	 */
	switch (cfg->parity) {
	case UART_CFG_PARITY_NONE:
		parity = USART_PM_NONE;
		word_length = USART_WL_8BIT;
		break;
	case UART_CFG_PARITY_ODD:
		parity = USART_PM_ODD;
		word_length = USART_WL_9BIT;
		break;
	case UART_CFG_PARITY_EVEN:
		parity = USART_PM_EVEN;
		word_length = USART_WL_9BIT;
		break;
	default:
		return -ENOTSUP;
	}

	(void)clock_control_on(GD32_CLOCK_CONTROLLER,
			       (clock_control_subsys_t)&cfg->clkid);

	(void)reset_line_toggle_dt(&cfg->reset);

	usart_baudrate_set(cfg->reg, data->baud_rate);
	usart_parity_config(cfg->reg, parity);
	usart_word_length_set(cfg->reg, word_length);
	/* Default to 1 stop bit */
	usart_stop_bit_set(cfg->reg, USART_STB_1BIT);
	usart_receive_config(cfg->reg, USART_RECEIVE_ENABLE);
	usart_transmit_config(cfg->reg, USART_TRANSMIT_ENABLE);
	usart_enable(cfg->reg);

#ifdef USART_GD32_HAS_IRQ
	cfg->irq_config_func(dev);
#endif /* USART_GD32_HAS_IRQ */
#ifdef CONFIG_UART_ASYNC_API
	ret = usart_gd32_async_init(dev);
	if (ret < 0) {
		return ret;
	}
#endif /* CONFIG_UART_ASYNC_API */
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	/* Initialize runtime configuration from Devicetree defaults */
	data->parity = cfg->parity;
	data->data_bits = UART_CFG_DATA_BITS_8;
	data->stop_bits = UART_CFG_STOP_BITS_1;
	data->flow_ctrl = UART_CFG_FLOW_CTRL_NONE;
	data->initialized = true;
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */
	return 0;
}

static int usart_gd32_poll_in(const struct device *dev, unsigned char *c)
{
	const struct gd32_usart_config *const cfg = dev->config;
	uint32_t status;

	status = usart_flag_get(cfg->reg, USART_FLAG_RBNE);

	if (!status) {
		return -EPERM;
	}

	*c = usart_data_receive(cfg->reg);

	return 0;
}

static void usart_gd32_poll_out(const struct device *dev, unsigned char c)
{
	const struct gd32_usart_config *const cfg = dev->config;

	usart_data_transmit(cfg->reg, c);

	while (usart_flag_get(cfg->reg, USART_FLAG_TBE) == RESET) {
		;
	}
}

static int usart_gd32_err_check(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;
	uint32_t status = USART_STAT(cfg->reg);
	int errors = 0;

	if (status & USART_FLAG_ORERR) {
		usart_flag_clear(cfg->reg, USART_FLAG_ORERR);

		errors |= UART_ERROR_OVERRUN;
	}

	if (status & USART_FLAG_PERR) {
		usart_flag_clear(cfg->reg, USART_FLAG_PERR);

		errors |= UART_ERROR_PARITY;
	}

	if (status & USART_FLAG_FERR) {
		usart_flag_clear(cfg->reg, USART_FLAG_FERR);

		errors |= UART_ERROR_FRAMING;
	}

	usart_flag_clear(cfg->reg, USART_FLAG_NERR);

	return errors;
}

#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
static int usart_gd32_configure(const struct device *dev, const struct uart_config *cfg_new)
{
	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	uint32_t parity_bits;
	uint32_t word_length;
	uint32_t stop_bits_hw;

	if (cfg_new == NULL) {
		return -EINVAL;
	}

	if (cfg_new->baudrate == 0U) {
		return -EINVAL;
	}

	if (cfg_new->flow_ctrl != UART_CFG_FLOW_CTRL_NONE) {
		return -ENOTSUP;
	}

	switch (cfg_new->parity) {
	case UART_CFG_PARITY_NONE:
		parity_bits = USART_PM_NONE;
		break;
	case UART_CFG_PARITY_ODD:
		parity_bits = USART_PM_ODD;
		break;
	case UART_CFG_PARITY_EVEN:
		parity_bits = USART_PM_EVEN;
		break;
	default:
		return -EINVAL;
	}

	switch (cfg_new->data_bits) {
	case UART_CFG_DATA_BITS_8:
	case UART_CFG_DATA_BITS_7:
		break;
	default:
		return -ENOTSUP;
	}

	/* 7 data bits need a parity bit to fill the 8-bit word */
	if (cfg_new->data_bits == UART_CFG_DATA_BITS_7 && cfg_new->parity == UART_CFG_PARITY_NONE) {
		return -ENOTSUP;
	}

	/* Map word length depending on requested data bits and parity */
	if (cfg_new->parity == UART_CFG_PARITY_NONE) {
		/* 8N* uses 8-bit word length */
		word_length = USART_WL_8BIT;
	} else {
		/* With parity: 8 data bits -> 9-bit word length, 7 data bits -> 8-bit */
		word_length = (cfg_new->data_bits == UART_CFG_DATA_BITS_8) ? USART_WL_9BIT
									   : USART_WL_8BIT;
	}

	switch (cfg_new->stop_bits) {
	case UART_CFG_STOP_BITS_1:
		stop_bits_hw = USART_STB_1BIT;
		break;
	case UART_CFG_STOP_BITS_2:
		stop_bits_hw = USART_STB_2BIT;
		break;
	default:
		return -EINVAL;
	}

	if (data->baud_rate == cfg_new->baudrate && data->parity == cfg_new->parity &&
	    data->data_bits == cfg_new->data_bits && data->stop_bits == cfg_new->stop_bits &&
	    data->flow_ctrl == cfg_new->flow_ctrl) {
		return 0;
	}

	unsigned int key = irq_lock();

	usart_disable(cfg->reg);

	usart_parity_config(cfg->reg, parity_bits);
	usart_word_length_set(cfg->reg, word_length);
	usart_stop_bit_set(cfg->reg, stop_bits_hw);
	usart_baudrate_set(cfg->reg, cfg_new->baudrate);

	usart_receive_config(cfg->reg, USART_RECEIVE_ENABLE);
	usart_transmit_config(cfg->reg, USART_TRANSMIT_ENABLE);
	usart_enable(cfg->reg);

	irq_unlock(key);

	data->baud_rate = cfg_new->baudrate;
	data->parity = cfg_new->parity;
	data->data_bits = cfg_new->data_bits;
	data->stop_bits = cfg_new->stop_bits;
	data->flow_ctrl = cfg_new->flow_ctrl;

	return 0;
}

static int usart_gd32_config_get(const struct device *dev, struct uart_config *cfg_out)
{
	struct gd32_usart_data *const data = dev->data;

	if (cfg_out == NULL) {
		return -EINVAL;
	}

	if (!data->initialized) {
		return -ENODEV;
	}

	cfg_out->baudrate = data->baud_rate;
	cfg_out->parity = data->parity;
	cfg_out->stop_bits = data->stop_bits;
	cfg_out->data_bits = data->data_bits;
	cfg_out->flow_ctrl = data->flow_ctrl;

	return 0;
}
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */

#ifdef CONFIG_UART_INTERRUPT_DRIVEN
int usart_gd32_fifo_fill(const struct device *dev, const uint8_t *tx_data,
			 int len)
{
	const struct gd32_usart_config *const cfg = dev->config;
	int num_tx = 0U;

	while ((len - num_tx > 0) &&
	       usart_flag_get(cfg->reg, USART_FLAG_TBE)) {
		usart_data_transmit(cfg->reg, tx_data[num_tx++]);
	}

	return num_tx;
}

int usart_gd32_fifo_read(const struct device *dev, uint8_t *rx_data,
			 const int size)
{
	const struct gd32_usart_config *const cfg = dev->config;
	int num_rx = 0U;

	while ((size - num_rx > 0) &&
	       usart_flag_get(cfg->reg, USART_FLAG_RBNE)) {
		rx_data[num_rx++] = usart_data_receive(cfg->reg);
	}

	return num_rx;
}

void usart_gd32_irq_tx_enable(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;

	usart_interrupt_enable(cfg->reg, USART_INT_TC);
}

void usart_gd32_irq_tx_disable(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;

	usart_interrupt_disable(cfg->reg, USART_INT_TC);
}

int usart_gd32_irq_tx_ready(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;

	return usart_flag_get(cfg->reg, USART_FLAG_TBE) &&
	       usart_interrupt_flag_get(cfg->reg, USART_INT_FLAG_TC);
}

int usart_gd32_irq_tx_complete(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;

	return usart_flag_get(cfg->reg, USART_FLAG_TC);
}

void usart_gd32_irq_rx_enable(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;

	usart_interrupt_enable(cfg->reg, USART_INT_RBNE);
}

void usart_gd32_irq_rx_disable(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;

	usart_interrupt_disable(cfg->reg, USART_INT_RBNE);
}

int usart_gd32_irq_rx_ready(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;

	return usart_flag_get(cfg->reg, USART_FLAG_RBNE);
}

void usart_gd32_irq_err_enable(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;

	usart_interrupt_enable(cfg->reg, USART_INT_ERR);
	usart_interrupt_enable(cfg->reg, USART_INT_PERR);
}

void usart_gd32_irq_err_disable(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;

	usart_interrupt_disable(cfg->reg, USART_INT_ERR);
	usart_interrupt_disable(cfg->reg, USART_INT_PERR);
}

int usart_gd32_irq_is_pending(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;

	return ((usart_flag_get(cfg->reg, USART_FLAG_RBNE) &&
		 usart_interrupt_flag_get(cfg->reg, USART_INT_FLAG_RBNE)) ||
		(usart_flag_get(cfg->reg, USART_FLAG_TC) &&
		 usart_interrupt_flag_get(cfg->reg, USART_INT_FLAG_TC)));
}

void usart_gd32_irq_callback_set(const struct device *dev,
				 uart_irq_callback_user_data_t cb,
				 void *user_data)
{
	struct gd32_usart_data *const data = dev->data;

	data->user_cb = cb;
	data->user_data = user_data;
}
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */

#ifdef CONFIG_UART_ASYNC_API
/*
 * Asynchronous API over the DMA, on the USART with separate data registers
 * (TDATA/RDATA). TX: the DMA writes TDATA, the transmission complete
 * interrupt ends the transfer. RX: the DMA reads RDATA into the buffer; the
 * idle line interrupt starts the receive timeout, which reports the new data,
 * and a full buffer is replaced by the next one given by the application.
 */

static void usart_gd32_async_event(const struct device *dev, struct uart_event *evt)
{
	struct gd32_usart_data *const data = dev->data;

	if (data->async_cb != NULL) {
		data->async_cb(dev, evt, data->async_user_data);
	}
}

static int usart_gd32_dma_start(const struct device *dev, struct gd32_usart_dma *dma, bool tx,
				dma_callback_t cb)
{
	const struct gd32_usart_config *const cfg = dev->config;

	memset(&dma->dma_cfg, 0, sizeof(dma->dma_cfg));
	memset(&dma->blk, 0, sizeof(dma->blk));

	dma->dma_cfg.channel_direction = tx ? MEMORY_TO_PERIPHERAL : PERIPHERAL_TO_MEMORY;
	dma->dma_cfg.dma_slot = dma->slot;
	dma->dma_cfg.channel_priority = dma->priority;
	dma->dma_cfg.source_data_size = 1U;
	dma->dma_cfg.dest_data_size = 1U;
	dma->dma_cfg.source_burst_length = 1U;
	dma->dma_cfg.dest_burst_length = 1U;
	dma->dma_cfg.block_count = 1U;
	dma->dma_cfg.head_block = &dma->blk;
	dma->dma_cfg.dma_callback = cb;
	dma->dma_cfg.user_data = (void *)dev;

	dma->blk.block_size = dma->len;
	if (tx) {
		dma->blk.source_address = (uint32_t)dma->buf;
		dma->blk.source_addr_adj = DMA_ADDR_ADJ_INCREMENT;
		dma->blk.dest_address = (uint32_t)&USART_TDATA(cfg->reg);
		dma->blk.dest_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	} else {
		dma->blk.source_address = (uint32_t)&USART_RDATA(cfg->reg);
		dma->blk.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
		dma->blk.dest_address = (uint32_t)dma->buf;
		dma->blk.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	}

	if (dma_config(dma->dma_dev, dma->channel, &dma->dma_cfg) < 0) {
		return -EIO;
	}

	return dma_start(dma->dma_dev, dma->channel);
}

/* Bytes the RX DMA has written in the current buffer */
static size_t usart_gd32_rx_count(struct gd32_usart_dma *dma)
{
	struct dma_status stat;

	if (dma_get_status(dma->dma_dev, dma->channel, &stat) < 0) {
		return dma->offset;
	}

	return dma->len - stat.pending_length;
}

static void usart_gd32_rx_report(const struct device *dev)
{
	struct gd32_usart_data *const data = dev->data;
	struct gd32_usart_dma *rx = &data->dma_rx;
	size_t count = usart_gd32_rx_count(rx);
	struct uart_event evt = {
		.type = UART_RX_RDY,
		.data.rx.buf = rx->buf,
		.data.rx.offset = rx->offset,
		.data.rx.len = count - rx->offset,
	};

	if (count > rx->offset) {
		rx->offset = count;
		usart_gd32_async_event(dev, &evt);
	}
}

static void usart_gd32_rx_release(const struct device *dev, uint8_t **buf)
{
	struct uart_event evt = {
		.type = UART_RX_BUF_RELEASED,
		.data.rx_buf.buf = *buf,
	};

	if (*buf != NULL) {
		*buf = NULL;
		usart_gd32_async_event(dev, &evt);
	}
}

static void usart_gd32_rx_stop(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	struct uart_event evt = {
		.type = UART_RX_DISABLED,
	};

	usart_interrupt_disable(cfg->reg, USART_INT_IDLE);
	USART_CTL2(cfg->reg) &= ~USART_CTL2_DENR;
	(void)dma_stop(data->dma_rx.dma_dev, data->dma_rx.channel);
	data->dma_rx.enabled = false;
	(void)k_work_cancel_delayable(&data->dma_rx.timeout_work);

	usart_gd32_rx_release(dev, &data->dma_rx.buf);
	usart_gd32_rx_release(dev, &data->rx_next_buf);
	usart_gd32_async_event(dev, &evt);
}

static void usart_gd32_rx_dma_cb(const struct device *dma_dev, void *user_data, uint32_t channel,
				 int status)
{
	const struct device *dev = user_data;
	struct gd32_usart_data *const data = dev->data;
	struct gd32_usart_dma *rx = &data->dma_rx;
	struct uart_event evt = {
		.type = UART_RX_BUF_REQUEST,
	};
	unsigned int key = irq_lock();

	if (!rx->enabled) {
		irq_unlock(key);
		return;
	}

	/* The buffer is full: report its end and switch to the next one */
	(void)k_work_cancel_delayable(&rx->timeout_work);
	usart_gd32_rx_report(dev);
	usart_gd32_rx_release(dev, &rx->buf);

	if (data->rx_next_buf == NULL) {
		usart_gd32_rx_stop(dev);
		irq_unlock(key);
		return;
	}

	rx->buf = data->rx_next_buf;
	rx->len = data->rx_next_len;
	rx->offset = 0U;
	data->rx_next_buf = NULL;
	data->rx_next_len = 0U;

	if (usart_gd32_dma_start(dev, rx, false, usart_gd32_rx_dma_cb) < 0) {
		usart_gd32_rx_stop(dev);
		irq_unlock(key);
		return;
	}

	usart_gd32_async_event(dev, &evt);
	irq_unlock(key);
}

static void usart_gd32_rx_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct gd32_usart_dma *rx = CONTAINER_OF(dwork, struct gd32_usart_dma, timeout_work);
	struct gd32_usart_data *data = CONTAINER_OF(rx, struct gd32_usart_data, dma_rx);
	unsigned int key = irq_lock();

	if (rx->enabled) {
		usart_gd32_rx_report(data->dev);
	}

	irq_unlock(key);
}

static void usart_gd32_tx_done(const struct device *dev, enum uart_event_type type)
{
	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	struct gd32_usart_dma *tx = &data->dma_tx;
	struct dma_status stat;
	struct uart_event evt = {
		.type = type,
		.data.tx.buf = tx->buf,
		.data.tx.len = tx->len,
	};

	usart_interrupt_disable(cfg->reg, USART_INT_TC);
	USART_CTL2(cfg->reg) &= ~USART_CTL2_DENT;
	(void)k_work_cancel_delayable(&tx->timeout_work);

	if (type == UART_TX_ABORTED) {
		if (dma_get_status(tx->dma_dev, tx->channel, &stat) == 0) {
			evt.data.tx.len = tx->len - stat.pending_length;
		}
		(void)dma_stop(tx->dma_dev, tx->channel);
	}

	tx->enabled = false;
	tx->buf = NULL;
	usart_gd32_async_event(dev, &evt);
}

static void usart_gd32_tx_dma_cb(const struct device *dma_dev, void *user_data, uint32_t channel,
				 int status)
{
	const struct device *dev = user_data;
	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;

	if (!data->dma_tx.enabled) {
		return;
	}

	if (status < 0) {
		usart_gd32_tx_done(dev, UART_TX_ABORTED);
		return;
	}

	/* The last byte is still being shifted out: wait for the end */
	usart_interrupt_enable(cfg->reg, USART_INT_TC);
}

static void usart_gd32_tx_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct gd32_usart_dma *tx = CONTAINER_OF(dwork, struct gd32_usart_dma, timeout_work);
	struct gd32_usart_data *data = CONTAINER_OF(tx, struct gd32_usart_data, dma_tx);
	unsigned int key = irq_lock();

	if (tx->enabled) {
		usart_gd32_tx_done(data->dev, UART_TX_ABORTED);
	}

	irq_unlock(key);
}

static void usart_gd32_async_isr(const struct device *dev)
{
	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	struct gd32_usart_dma *rx = &data->dma_rx;

	if (data->dma_tx.enabled && usart_interrupt_flag_get(cfg->reg, USART_INT_FLAG_TC)) {
		usart_flag_clear(cfg->reg, USART_FLAG_TC);
		usart_gd32_tx_done(dev, UART_TX_DONE);
	}

	if (usart_interrupt_flag_get(cfg->reg, USART_INT_FLAG_IDLE)) {
		usart_flag_clear(cfg->reg, USART_FLAG_IDLE);

		if (rx->enabled) {
			if (rx->timeout == 0) {
				usart_gd32_rx_report(dev);
			} else if (rx->timeout != SYS_FOREVER_US) {
				(void)k_work_reschedule(&rx->timeout_work, K_USEC(rx->timeout));
			}
		}
	}

	/* Keep the reception going after an error */
	if (rx->enabled) {
		(void)usart_gd32_err_check(dev);
	}
}

static int usart_gd32_async_callback_set(const struct device *dev, uart_callback_t callback,
					 void *user_data)
{
	struct gd32_usart_data *const data = dev->data;

	data->async_cb = callback;
	data->async_user_data = user_data;

	return 0;
}

static int usart_gd32_async_tx(const struct device *dev, const uint8_t *buf, size_t len,
			       int32_t timeout)
{
	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	struct gd32_usart_dma *tx = &data->dma_tx;
	unsigned int key;
	int ret;

	if (tx->dma_dev == NULL || !device_is_ready(tx->dma_dev)) {
		return -ENODEV;
	}

	key = irq_lock();

	if (tx->enabled) {
		irq_unlock(key);
		return -EBUSY;
	}

	tx->buf = (uint8_t *)buf;
	tx->len = len;
	tx->enabled = true;

	usart_flag_clear(cfg->reg, USART_FLAG_TC);
	ret = usart_gd32_dma_start(dev, tx, true, usart_gd32_tx_dma_cb);
	if (ret < 0) {
		tx->enabled = false;
		irq_unlock(key);
		return ret;
	}

	USART_CTL2(cfg->reg) |= USART_CTL2_DENT;

	if (timeout != SYS_FOREVER_US) {
		(void)k_work_reschedule(&tx->timeout_work, K_USEC(timeout));
	}

	irq_unlock(key);

	return 0;
}

static int usart_gd32_async_tx_abort(const struct device *dev)
{
	struct gd32_usart_data *const data = dev->data;
	unsigned int key = irq_lock();

	if (!data->dma_tx.enabled) {
		irq_unlock(key);
		return -EFAULT;
	}

	usart_gd32_tx_done(dev, UART_TX_ABORTED);
	irq_unlock(key);

	return 0;
}

static int usart_gd32_async_rx_enable(const struct device *dev, uint8_t *buf, size_t len,
				      int32_t timeout)
{
	const struct gd32_usart_config *const cfg = dev->config;
	struct gd32_usart_data *const data = dev->data;
	struct gd32_usart_dma *rx = &data->dma_rx;
	struct uart_event evt = {
		.type = UART_RX_BUF_REQUEST,
	};
	unsigned int key;
	int ret;

	if (rx->dma_dev == NULL || !device_is_ready(rx->dma_dev)) {
		return -ENODEV;
	}

	key = irq_lock();

	if (rx->enabled) {
		irq_unlock(key);
		return -EBUSY;
	}

	rx->buf = buf;
	rx->len = len;
	rx->offset = 0U;
	rx->timeout = timeout;
	data->rx_next_buf = NULL;
	data->rx_next_len = 0U;

	/* Drop what was received before */
	(void)usart_gd32_err_check(dev);
	usart_flag_clear(cfg->reg, USART_FLAG_RBNE);
	usart_flag_clear(cfg->reg, USART_FLAG_IDLE);

	ret = usart_gd32_dma_start(dev, rx, false, usart_gd32_rx_dma_cb);
	if (ret < 0) {
		irq_unlock(key);
		return ret;
	}

	rx->enabled = true;
	USART_CTL2(cfg->reg) |= USART_CTL2_DENR;
	usart_interrupt_enable(cfg->reg, USART_INT_IDLE);

	usart_gd32_async_event(dev, &evt);
	irq_unlock(key);

	return 0;
}

static int usart_gd32_async_rx_buf_rsp(const struct device *dev, uint8_t *buf, size_t len)
{
	struct gd32_usart_data *const data = dev->data;
	unsigned int key = irq_lock();
	int ret = 0;

	if (!data->dma_rx.enabled) {
		ret = -EACCES;
	} else if (data->rx_next_buf != NULL) {
		ret = -EBUSY;
	} else {
		data->rx_next_buf = buf;
		data->rx_next_len = len;
	}

	irq_unlock(key);

	return ret;
}

static int usart_gd32_async_rx_disable(const struct device *dev)
{
	struct gd32_usart_data *const data = dev->data;
	unsigned int key = irq_lock();

	if (!data->dma_rx.enabled) {
		irq_unlock(key);
		return -EFAULT;
	}

	usart_gd32_rx_report(dev);
	usart_gd32_rx_stop(dev);
	irq_unlock(key);

	return 0;
}

static int usart_gd32_async_init(const struct device *dev)
{
	struct gd32_usart_data *const data = dev->data;

	data->dev = dev;
	k_work_init_delayable(&data->dma_tx.timeout_work, usart_gd32_tx_timeout);
	k_work_init_delayable(&data->dma_rx.timeout_work, usart_gd32_rx_timeout);

	/* The DMA controller is initialized later than the console: checked on use */
	return 0;
}
#endif /* CONFIG_UART_ASYNC_API */

static DEVICE_API(uart, usart_gd32_driver_api) = {
	.poll_in = usart_gd32_poll_in,
	.poll_out = usart_gd32_poll_out,
	.err_check = usart_gd32_err_check,
#ifdef CONFIG_UART_USE_RUNTIME_CONFIGURE
	.configure = usart_gd32_configure,
	.config_get = usart_gd32_config_get,
#endif /* CONFIG_UART_USE_RUNTIME_CONFIGURE */
#ifdef CONFIG_UART_INTERRUPT_DRIVEN
	.fifo_fill = usart_gd32_fifo_fill,
	.fifo_read = usart_gd32_fifo_read,
	.irq_tx_enable = usart_gd32_irq_tx_enable,
	.irq_tx_disable = usart_gd32_irq_tx_disable,
	.irq_tx_ready = usart_gd32_irq_tx_ready,
	.irq_tx_complete = usart_gd32_irq_tx_complete,
	.irq_rx_enable = usart_gd32_irq_rx_enable,
	.irq_rx_disable = usart_gd32_irq_rx_disable,
	.irq_rx_ready = usart_gd32_irq_rx_ready,
	.irq_err_enable = usart_gd32_irq_err_enable,
	.irq_err_disable = usart_gd32_irq_err_disable,
	.irq_is_pending = usart_gd32_irq_is_pending,
	.irq_callback_set = usart_gd32_irq_callback_set,
#endif /* CONFIG_UART_INTERRUPT_DRIVEN */
#ifdef CONFIG_UART_ASYNC_API
	.callback_set = usart_gd32_async_callback_set,
	.tx = usart_gd32_async_tx,
	.tx_abort = usart_gd32_async_tx_abort,
	.rx_enable = usart_gd32_async_rx_enable,
	.rx_buf_rsp = usart_gd32_async_rx_buf_rsp,
	.rx_disable = usart_gd32_async_rx_disable,
#endif /* CONFIG_UART_ASYNC_API */
};

#ifdef USART_GD32_HAS_IRQ
#define GD32_USART_IRQ_HANDLER(n)						\
	static void usart_gd32_config_func_##n(const struct device *dev)	\
	{									\
		IRQ_CONNECT(DT_INST_IRQN(n),					\
			    DT_INST_IRQ(n, priority),				\
			    usart_gd32_isr,					\
			    DEVICE_DT_INST_GET(n),				\
			    0);							\
		irq_enable(DT_INST_IRQN(n));					\
	}
#define GD32_USART_IRQ_HANDLER_FUNC_INIT(n)					\
	.irq_config_func = usart_gd32_config_func_##n
#else /* USART_GD32_HAS_IRQ */
#define GD32_USART_IRQ_HANDLER(n)
#define GD32_USART_IRQ_HANDLER_FUNC_INIT(n)
#endif /* USART_GD32_HAS_IRQ */

#ifdef CONFIG_UART_ASYNC_API
#define GD32_USART_DMA(n, dir)                                                                     \
	.dma_##dir = COND_CODE_1(DT_INST_DMAS_HAS_NAME(n, dir),		\
		({								\
			.dma_dev = DEVICE_DT_GET(DT_INST_DMAS_CTLR_BY_NAME(n, dir)), \
			.channel = DT_INST_DMAS_CELL_BY_NAME(n, dir, channel),	\
			.slot = DT_INST_DMAS_CELL_BY_NAME(n, dir, slot),	\
			.priority = GD32_DMA_CONFIG_PRIORITY(			\
				DT_INST_DMAS_CELL_BY_NAME(n, dir, config)),	\
		}),							\
		({0})),
#else
#define GD32_USART_DMA(n, dir)
#endif /* CONFIG_UART_ASYNC_API */

#define GD32_USART_INIT(n)							\
	PINCTRL_DT_INST_DEFINE(n);						\
	GD32_USART_IRQ_HANDLER(n)						\
	static struct gd32_usart_data usart_gd32_data_##n = {			\
		.baud_rate = DT_INST_PROP(n, current_speed),			\
		GD32_USART_DMA(n, tx)						\
		GD32_USART_DMA(n, rx)						\
	};									\
	static const struct gd32_usart_config usart_gd32_config_##n = {		\
		.reg = DT_INST_REG_ADDR(n),					\
		.clkid = DT_INST_CLOCKS_CELL(n, id),				\
		.reset = RESET_DT_SPEC_INST_GET(n),				\
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),			\
		.parity = DT_INST_ENUM_IDX(n, parity),				\
		 GD32_USART_IRQ_HANDLER_FUNC_INIT(n)				\
	};									\
	DEVICE_DT_INST_DEFINE(n, usart_gd32_init,				\
			      NULL,						\
			      &usart_gd32_data_##n,				\
			      &usart_gd32_config_##n, PRE_KERNEL_1,		\
			      CONFIG_SERIAL_INIT_PRIORITY,			\
			      &usart_gd32_driver_api);

DT_INST_FOREACH_STATUS_OKAY(GD32_USART_INIT)

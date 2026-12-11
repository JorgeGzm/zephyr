/*
 * Copyright (c) 2026 Jorge Guzman
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * UART transport of esp-hosted-mcu, as the coprocessor's uart_slave_api.c
 * speaks it: each frame is the 12-byte payload header followed by exactly
 * len payload bytes, back to back, with no padding and no handshake or
 * data-ready lines. The header checksum covers header and payload with the
 * checksum field taken as zero, in both directions.
 *
 * Reception runs continuously on the UART asynchronous API (DMA on most
 * controllers) into a ring buffer, so bytes are never lost while the event
 * thread is busy. The thread then pulls whole frames out of the ring. With no
 * framing bytes on the wire, a header that does not validate means the
 * stream is out of step: drop one byte and look again.
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/ring_buffer.h>

#include "esp_hosted_mcu.h"

#define DT_DRV_COMPAT espressif_esp_hosted_mcu

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(esp_hosted_mcu_uart, CONFIG_ESP_HOSTED_MCU_LOG_LEVEL);

/* After releasing reset, time for the coprocessor to go down (ms). */
#define ESP_HOSTED_MCU_UART_RESET_QUIET_MS 100
#define ESP_HOSTED_MCU_UART_REPORT_MS      1000
/* Delay from line idle to handing the bytes over (us); one tick here. */
#define ESP_HOSTED_MCU_UART_RX_IDLE_US     100
/*
 * Delivery delay of the UART driver past a frame's wire time. Measured on
 * the STM32H743 at 4 Mbaud: at most 0.2 ms in 13 min of traffic; 5 ms keeps
 * a wide margin and still drops a false header quickly.
 */
#define ESP_HOSTED_MCU_UART_RX_LATENCY_MS  5

/* Bytes per DMA receive buffer; two alternate. */
#define ESP_HOSTED_MCU_UART_RX_CHUNK 512

/*
 * DMA buffers must not share cache lines with anything the CPU writes, and
 * on a controller that refuses cached memory they must sit in a non-cached
 * region.
 */
#if defined(CONFIG_NOCACHE_MEMORY)
#define ESP_HOSTED_MCU_UART_DMA_ATTR __nocache __aligned(ESP_HOSTED_MCU_DMA_ALIGN)
#else
#define ESP_HOSTED_MCU_UART_DMA_ATTR __aligned(ESP_HOSTED_MCU_DMA_ALIGN)
#endif

struct esp_hosted_mcu_uart_config {
	const struct device *uart;
	struct gpio_dt_spec reset_gpio;
};

struct esp_hosted_mcu_uart_data {
	const struct device *uart;
	struct ring_buf ring;
	struct k_spinlock ring_lock;
	struct k_sem rx_sem;
	struct k_sem tx_done;
	struct k_work rx_restart;
	uint8_t next_chunk;
	uint32_t baud;
	/* Counters, reported in the log when they move. */
	uint32_t resync_bytes;
	uint32_t bad_sum;
	uint32_t ring_overflow;
	uint32_t rx_errors;
	uint8_t last_skipped;
};

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) <= 1,
	     "only one esp-hosted-mcu uart instance supported");

const struct esp_hosted_mcu_uart_config esp_hosted_mcu_uart_config_0 = {
	.uart = DEVICE_DT_GET(DT_INST_BUS(0)),
	.reset_gpio = GPIO_DT_SPEC_INST_GET(0, reset_gpios),
};

static struct esp_hosted_mcu_uart_data esp_hosted_mcu_uart_data_0;

static uint8_t ring_mem[CONFIG_ESP_HOSTED_MCU_UART_RX_RING_SIZE];
static uint8_t rx_chunk[2][ESP_HOSTED_MCU_UART_RX_CHUNK] ESP_HOSTED_MCU_UART_DMA_ATTR;
static uint8_t tx_dma[ESP_HOSTED_MCU_FRAME_SIZE] ESP_HOSTED_MCU_UART_DMA_ATTR;

/* Time on the wire for n bytes at 10 bits per byte (8N1), in ms rounded up. */
static uint32_t esp_hosted_mcu_uart_wire_ms(const struct esp_hosted_mcu_uart_data *data, uint32_t n)
{
	return (n * 10U * 1000U + data->baud - 1U) / data->baud;
}

static void esp_hosted_mcu_uart_rx_start(struct esp_hosted_mcu_uart_data *data)
{
	data->next_chunk = 1;
	/*
	 * Not 0: with 0 the STM32 driver hands the bytes over inside the idle
	 * interrupt, reading the DMA counter while the DMA may still be moving
	 * the last character (2.5 us at 4 Mbaud). That byte then waits for the
	 * next frame and the current one looks truncated. A short inactivity
	 * timeout reads the counter after the DMA is done.
	 */
	int ret = uart_rx_enable(data->uart, rx_chunk[0], sizeof(rx_chunk[0]),
				 ESP_HOSTED_MCU_UART_RX_IDLE_US);

	if (ret != 0) {
		LOG_ERR("uart_rx_enable failed: %d", ret);
	}
}

static void esp_hosted_mcu_uart_rx_restart(struct k_work *work)
{
	struct esp_hosted_mcu_uart_data *data =
		CONTAINER_OF(work, struct esp_hosted_mcu_uart_data, rx_restart);

	esp_hosted_mcu_uart_rx_start(data);
}

static void esp_hosted_mcu_uart_cb(const struct device *dev, struct uart_event *evt,
				   void *user_data)
{
	struct esp_hosted_mcu_uart_data *data = user_data;

	switch (evt->type) {
	case UART_RX_RDY: {
		const uint8_t *p = evt->data.rx.buf + evt->data.rx.offset;
		size_t len = evt->data.rx.len;
		uint32_t put = 0;

		K_SPINLOCK(&data->ring_lock) {
			put = ring_buf_put(&data->ring, p, len);
		}
		if (put < len) {
			data->ring_overflow += len - put;
		}
		k_sem_give(&data->rx_sem);
		break;
	}
	case UART_RX_BUF_REQUEST:
		(void)uart_rx_buf_rsp(dev, rx_chunk[data->next_chunk], sizeof(rx_chunk[0]));
		data->next_chunk ^= 1U;
		break;
	case UART_RX_STOPPED:
		/* Overrun, framing or parity error: the stream resyncs below. */
		data->rx_errors++;
		break;
	case UART_RX_DISABLED:
		/* Reception must never stop; restart it outside the callback. */
		k_work_submit(&data->rx_restart);
		break;
	case UART_TX_DONE:
	case UART_TX_ABORTED:
		k_sem_give(&data->tx_done);
		break;
	default:
		break;
	}
}

static int esp_hosted_mcu_uart_init(const struct device *dev)
{
	const struct esp_hosted_mcu_config *cfg = dev->config;
	const struct esp_hosted_mcu_uart_config *ucfg = cfg->transport_config;
	struct esp_hosted_mcu_uart_data *data = &esp_hosted_mcu_uart_data_0;
	struct uart_config uc;
	int ret;

	if (!device_is_ready(ucfg->uart)) {
		LOG_ERR("UART not ready");
		return -ENODEV;
	}
	if (!gpio_is_ready_dt(&ucfg->reset_gpio)) {
		LOG_ERR("reset GPIO not ready");
		return -ENODEV;
	}

	data->uart = ucfg->uart;
	ret = uart_config_get(data->uart, &uc);
	data->baud = (ret == 0 && uc.baudrate != 0U) ? uc.baudrate : 115200U;

	ring_buf_init(&data->ring, sizeof(ring_mem), ring_mem);
	k_sem_init(&data->rx_sem, 0, 1);
	k_sem_init(&data->tx_done, 0, 1);
	k_work_init(&data->rx_restart, esp_hosted_mcu_uart_rx_restart);

	ret = uart_callback_set(data->uart, esp_hosted_mcu_uart_cb, data);
	if (ret != 0) {
		LOG_ERR("UART has no asynchronous API: %d", ret);
		return ret;
	}

	if (gpio_pin_configure_dt(&ucfg->reset_gpio, GPIO_OUTPUT_ACTIVE)) {
		return -EIO;
	}

	/*
	 * Listen before the reset: the coprocessor announces itself with a
	 * boot event as soon as it is up, and that frame must not be lost.
	 * Bytes from before the reset are flushed once it is released.
	 */
	esp_hosted_mcu_uart_rx_start(data);

	/* Same pulse as the SPI transport: rest, assert, rest. */
	gpio_pin_set_dt(&ucfg->reset_gpio, 0);
	k_msleep(CONFIG_ESP_HOSTED_MCU_RESET_PULSE_MS);
	gpio_pin_set_dt(&ucfg->reset_gpio, 1);

	/*
	 * A coprocessor may restart on the release rather than on the
	 * assertion, and until then it can still be sending frames of the
	 * previous session. Let it go down, then drop whatever it sent.
	 */
	k_msleep(ESP_HOSTED_MCU_UART_RESET_QUIET_MS);
	K_SPINLOCK(&data->ring_lock) {
		ring_buf_reset(&data->ring);
	}

	/*
	 * Unlike SPI, the link shows when the coprocessor is up: it sends its
	 * boot event. Wait for the first bytes instead of a fixed delay, and
	 * let the frame finish arriving before the core asks for the version.
	 */
	k_sem_reset(&data->rx_sem);
	if (k_sem_take(&data->rx_sem, K_MSEC(CONFIG_ESP_HOSTED_MCU_UART_BOOT_WAIT_MS)) != 0) {
		LOG_WRN("no boot event from the coprocessor in %d ms",
			CONFIG_ESP_HOSTED_MCU_UART_BOOT_WAIT_MS);
	} else {
		k_msleep(esp_hosted_mcu_uart_wire_ms(data, ESP_HOSTED_MCU_FRAME_SIZE));
		k_sem_give(&data->rx_sem);
	}

	LOG_INF("UART link at %u baud", data->baud);
	return 0;
}

static uint32_t esp_hosted_mcu_uart_avail(struct esp_hosted_mcu_uart_data *data)
{
	uint32_t n = 0;

	K_SPINLOCK(&data->ring_lock) {
		n = ring_buf_size_get(&data->ring);
	}
	return n;
}

static void esp_hosted_mcu_uart_wait_for_rx(const struct device *dev, k_timeout_t timeout)
{
	ARG_UNUSED(dev);

	k_sem_take(&esp_hosted_mcu_uart_data_0.rx_sem, timeout);
}

static bool esp_hosted_mcu_uart_data_ready(const struct device *dev)
{
	ARG_UNUSED(dev);

	return esp_hosted_mcu_uart_avail(&esp_hosted_mcu_uart_data_0) >= ESP_HOSTED_MCU_HEADER_SIZE;
}

/* Drop one byte from the stream: the header at its head did not hold up. */
static void esp_hosted_mcu_uart_skip(struct esp_hosted_mcu_uart_data *data)
{
	K_SPINLOCK(&data->ring_lock) {
		(void)ring_buf_get(&data->ring, &data->last_skipped, 1);
	}
	data->resync_bytes++;
}

static void esp_hosted_mcu_uart_report(struct esp_hosted_mcu_uart_data *data)
{
	static uint32_t last_sum;
	static uint32_t last_resync;
	static uint32_t last_overflow;
	static uint32_t last_err;
	static int64_t last_ms = -ESP_HOSTED_MCU_UART_REPORT_MS;
	int64_t now = k_uptime_get();

	/* At most once a second: a noisy line moves the counters every byte. */
	if (now - last_ms < ESP_HOSTED_MCU_UART_REPORT_MS) {
		return;
	}
	if (data->bad_sum != last_sum || data->resync_bytes != last_resync ||
	    data->ring_overflow != last_overflow || data->rx_errors != last_err) {
		LOG_WRN("rx: %u checksum errors, %u bytes skipped (last 0x%02x), "
			"%u ring overflow, %u uart errors",
			data->bad_sum, data->resync_bytes, data->last_skipped, data->ring_overflow,
			data->rx_errors);
		last_ms = now;
		last_sum = data->bad_sum;
		last_resync = data->resync_bytes;
		last_overflow = data->ring_overflow;
		last_err = data->rx_errors;
	}
}

/*
 * Pull one whole frame out of the ring into rx. Returns its length, or 0 if
 * no complete frame is there (an idle poll for the core).
 */
static int esp_hosted_mcu_uart_read_frame(struct esp_hosted_mcu_uart_data *data, uint8_t *rx)
{
	struct esp_hosted_mcu_header hdr;
	uint32_t total;
	int ret = 0;

	while (esp_hosted_mcu_uart_avail(data) >= ESP_HOSTED_MCU_HEADER_SIZE) {
		uint32_t got = 0;

		K_SPINLOCK(&data->ring_lock) {
			got = ring_buf_peek(&data->ring, (uint8_t *)&hdr, sizeof(hdr));
		}
		if (got != sizeof(hdr) || hdr.offset != ESP_HOSTED_MCU_HEADER_SIZE ||
		    hdr.len == 0 || hdr.len > ESP_HOSTED_MCU_MAX_PAYLOAD ||
		    hdr.if_type >= ESP_HOSTED_MCU_MAX_IF) {
			esp_hosted_mcu_uart_skip(data);
			continue;
		}

		total = ESP_HOSTED_MCU_HEADER_SIZE + hdr.len;

		/*
		 * The rest of the frame is on its way: it left the coprocessor
		 * in one go. Give it twice its wire time plus the UART driver's
		 * own delivery delay (idle timer, then the system work queue);
		 * if it still has not arrived, this was no header.
		 */
		k_timepoint_t end = sys_timepoint_calc(
			K_MSEC(esp_hosted_mcu_uart_wire_ms(data, 2U * total + 64U) +
			       ESP_HOSTED_MCU_UART_RX_LATENCY_MS));

		while (esp_hosted_mcu_uart_avail(data) < total && !sys_timepoint_expired(end)) {
			k_sem_take(&data->rx_sem, K_MSEC(1));
		}
		if (esp_hosted_mcu_uart_avail(data) < total) {
			esp_hosted_mcu_uart_skip(data);
			continue;
		}

		K_SPINLOCK(&data->ring_lock) {
			(void)ring_buf_peek(&data->ring, rx, total);
		}

		if (IS_ENABLED(CONFIG_ESP_HOSTED_MCU_UART_CHECKSUM)) {
			struct esp_hosted_mcu_header *h = (struct esp_hosted_mcu_header *)rx;
			uint16_t want = h->checksum;

			h->checksum = 0;
			if (esp_hosted_mcu_checksum(rx, (uint16_t)total) != want) {
				data->bad_sum++;
				esp_hosted_mcu_uart_skip(data);
				continue;
			}
			h->checksum = want;
		}

		K_SPINLOCK(&data->ring_lock) {
			(void)ring_buf_get(&data->ring, NULL, total);
		}
		ret = (int)total;
		break;
	}

	esp_hosted_mcu_uart_report(data);
	return ret;
}

static int esp_hosted_mcu_uart_send(struct esp_hosted_mcu_uart_data *data, const uint8_t *tx,
				    uint16_t len)
{
	int ret;

	if (len > sizeof(tx_dma)) {
		return -EMSGSIZE;
	}

	/* The core's buffer may be cached; the DMA reads a non-cached copy. */
	memcpy(tx_dma, tx, len);
	k_sem_reset(&data->tx_done);

	ret = uart_tx(data->uart, tx_dma, len, SYS_FOREVER_US);
	if (ret != 0) {
		LOG_ERR("uart_tx failed: %d", ret);
		return ret;
	}

	if (k_sem_take(&data->tx_done, K_MSEC(100U + esp_hosted_mcu_uart_wire_ms(data, len))) !=
	    0) {
		(void)uart_tx_abort(data->uart);
		LOG_ERR("uart_tx timed out");
		return -ETIMEDOUT;
	}

	return 0;
}

static int esp_hosted_mcu_uart_transfer(const struct device *dev, const uint8_t *tx,
					uint16_t tx_len, uint8_t *rx)
{
	struct esp_hosted_mcu_uart_data *data = &esp_hosted_mcu_uart_data_0;

	ARG_UNUSED(dev);

	/*
	 * The link is full duplex with independent directions: a transmit
	 * never carries a frame back, so there is nothing to stash.
	 */
	if (tx != NULL) {
		return esp_hosted_mcu_uart_send(data, tx, tx_len);
	}
	if (rx != NULL) {
		return esp_hosted_mcu_uart_read_frame(data, rx);
	}
	return 0;
}

const struct esp_hosted_mcu_transport_api esp_hosted_mcu_uart_api = {
	.init = esp_hosted_mcu_uart_init,
	.transfer = esp_hosted_mcu_uart_transfer,
	.data_ready = esp_hosted_mcu_uart_data_ready,
	.wait_for_rx = esp_hosted_mcu_uart_wait_for_rx,
};

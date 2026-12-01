/*
 * Copyright (c) 2026 Jorge Guzman
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Zephyr half of the GD32W51x Wi-Fi driver (see gd32w51x_wifi_sdk.h): an
 * Ethernet interface on the native network stack with Wi-Fi management
 * offload. The supplicant runs inside the prebuilt library; frames cross by
 * copy.
 *
 * Every call into the library runs on the control work queue: switching
 * between station and access point closes and reopens the MAC, which deletes
 * and recreates the tasks of the library, and the queue also serializes the
 * management requests.
 */

#define DT_DRV_COMPAT gd_gd32w51x_wifi

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/conn_mgr/connectivity_wifi_mgmt.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/dhcpv4.h>
#include <zephyr/net/dhcpv4_server.h>
#include <zephyr/net/wifi_mgmt.h>

#include "gd32w51x_wifi_sdk.h"

LOG_MODULE_REGISTER(wifi_gd32w51x, CONFIG_WIFI_LOG_LEVEL);

#define GD32W51X_WIFI_SCAN_TIMEOUT K_SECONDS(10)
#define GD32W51X_WIFI_AP_CHANNEL   6
#define GD32W51X_WIFI_TX_RETRIES   50
#define GD32W51X_WIFI_TX_WAIT_US   500

/* Access point address and first address handed out by its DHCP server */
#define GD32W51X_WIFI_AP_ADDR      0xc0a80401U /* 192.168.4.1 */
#define GD32W51X_WIFI_AP_NETMASK   0xffffff00U
#define GD32W51X_WIFI_AP_POOL_BASE 0xc0a80402U

struct gd32w51x_wifi_data {
	struct net_if *iface;
	uint8_t mac[GD32W51X_WIFI_MAC_LEN];
	bool ready;

	/* Control work queue: one request at a time */
	struct k_work_q ctl_q;
	struct k_work ctl_work;
	struct k_work init_work;
	struct k_mutex ctl_lock;
	struct k_sem ctl_done;
	int (*ctl_fn)(struct gd32w51x_wifi_data *data);
	int ctl_ret;

	/* Request arguments */
	char ssid[GD32W51X_WIFI_SSID_MAX_LEN + 1];
	char passwd[GD32W51X_WIFI_PASSWD_MAX_LEN + 1];
	uint8_t channel;
	enum wifi_security_type security;
	scan_result_cb_t scan_cb;
	uint8_t bssid[GD32W51X_WIFI_MAC_LEN];

	/* State */
	struct k_sem scan_sem;
	volatile bool scan_ok;
	enum wifi_iface_mode mode;
	volatile bool connecting;
	volatile bool connected;

	/* Transmit bounce buffer */
	struct k_mutex tx_lock;
	uint8_t txbuf[NET_ETH_MAX_FRAME_SIZE];
};

static struct gd32w51x_wifi_data gd32w51x_wifi_data0;

K_THREAD_STACK_DEFINE(gd32w51x_wifi_ctl_stack, CONFIG_WIFI_GD32W51X_CTL_STACK_SIZE);

/* Control work queue */

static void gd32w51x_wifi_ctl_handler(struct k_work *work)
{
	struct gd32w51x_wifi_data *data = CONTAINER_OF(work, struct gd32w51x_wifi_data, ctl_work);

	data->ctl_ret = data->ctl_fn(data);
	k_sem_give(&data->ctl_done);
}

/* Run fn on the control work queue and wait for it; data->ctl_lock held */
static int gd32w51x_wifi_ctl_run(struct gd32w51x_wifi_data *data,
				 int (*fn)(struct gd32w51x_wifi_data *data))
{
	if (!data->ready) {
		return -EAGAIN;
	}

	data->ctl_fn = fn;
	k_sem_reset(&data->ctl_done);
	(void)k_work_submit_to_queue(&data->ctl_q, &data->ctl_work);
	(void)k_sem_take(&data->ctl_done, K_FOREVER);

	return data->ctl_ret;
}

/* Callbacks of the SDK half, from the tasks of the library */

void gd32w51x_wifi_input(uint8_t *const *frag, const uint16_t *frag_len, int nfrags, uint16_t len)
{
	struct gd32w51x_wifi_data *data = &gd32w51x_wifi_data0;
	struct net_pkt *pkt;

	if (data->iface == NULL || !net_if_is_up(data->iface)) {
		return;
	}

	pkt = net_pkt_rx_alloc_with_buffer(data->iface, len, NET_AF_UNSPEC, 0, K_NO_WAIT);
	if (pkt == NULL) {
		LOG_DBG("RX frame of %u bytes dropped: no buffer", len);
		return;
	}

	for (int i = 0; i < nfrags; i++) {
		if (net_pkt_write(pkt, frag[i], frag_len[i]) < 0) {
			goto drop;
		}
	}

	if (net_recv_data(data->iface, pkt) < 0) {
		goto drop;
	}

	return;

drop:
	net_pkt_unref(pkt);
}

void gd32w51x_wifi_scan_done(bool success)
{
	struct gd32w51x_wifi_data *data = &gd32w51x_wifi_data0;

	data->scan_ok = success;
	k_sem_give(&data->scan_sem);
}

void gd32w51x_wifi_connected(int result, const uint8_t *bssid, uint8_t channel, int rssi)
{
	struct gd32w51x_wifi_data *data = &gd32w51x_wifi_data0;
	bool reported = data->connecting;

	data->connecting = false;

	if (result != 0) {
		LOG_WRN("association failed (%d)", result);
		if (reported) {
			wifi_mgmt_raise_connect_result_event(data->iface, WIFI_STATUS_CONN_FAIL);
		}
		return;
	}

	memcpy(data->bssid, bssid, sizeof(data->bssid));
	data->channel = channel;
	data->connected = true;
	net_eth_carrier_on(data->iface);

	LOG_DBG("associated, channel %u, %d dBm", channel, rssi);

	if (IS_ENABLED(CONFIG_WIFI_GD32W51X_STA_AUTO_DHCPV4)) {
		net_dhcpv4_start(data->iface);
	}

	wifi_mgmt_raise_connect_result_event(data->iface, WIFI_STATUS_CONN_SUCCESS);
}

void gd32w51x_wifi_disconnected(void)
{
	struct gd32w51x_wifi_data *data = &gd32w51x_wifi_data0;

	if (!data->connected) {
		return;
	}

	data->connected = false;
	net_eth_carrier_off(data->iface);

	if (IS_ENABLED(CONFIG_WIFI_GD32W51X_STA_AUTO_DHCPV4)) {
		net_dhcpv4_stop(data->iface);
	}

	wifi_mgmt_raise_disconnect_result_event(data->iface, WIFI_REASON_DISCONN_UNSPECIFIED);
}

/* Interrupts */

static void gd32w51x_wifi_isr_rx(const void *arg)
{
	ARG_UNUSED(arg);

	gd32w51x_wifi_sdk_irq_rx();
}

static void gd32w51x_wifi_isr_tx(const void *arg)
{
	ARG_UNUSED(arg);

	gd32w51x_wifi_sdk_irq_tx();
}

static void gd32w51x_wifi_isr_common(const void *arg)
{
	ARG_UNUSED(arg);

	gd32w51x_wifi_sdk_irq_common();
}

/* The wake-up from the power save of the MAC is not used (power save off) */
static void gd32w51x_wifi_isr_wkup(const void *arg)
{
	ARG_UNUSED(arg);

	irq_disable(DT_INST_IRQ_BY_NAME(0, wkup, irq));
}

/* Bring-up */

static void gd32w51x_wifi_init_handler(struct k_work *work)
{
	struct gd32w51x_wifi_data *data = CONTAINER_OF(work, struct gd32w51x_wifi_data, init_work);
	int ret;

	ret = gd32w51x_wifi_sdk_init(data->mac);
	if (ret < 0) {
		LOG_ERR("Wi-Fi bring-up failed (%d)", ret);
		return;
	}

	(void)net_if_set_link_addr(data->iface, data->mac, sizeof(data->mac), NET_LINK_ETHERNET);

	/*
	 * The link address is valid now, so the interface may start (see
	 * gd32w51x_wifi_iface_init()). It stays operationally down until the
	 * association reports the carrier.
	 */
	net_if_flag_clear(data->iface, NET_IF_NO_AUTO_START);
	data->ready = true;

	if (net_if_up(data->iface) < 0) {
		LOG_ERR("cannot bring the interface up");
	}

	LOG_INF("MAC %02x:%02x:%02x:%02x:%02x:%02x", data->mac[0], data->mac[1], data->mac[2],
		data->mac[3], data->mac[4], data->mac[5]);
}

static void gd32w51x_wifi_iface_init(struct net_if *iface)
{
	struct gd32w51x_wifi_data *data = net_if_get_device(iface)->data;

	data->iface = iface;
	data->mode = WIFI_MODE_INFRA;

	ethernet_init(iface);
	net_eth_set_if_type_wifi(iface);

	/*
	 * The MAC address only exists once the library has opened the MAC:
	 * ethernet_enable() rejects an interface without a link address, so
	 * keep it from starting until gd32w51x_wifi_init_handler() runs.
	 */
	net_if_flag_set(iface, NET_IF_NO_AUTO_START);
	net_if_carrier_off(iface);

	(void)k_work_submit_to_queue(&data->ctl_q, &data->init_work);
}

static int gd32w51x_wifi_send(const struct device *dev, struct net_pkt *pkt)
{
	struct gd32w51x_wifi_data *data = dev->data;
	size_t len = net_pkt_get_len(pkt);
	int ret;

	if (len > sizeof(data->txbuf)) {
		return -EMSGSIZE;
	}

	if (!net_if_is_carrier_ok(data->iface)) {
		return -ENETDOWN;
	}

	(void)k_mutex_lock(&data->tx_lock, K_FOREVER);

	net_pkt_cursor_init(pkt);
	ret = net_pkt_read(pkt, data->txbuf, len);
	if (ret == 0) {
		/*
		 * The MAC copies the frame. Out of buffers, sleep a little: the
		 * transmit task of the library runs below the network TX thread
		 * and only frees them when it gets the CPU.
		 */
		for (int i = 0; i < GD32W51X_WIFI_TX_RETRIES; i++) {
			ret = gd32w51x_wifi_sdk_xmit(data->txbuf, len);
			if (ret != GD32W51X_WIFI_XMIT_NOMEM) {
				break;
			}

			k_usleep(GD32W51X_WIFI_TX_WAIT_US);
		}

		ret = ret == GD32W51X_WIFI_XMIT_OK      ? 0
		      : ret == GD32W51X_WIFI_XMIT_NOMEM ? -ENOMEM
							: -ENETDOWN;
	}

	(void)k_mutex_unlock(&data->tx_lock);

	return ret;
}

/* Wi-Fi management */

static enum wifi_security_type gd32w51x_wifi_security(uint8_t security)
{
	switch (security) {
	case GD32W51X_WIFI_SEC_OPEN:
		return WIFI_SECURITY_TYPE_NONE;
	case GD32W51X_WIFI_SEC_WEP:
		return WIFI_SECURITY_TYPE_WEP;
	case GD32W51X_WIFI_SEC_WPA:
		return WIFI_SECURITY_TYPE_WPA_PSK;
	case GD32W51X_WIFI_SEC_WPA2:
		return WIFI_SECURITY_TYPE_PSK;
	case GD32W51X_WIFI_SEC_WPA3_TRANSITION:
		return WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL;
	case GD32W51X_WIFI_SEC_WPA3:
		return WIFI_SECURITY_TYPE_SAE;
	default:
		return WIFI_SECURITY_TYPE_UNKNOWN;
	}
}

static void gd32w51x_wifi_scan_entry(void *arg, const struct gd32w51x_wifi_ap *ap)
{
	struct gd32w51x_wifi_data *data = arg;
	struct wifi_scan_result entry;

	memset(&entry, 0, sizeof(entry));
	entry.ssid_length = MIN(ap->ssid_len, WIFI_SSID_MAX_LEN);
	memcpy(entry.ssid, ap->ssid, entry.ssid_length);
	entry.band = WIFI_FREQ_BAND_2_4_GHZ;
	entry.channel = ap->channel;
	entry.security = gd32w51x_wifi_security(ap->security);
	entry.mfp = WIFI_MFP_UNKNOWN;
	entry.rssi = (int8_t)CLAMP(ap->rssi, INT8_MIN, INT8_MAX);
	memcpy(entry.mac, ap->bssid, sizeof(ap->bssid));
	entry.mac_length = sizeof(ap->bssid);

	data->scan_cb(data->iface, 0, &entry);
}

static int gd32w51x_wifi_do_scan(struct gd32w51x_wifi_data *data)
{
	int ret;

	k_sem_reset(&data->scan_sem);

	ret = gd32w51x_wifi_sdk_scan();
	if (ret < 0) {
		return ret;
	}

	if (k_sem_take(&data->scan_sem, GD32W51X_WIFI_SCAN_TIMEOUT) != 0) {
		return -ETIMEDOUT;
	}

	if (!data->scan_ok) {
		return -EIO;
	}

	ret = gd32w51x_wifi_sdk_scan_results(gd32w51x_wifi_scan_entry, data);
	return ret < 0 ? ret : 0;
}

static int gd32w51x_wifi_scan(const struct device *dev, struct net_if *iface,
			      struct wifi_scan_params *params, scan_result_cb_t cb)
{
	struct gd32w51x_wifi_data *data = dev->data;
	int ret;

	ARG_UNUSED(params);

	(void)k_mutex_lock(&data->ctl_lock, K_FOREVER);
	data->scan_cb = cb;
	ret = gd32w51x_wifi_ctl_run(data, gd32w51x_wifi_do_scan);
	(void)k_mutex_unlock(&data->ctl_lock);

	/* End of the results */
	cb(iface, ret, NULL);

	return 0;
}

/* Leave the access point mode before joining a network as a station */
static void gd32w51x_wifi_ap_down(struct gd32w51x_wifi_data *data)
{
	struct net_in_addr addr = {.s_addr = net_htonl(GD32W51X_WIFI_AP_ADDR)};

	net_eth_carrier_off(data->iface);

	if (IS_ENABLED(CONFIG_NET_DHCPV4_SERVER)) {
		(void)net_dhcpv4_server_stop(data->iface);
	}

	(void)net_if_ipv4_addr_rm(data->iface, &addr);
	data->mode = WIFI_MODE_INFRA;
}

static int gd32w51x_wifi_do_connect(struct gd32w51x_wifi_data *data)
{
	return gd32w51x_wifi_sdk_connect(data->ssid, data->passwd);
}

static int gd32w51x_wifi_connect(const struct device *dev, struct net_if *iface,
				 struct wifi_connect_req_params *params)
{
	struct gd32w51x_wifi_data *data = dev->data;
	const uint8_t *passwd = params->psk;
	size_t passwd_len = params->psk_length;
	int ret;

	ARG_UNUSED(iface);

	switch (params->security) {
	case WIFI_SECURITY_TYPE_NONE:
		passwd_len = 0;
		break;
	case WIFI_SECURITY_TYPE_PSK:
	case WIFI_SECURITY_TYPE_PSK_SHA256:
	case WIFI_SECURITY_TYPE_WPA_PSK:
	case WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL:
		break;
	case WIFI_SECURITY_TYPE_SAE_HNP:
	case WIFI_SECURITY_TYPE_SAE_H2E:
	case WIFI_SECURITY_TYPE_SAE_AUTO:
		if (!IS_ENABLED(CONFIG_WIFI_GD32W51X_WPA3)) {
			return -ENOTSUP;
		}

		if (params->sae_password != NULL && params->sae_password_length > 0) {
			passwd = params->sae_password;
			passwd_len = params->sae_password_length;
		}
		break;
	default:
		return -ENOTSUP;
	}

	if (params->ssid_length == 0 || params->ssid_length > GD32W51X_WIFI_SSID_MAX_LEN ||
	    passwd_len > GD32W51X_WIFI_PASSWD_MAX_LEN) {
		return -EINVAL;
	}

	(void)k_mutex_lock(&data->ctl_lock, K_FOREVER);

	if (data->mode == WIFI_MODE_AP) {
		gd32w51x_wifi_ap_down(data);
	}

	/* A new association replaces the current one */
	if (data->connected) {
		data->connected = false;
		net_eth_carrier_off(data->iface);
	}

	memset(data->ssid, 0, sizeof(data->ssid));
	memcpy(data->ssid, params->ssid, params->ssid_length);
	memset(data->passwd, 0, sizeof(data->passwd));
	if (passwd_len > 0) {
		memcpy(data->passwd, passwd, passwd_len);
	}

	data->security = params->security;
	data->channel = 0;
	data->connecting = true;

	ret = gd32w51x_wifi_ctl_run(data, gd32w51x_wifi_do_connect);
	if (ret < 0) {
		data->connecting = false;
	}

	memset(data->passwd, 0, sizeof(data->passwd));
	(void)k_mutex_unlock(&data->ctl_lock);

	return ret;
}

static int gd32w51x_wifi_do_disconnect(struct gd32w51x_wifi_data *data)
{
	ARG_UNUSED(data);

	return gd32w51x_wifi_sdk_disconnect();
}

static int gd32w51x_wifi_disconnect(const struct device *dev, struct net_if *iface)
{
	struct gd32w51x_wifi_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->ctl_lock, K_FOREVER);

	if (!data->connected && !data->connecting) {
		(void)k_mutex_unlock(&data->ctl_lock);
		return -EALREADY;
	}

	ret = gd32w51x_wifi_ctl_run(data, gd32w51x_wifi_do_disconnect);

	data->connecting = false;
	data->connected = false;
	net_eth_carrier_off(iface);

	if (IS_ENABLED(CONFIG_WIFI_GD32W51X_STA_AUTO_DHCPV4)) {
		net_dhcpv4_stop(iface);
	}

	(void)k_mutex_unlock(&data->ctl_lock);

	wifi_mgmt_raise_disconnect_result_event(iface, ret == 0 ? WIFI_REASON_DISCONN_SUCCESS
								: WIFI_REASON_DISCONN_UNSPECIFIED);

	return ret;
}

static int gd32w51x_wifi_do_ap_start(struct gd32w51x_wifi_data *data)
{
	return gd32w51x_wifi_sdk_ap_start(data->ssid, data->passwd, data->channel);
}

static int gd32w51x_wifi_do_ap_stop(struct gd32w51x_wifi_data *data)
{
	ARG_UNUSED(data);

	return gd32w51x_wifi_sdk_ap_stop();
}

static int gd32w51x_wifi_ap_enable(const struct device *dev, struct net_if *iface,
				   struct wifi_connect_req_params *params)
{
	struct gd32w51x_wifi_data *data = dev->data;
	struct net_in_addr addr = {.s_addr = net_htonl(GD32W51X_WIFI_AP_ADDR)};
	struct net_in_addr netmask = {.s_addr = net_htonl(GD32W51X_WIFI_AP_NETMASK)};
	struct net_in_addr base = {.s_addr = net_htonl(GD32W51X_WIFI_AP_POOL_BASE)};
	size_t passwd_len = params->psk_length;
	int ret;

	/* WPA2-PSK with a password, open otherwise: what the MAC supports */
	switch (params->security) {
	case WIFI_SECURITY_TYPE_NONE:
		passwd_len = 0;
		break;
	case WIFI_SECURITY_TYPE_PSK:
		break;
	default:
		return -ENOTSUP;
	}

	if (params->ssid_length == 0 || params->ssid_length > GD32W51X_WIFI_SSID_MAX_LEN ||
	    passwd_len > GD32W51X_WIFI_PASSWD_MAX_LEN) {
		return -EINVAL;
	}

	if (params->channel != WIFI_CHANNEL_ANY && (params->channel < 1 || params->channel > 14)) {
		return -EINVAL;
	}

	(void)k_mutex_lock(&data->ctl_lock, K_FOREVER);

	if (data->connected || data->connecting) {
		data->connected = false;
		data->connecting = false;
		net_eth_carrier_off(iface);

		if (IS_ENABLED(CONFIG_WIFI_GD32W51X_STA_AUTO_DHCPV4)) {
			net_dhcpv4_stop(iface);
		}
	}

	memset(data->ssid, 0, sizeof(data->ssid));
	memcpy(data->ssid, params->ssid, params->ssid_length);
	memset(data->passwd, 0, sizeof(data->passwd));
	if (passwd_len > 0) {
		memcpy(data->passwd, params->psk, passwd_len);
	}

	data->security = passwd_len > 0 ? WIFI_SECURITY_TYPE_PSK : WIFI_SECURITY_TYPE_NONE;
	data->channel =
		params->channel == WIFI_CHANNEL_ANY ? GD32W51X_WIFI_AP_CHANNEL : params->channel;

	ret = gd32w51x_wifi_ctl_run(data, gd32w51x_wifi_do_ap_start);
	memset(data->passwd, 0, sizeof(data->passwd));

	if (ret == 0) {
		data->mode = WIFI_MODE_AP;
		(void)net_if_ipv4_addr_add(iface, &addr, NET_ADDR_MANUAL, 0);
		(void)net_if_ipv4_set_netmask_by_addr(iface, &addr, &netmask);
		net_eth_carrier_on(iface);

		if (IS_ENABLED(CONFIG_NET_DHCPV4_SERVER)) {
			ret = net_dhcpv4_server_start(iface, &base);
			if (ret < 0) {
				LOG_ERR("DHCPv4 server not started (%d)", ret);
			}
		}
	}

	(void)k_mutex_unlock(&data->ctl_lock);

	wifi_mgmt_raise_ap_enable_result_event(iface, ret == 0 ? WIFI_STATUS_AP_SUCCESS
							       : WIFI_STATUS_AP_FAIL);

	return ret;
}

static int gd32w51x_wifi_ap_disable(const struct device *dev, struct net_if *iface)
{
	struct gd32w51x_wifi_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->ctl_lock, K_FOREVER);

	if (data->mode != WIFI_MODE_AP) {
		(void)k_mutex_unlock(&data->ctl_lock);
		return -EALREADY;
	}

	gd32w51x_wifi_ap_down(data);
	ret = gd32w51x_wifi_ctl_run(data, gd32w51x_wifi_do_ap_stop);

	(void)k_mutex_unlock(&data->ctl_lock);

	wifi_mgmt_raise_ap_disable_result_event(iface, ret == 0 ? WIFI_STATUS_AP_SUCCESS
								: WIFI_STATUS_AP_FAIL);

	return ret;
}

static int gd32w51x_wifi_iface_status(const struct device *dev, struct net_if *iface,
				      struct wifi_iface_status *status)
{
	struct gd32w51x_wifi_data *data = dev->data;
	bool up = data->mode == WIFI_MODE_AP || data->connected;

	ARG_UNUSED(iface);

	memset(status, 0, sizeof(*status));

	status->state = up                 ? WIFI_STATE_COMPLETED
			: data->connecting ? WIFI_STATE_ASSOCIATING
					   : WIFI_STATE_DISCONNECTED;
	status->iface_mode = data->mode;
	status->link_mode = WIFI_4;
	status->band = WIFI_FREQ_BAND_2_4_GHZ;
	status->mfp = WIFI_MFP_DISABLE;

	if (up || data->connecting) {
		status->ssid_len = strlen(data->ssid);
		memcpy(status->ssid, data->ssid, status->ssid_len);
		status->channel = data->channel;
		status->security = data->security;
	}

	if (data->mode == WIFI_MODE_AP) {
		/* In access point mode this interface is the BSS */
		memcpy(status->bssid, data->mac, sizeof(status->bssid));
	} else if (data->connected) {
		memcpy(status->bssid, data->bssid, sizeof(status->bssid));
		status->rssi = gd32w51x_wifi_sdk_rssi();
	}

	return 0;
}

static int gd32w51x_wifi_dev_init(const struct device *dev)
{
	struct gd32w51x_wifi_data *data = dev->data;

	k_mutex_init(&data->ctl_lock);
	k_mutex_init(&data->tx_lock);
	k_sem_init(&data->ctl_done, 0, 1);
	k_sem_init(&data->scan_sem, 0, 1);
	k_work_init(&data->ctl_work, gd32w51x_wifi_ctl_handler);
	k_work_init(&data->init_work, gd32w51x_wifi_init_handler);

	k_work_queue_start(&data->ctl_q, gd32w51x_wifi_ctl_stack,
			   K_THREAD_STACK_SIZEOF(gd32w51x_wifi_ctl_stack),
			   CONFIG_WIFI_GD32W51X_CTL_PRIORITY,
			   &(struct k_work_queue_config){.name = "gd32w51x_wifi_ctl"});

	/*
	 * The library enables and disables its interrupts in the NVIC itself:
	 * only install the handlers here.
	 */
	IRQ_CONNECT(DT_INST_IRQ_BY_NAME(0, rx, irq), DT_INST_IRQ_BY_NAME(0, rx, priority),
		    gd32w51x_wifi_isr_rx, NULL, 0);
	IRQ_CONNECT(DT_INST_IRQ_BY_NAME(0, tx, irq), DT_INST_IRQ_BY_NAME(0, tx, priority),
		    gd32w51x_wifi_isr_tx, NULL, 0);
	IRQ_CONNECT(DT_INST_IRQ_BY_NAME(0, common, irq), DT_INST_IRQ_BY_NAME(0, common, priority),
		    gd32w51x_wifi_isr_common, NULL, 0);
	IRQ_CONNECT(DT_INST_IRQ_BY_NAME(0, wkup, irq), DT_INST_IRQ_BY_NAME(0, wkup, priority),
		    gd32w51x_wifi_isr_wkup, NULL, 0);

	return 0;
}

static const struct wifi_mgmt_ops gd32w51x_wifi_mgmt_ops = {
	.scan = gd32w51x_wifi_scan,
	.connect = gd32w51x_wifi_connect,
	.disconnect = gd32w51x_wifi_disconnect,
	.ap_enable = gd32w51x_wifi_ap_enable,
	.ap_disable = gd32w51x_wifi_ap_disable,
	.iface_status = gd32w51x_wifi_iface_status,
};

static const struct net_wifi_mgmt_offload gd32w51x_wifi_api = {
	.wifi_iface.iface_api.init = gd32w51x_wifi_iface_init,
	.wifi_iface.send = gd32w51x_wifi_send,
	.wifi_mgmt_api = &gd32w51x_wifi_mgmt_ops,
};

NET_DEVICE_DT_INST_DEFINE(0, gd32w51x_wifi_dev_init, NULL, &gd32w51x_wifi_data0, NULL,
			  CONFIG_WIFI_INIT_PRIORITY, &gd32w51x_wifi_api, ETHERNET_L2,
			  NET_L2_GET_CTX_TYPE(ETHERNET_L2), NET_ETH_MTU);

CONNECTIVITY_WIFI_MGMT_BIND(Z_DEVICE_DT_DEV_ID(DT_DRV_INST(0)));

/*
 * Copyright (c) 2026 Jorge Guzman
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Interface between the two halves of the GD32W51x Wi-Fi driver:
 *
 *  - gd32w51x_wifi_sdk.c is built with the headers of the GigaDevice SDK
 *    only: it drives the prebuilt libgd32w51x_wifi.a (wifi_ops_entry) and
 *    receives its callbacks;
 *  - gd32w51x_wifi.c is built with the Zephyr headers only: it is the
 *    network interface and the Wi-Fi management offload.
 *
 * The SDK is built with int-sized enumerations and its headers define
 * generic names (BIT, REG32, register names) that collide with the Zephyr
 * ones, hence the split. Only plain C types cross this interface; the
 * structures of the library stay in gd32w51x_wifi_sdk.c.
 */

#ifndef ZEPHYR_DRIVERS_WIFI_GD32W51X_GD32W51X_WIFI_SDK_H_
#define ZEPHYR_DRIVERS_WIFI_GD32W51X_GD32W51X_WIFI_SDK_H_

#include <stdbool.h>
#include <stdint.h>

#define GD32W51X_WIFI_MAC_LEN        6
#define GD32W51X_WIFI_SSID_MAX_LEN   32
#define GD32W51X_WIFI_PASSWD_MAX_LEN 63

/* gd32w51x_wifi_sdk_xmit() results */
#define GD32W51X_WIFI_XMIT_OK     0
#define GD32W51X_WIFI_XMIT_NOMEM  1 /* Out of TX buffers, try again later */
#define GD32W51X_WIFI_XMIT_NOLINK 2 /* Not associated */

/* Security of a scanned network */
#define GD32W51X_WIFI_SEC_OPEN            0
#define GD32W51X_WIFI_SEC_WEP             1
#define GD32W51X_WIFI_SEC_WPA             2
#define GD32W51X_WIFI_SEC_WPA2            3
#define GD32W51X_WIFI_SEC_WPA3_TRANSITION 4 /* WPA2/WPA3 mixed */
#define GD32W51X_WIFI_SEC_WPA3            5 /* SAE only */
#define GD32W51X_WIFI_SEC_OTHER           6 /* WAPI, 802.1X: not supported */

/* One scan result */
struct gd32w51x_wifi_ap {
	uint8_t bssid[GD32W51X_WIFI_MAC_LEN];
	uint8_t ssid_len;
	char ssid[GD32W51X_WIFI_SSID_MAX_LEN + 1];
	int16_t rssi; /* dBm */
	uint8_t channel;
	uint8_t security; /* GD32W51X_WIFI_SEC_* */
};

typedef void (*gd32w51x_wifi_ap_cb_t)(void *arg, const struct gd32w51x_wifi_ap *ap);

/* gd32w51x_wifi_sdk.c */

/** Power the Wi-Fi up, open the MAC and return its address */
int gd32w51x_wifi_sdk_init(uint8_t *mac);

/** Interrupt handlers of WIFI_INT0 (receive), WIFI_INT1 (transmit), WIFI_INT2 */
void gd32w51x_wifi_sdk_irq_rx(void);
void gd32w51x_wifi_sdk_irq_tx(void);
void gd32w51x_wifi_sdk_irq_common(void);

/** Start a scan; its end is reported through gd32w51x_wifi_scan_done() */
int gd32w51x_wifi_sdk_scan(void);

/** Call cb for each network found by the last scan; returns their number */
int gd32w51x_wifi_sdk_scan_results(gd32w51x_wifi_ap_cb_t cb, void *arg);

/**
 * Join a network (passwd NULL or empty: open network). The result is
 * reported through gd32w51x_wifi_connected().
 */
int gd32w51x_wifi_sdk_connect(const char *ssid, const char *passwd);
int gd32w51x_wifi_sdk_disconnect(void);

/**
 * Switch the MAC to an access point on the given channel (passwd NULL or
 * empty: open network, WPA2-PSK otherwise), and back to station. Both close
 * and reopen the MAC, which deletes and recreates the tasks of the library.
 */
int gd32w51x_wifi_sdk_ap_start(const char *ssid, const char *passwd, uint8_t channel);
int gd32w51x_wifi_sdk_ap_stop(void);

/** Transmit one Ethernet frame; returns a GD32W51X_WIFI_XMIT_* value */
int gd32w51x_wifi_sdk_xmit(const uint8_t *frame, uint16_t len);

/** Signal strength of the network joined as a station, in dBm */
int gd32w51x_wifi_sdk_rssi(void);

/* gd32w51x_wifi.c */

/** A received Ethernet frame, as fragments only valid during the call */
void gd32w51x_wifi_input(uint8_t *const *frag, const uint16_t *frag_len, int nfrags, uint16_t len);

void gd32w51x_wifi_scan_done(bool success);
/** Result of an association (0: associated) and the network joined */
void gd32w51x_wifi_connected(int result, const uint8_t *bssid, uint8_t channel, int rssi);
void gd32w51x_wifi_disconnected(void);

#endif /* ZEPHYR_DRIVERS_WIFI_GD32W51X_GD32W51X_WIFI_SDK_H_ */

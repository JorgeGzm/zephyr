.. zephyr:board:: gd32w515p_eval

Overview
********

The GD32W515P-EVAL is a GigaDevice evaluation board for the GD32W515PIQ6, an Arm Cortex-M33
microcontroller with TrustZone, FPU and DSP at 180 MHz, 2 MB of SIP flash, 448 KB of SRAM and
an integrated 2.4 GHz IEEE 802.11b/g/n radio. The MCU sits on a module plugged into the base
board, which carries the debug probe, the USB-serial bridge and the peripherals.

Hardware
********

- GD32W515PIQ6 (QFN56), Cortex-M33 at 180 MHz from a 40 MHz HXTAL through the PLL
- 2 MB of internal (SIP) flash at ``0x08000000``, 448 KB of SRAM at ``0x20000000``
- On-board GD-Link probe (CMSIS-DAP, SWD), without a virtual COM port
- CH340E USB-serial bridge on the CN5 mini-USB connector
- Three user LEDs, a Tamper/Wakeup key, two capacitive touch keys (TSI) and a potentiometer
- AT24C02C 256-byte I2C EEPROM
- LCD connector (SPI), microSD card slot (SDIO), USB full-speed connector, I2S audio and
  infrared transmitter and receiver

For more information about the GD32W515 SoC, see the GD32W515xx datasheet and the GD32W51x
user manual on the GigaDevice website.

Supported Features
==================

.. zephyr:board-supported-hw::

The RTC runs from the internal 32 kHz RC oscillator (``clock-source = "irc32k"`` in the SoC
devicetree), as in the vendor examples.

The ADC converts on 12 bits only, the GD32W51x has no resolution selection. Channel 9 is the
temperature sensor, channel 10 the internal reference voltage and channel 11 VBAT / 4: the
driver switches them on when they are set up. Give them a long acquisition time
(``ADC_ACQ_TIME(ADC_ACQ_TIME_TICKS, 480)``); the factory calibration of the reference
(``VREFINT_CAL``, ADC counts at 3.3 V) is in the upper half-word at ``0x40022908``.

Connections and IOs
===================

The pins follow the GD32W515P-EVAL V1.1 schematic.

============== ==================================== ==========================
Function       Pins                                 Notes
============== ==================================== ==========================
Console        PB10 (TX), PB11 (RX)                 USART2, AF7, CN5
LEDs           PB6, PA15, PA6                       LED1..LED3, active high;
                                                    LED3 also on TIMER0_CH1
K2 key         PA2                                  Tamper/Wakeup, active low
I2C1           PB15 (SCL), PA8 (SDA)                AT24C02C EEPROM at 0x50
ADC            PA0                                  VR1 potentiometer, IN0
Touch keys     PB1 (TK1), PB2 (TK2), PB0            TSI group 1, PB0 to the
                                                    sampling capacitor
microSD        PA11 (CLK), PA9 (CMD), PA10 (D0),    SPI0 in SPI mode, D3 is
               PB4 (D3)                             the chip select
SWD            PA13 (SWDIO), PA14 (SWCLK)
============== ==================================== ==========================

K1 is the reset key. K2 is the ``sw0`` key (``INPUT_KEY_0``) and the touch keys TK1 and TK2
are the children of the ``tsi`` node (``INPUT_KEY_1`` and ``INPUT_KEY_2``), see
:zephyr:code-sample:`input-dump`. The AT24C02C EEPROM is the ``eeprom-0`` alias.

The microSD slot is wired for SDIO; Zephyr drives it in SPI mode through SPI0
(``zephyr,sdhc-spi-slot`` with a ``zephyr,sdmmc-disk`` named ``SD``) at 22.5 MHz. The card
detect switch does not reach the MCU.

Jumpers:

- JP21 in position 2-3 connects PB11 to the console (USART2 RX); in position 1-2 it goes to
  the USB ID pin.
- JP13 to JP15 route PB12 to PB14 either to the USB connector (1-2) or to the LCD connector
  (2-3).

LCD
===

The 2.2" ILI9341 240x320 LCD module plugs into JP20: SPI1 (PB13 SCK, PB14 MISO, PB9 MOSI, PB12
chip select), D/C on PC7, RESET on PC6, backlight tied to 3.3 V. PB12 to PB14 also go to the USB
connector, so the ``mipi_dbi`` and ``ili9341`` nodes are disabled in the board devicetree. Move
JP13 to JP15 to position 2-3 and enable them in an overlay:

.. code-block:: devicetree

   / {
           chosen {
                   zephyr,display = &ili9341;
           };
   };

   &spi1 {
           status = "okay";
   };

   &mipi_dbi {
           status = "okay";
   };

   &ili9341 {
           status = "okay";
   };

USB
===

The USB connector (JP13 to JP15 in position 1-2) is the USBFS, a DWC2 compatible full-speed
device controller (``zephyr_udc0``, driven by ``udc_dwc2``). Its 48 MHz clock comes from the PLL,
which needs the CPU at 168 MHz instead of 180 MHz, so the controller is disabled in the board
devicetree. Enable it together with the 168 MHz clock in an overlay:

.. code-block:: devicetree

   &cpu0 {
           clock-frequency = <DT_FREQ_M(168)>;
   };

   &usbfs {
           status = "okay";
   };

The board does not wire VBUS to the controller: VBUS sensing is off.

Flash layout
============

The board devicetree partitions the 2 MB of flash (4 KB pages) for MCUboot, with
``zephyr,code-partition`` pointing at ``slot0_partition``:

======================== ========= ================================================
Range                    Size      Partition
======================== ========= ================================================
0x08000000 - 0x08020000  128 KiB   ``boot_partition`` (mcuboot)
0x08020000 - 0x08100000  896 KiB   ``slot0_partition`` (image-0)
0x08100000 - 0x081e0000  896 KiB   ``slot1_partition`` (image-1)
0x081e0000 - 0x081f0000  64 KiB    ``scratch_partition`` (image-scratch)
0x081f0000 - 0x08200000  64 KiB    ``storage_partition``
======================== ========= ================================================

Without MCUboot the application ignores the partitions and is linked at the start of the
flash, and can grow up to the storage partition. With ``west build --sysbuild`` and
``SB_CONFIG_BOOTLOADER_MCUBOOT=y`` the application is linked into ``slot0_partition`` and
MCUboot into ``boot_partition``. Each slot has 224 pages; MCUboot sizes its sector tables from
the partitions (``CONFIG_BOOT_MAX_IMG_SECTORS_AUTO``). Swap with scratch
(``SB_CONFIG_MCUBOOT_MODE_SWAP_SCRATCH=y``) uses ``scratch_partition``.

Wi-Fi
=====

The ``wifi`` node (``gd,gd32w51x-wifi``) is the integrated 802.11b/g/n radio, driven by the
prebuilt MAC library of the GigaDevice GD32W51x Wi-Fi SDK, which also runs the WPA supplicant.
The SDK is fetched at configure time into the user cache directory, pinned to a validated
commit; ``CONFIG_WIFI_GD32W51X_SDK_PATH`` points the build at a local copy instead. The library
uses the hard-float ABI (the board enables ``CONFIG_FPU``) and the 40 MHz crystal of the board.

The station mode supports open, WPA2-PSK and WPA3-SAE networks
(``CONFIG_WIFI_GD32W51X_WPA3``, which cannot be used with the mbedTLS module), and starts the
DHCPv4 client on association. The access point mode supports open and WPA2-PSK networks on
channels 1 to 14; the interface takes ``192.168.4.1/24`` and, with
``CONFIG_NET_DHCPV4_SERVER``, hands out addresses from ``192.168.4.2``. Switching between the
modes closes and reopens the MAC. Power saving is not supported.

.. zephyr-app-commands::
   :zephyr-app: samples/net/wifi/shell
   :board: gd32w515p_eval
   :goals: build flash
   :flash-args: --openocd /path/to/gigadevice/openocd/bin/openocd --openocd-search /path/to/gigadevice/openocd/scripts

.. code-block:: console

   uart:~$ wifi scan
   uart:~$ wifi connect -s <ssid> -p <passphrase> -k 1
   uart:~$ net ping 8.8.8.8
   uart:~$ wifi ap enable -s ZephyrAP -c 6 -k 1 -p <passphrase>

TrustZone
=========

The board ships with TrustZone disabled (``TZEN`` option bit clear): the core runs in
Non-secure state and the security attribution registers are inactive. Zephyr reads the option
bit at run time (``gd32w51x_tzen_enabled()``) and then erases and programs the flash through
the Non-secure registers of the flash controller, and leaves the GPIO and DMA security
settings alone.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

The on-board GD-Link is a CMSIS-DAP probe. Flashing it needs the GigaDevice fork of OpenOCD,
which has the ``gd32w51x`` flash driver; the mainline OpenOCD does not support the part.

An external SEGGER J-Link can be connected to the SWD pins instead (``GD32W515PI`` device).

Serial console
==============

The console is USART2 at 115200 8N1, on the CN5 mini-USB connector (``/dev/ttyUSB0`` on
Linux).

Flashing
========

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: gd32w515p_eval
   :goals: build flash
   :flash-args: --openocd /path/to/gigadevice/openocd/bin/openocd --openocd-search /path/to/gigadevice/openocd/scripts

Open a serial terminal on CN5 and reset the board; you should see:

.. code-block:: console

   *** Booting Zephyr OS build v4.4.0 ***
   Hello World! gd32w515p_eval/gd32w515

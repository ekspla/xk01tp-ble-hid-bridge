/*
 * settings 領域消去アプリ (m1-erase)
 *
 * 目的: nRF52840 CX-40 ドングルの settings (NVS/BT settings) 用フラッシュを
 * 直接アドレス指定で消去し、空セクタ無しに起因する bt_enable の EDEADLK
 * deadlock を解消する。SWD 無し・DFU 焼きのドングル向けで nrfjprog --recover 代替。
 *
 * 安全領域は 0xdc000-0xe0000 (size 0x4000) のみ。
 * CX-40 の Open Bootloader 領域 (0xf4000〜末尾) には絶対に触れない。
 */

/*
 * Copyright (c) 2026 hirosato.sou
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/usb/usb_device.h>
#include <zephyr/sys/printk.h>

#define ERASE_OFFSET 0x000dc000
#define ERASE_SIZE   0x00004000

int main(void)
{
	(void)usb_enable(NULL);
	k_sleep(K_SECONDS(2)); /* console 確立の猶予 */

	const struct device *fdev = DEVICE_DT_GET(DT_CHOSEN(zephyr_flash_controller));
	int rc = -ENODEV;

	if (device_is_ready(fdev)) {
		rc = flash_erase(fdev, ERASE_OFFSET, ERASE_SIZE);
		printk("flash_erase(0xdc000,0x4000) rc=%d\n", rc);
	} else {
		printk("flash controller not ready\n");
	}

	const struct device *g0 = DEVICE_DT_GET(DT_NODELABEL(gpio0));

	if (rc == 0 && device_is_ready(g0)) {
		(void)gpio_pin_configure(g0, 6, GPIO_OUTPUT_HIGH);
		(void)gpio_pin_set_raw(g0, 6, 0); /* active-low LED 点灯 = 消去成功 */
	}

	while (1) {
		printk("erase rc=%d\n", rc);
		k_sleep(K_SECONDS(2));
	}

	return 0;
}

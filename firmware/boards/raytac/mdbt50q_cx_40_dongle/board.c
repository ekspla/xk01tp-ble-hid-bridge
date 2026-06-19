/*
 * Copyright (c) 2018 Nordic Semiconductor ASA.
 * Copyright (c) 2025 Raytac Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * NCS 2.9.3 backport note:
 * Upstream Zephyr uses board_early_init_hook() for this board. No board in the
 * NCS 2.9.3 (Zephyr 3.7-era) tree exercises that hook, so this port uses the
 * SYS_INIT(PRE_KERNEL_1) pattern that the in-tree nrf52840dongle relies on. The
 * REGOUT0=3.0V logic and the required reset are preserved verbatim.
 */

#include <zephyr/init.h>
#include <hal/nrf_power.h>

static int board_raytac_mdbt50q_cx_40_dongle_init(void)
{
	/* if the raytac_mdbt50q_cx_40_dongle is powered from USB
	 * (high voltage mode), GPIO output voltage is set to 1.8 volts by
	 * default and that is not enough to turn the LEDs on.
	 * Increase GPIO voltage to 3.0 volts.
	 */
	if ((nrf_power_mainregstatus_get(NRF_POWER) ==
	     NRF_POWER_MAINREGSTATUS_HIGH) &&
	    ((NRF_UICR->REGOUT0 & UICR_REGOUT0_VOUT_Msk) ==
	     (UICR_REGOUT0_VOUT_DEFAULT << UICR_REGOUT0_VOUT_Pos))) {

		NRF_NVMC->CONFIG = NVMC_CONFIG_WEN_Wen << NVMC_CONFIG_WEN_Pos;
		while (NRF_NVMC->READY == NVMC_READY_READY_Busy) {
			__NOP();
		}

		NRF_UICR->REGOUT0 =
		    (NRF_UICR->REGOUT0 & ~((uint32_t)UICR_REGOUT0_VOUT_Msk)) |
		    (UICR_REGOUT0_VOUT_3V0 << UICR_REGOUT0_VOUT_Pos);

		NRF_NVMC->CONFIG = NVMC_CONFIG_WEN_Ren << NVMC_CONFIG_WEN_Pos;
		while (NRF_NVMC->READY == NVMC_READY_READY_Busy) {
			__NOP();
		}

		/* a reset is required for changes to take effect */
		NVIC_SystemReset();
	}

	return 0;
}

SYS_INIT(board_raytac_mdbt50q_cx_40_dongle_init, PRE_KERNEL_1,
	 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

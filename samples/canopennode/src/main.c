/*
 * CANopenNode v4.x — minimal Zephyr sample.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/can.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/reboot.h>
#include <CANopen.h>
#include <canopennode.h>
#include "OD.h"
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/sys/crc.h>

#define LOG_LEVEL LOG_LEVEL_INF
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(app);

#define CAN_DEV   DEVICE_DT_GET(DT_CHOSEN(zephyr_canbus))
#define BITRATE   ((DT_PROP_OR(DT_CHOSEN(zephyr_canbus), bitrate, \
                    DT_PROP_OR(DT_CHOSEN(zephyr_canbus), bus_speed, \
                    CONFIG_CAN_DEFAULT_BITRATE))) / 1000)

#define NMT_CONTROL (CO_NMT_STARTUP_TO_OPERATIONAL       \
                     | CO_NMT_ERR_ON_ERR_REG              \
                     | CO_ERR_REG_GENERIC_ERR             \
                     | CO_ERR_REG_COMMUNICATION)
#define FIRST_HB_TIME        500
#define SDO_SRV_TIMEOUT_TIME 1000
#define SDO_CLI_TIMEOUT_TIME 500
#define SDO_CLI_BLOCK        false

CO_t *CO = NULL;

#ifdef CONFIG_CANOPENNODE_STORAGE
static CO_storage_t storage;
static CO_storage_entry_t storage_entries[] = {
	{
		.addr = &OD_PERSIST_COMM,
		.len = sizeof(OD_PERSIST_COMM),
		.subIndexOD = 2,
		.attr = CO_storage_cmd | CO_storage_restore,
		.key = "comm",
	},
};
#endif

#ifdef CONFIG_CANOPENNODE_LEDS
static struct gpio_dt_spec led_g = GPIO_DT_SPEC_GET_OR(DT_ALIAS(led1), gpios, {0});
static struct gpio_dt_spec led_r = GPIO_DT_SPEC_GET_OR(DT_ALIAS(led0), gpios, {0});

static void led_set(bool on, void *arg)
{
	struct gpio_dt_spec *l = arg;
	if (l && l->port) gpio_pin_set_dt(l, on);
}

static void led_init(CO_NMT_t *nmt)
{
	if (led_g.port && gpio_is_ready_dt(&led_g))
		gpio_pin_configure_dt(&led_g, GPIO_OUTPUT_INACTIVE);
	if (led_r.port && gpio_is_ready_dt(&led_r))
		gpio_pin_configure_dt(&led_r, GPIO_OUTPUT_INACTIVE);
	/* LEDs are driven by an internal k_timer in canopen_leds.c */
	canopen_leds_init(nmt, led_set, &led_g, led_set, &led_r);
}
#else
#define led_init(nmt)   do { (void)(nmt); } while (0)
#endif

static void identity_init(void)
{
	uint8_t uid[16];
	ssize_t len = hwinfo_get_device_id(uid, sizeof(uid));

	// These are optional, set as you wish, you can also set these in EDSEditor
	// OD_PERSIST_COMM.x1018_identity.vendor_ID = 0;      /* your CiA vendor ID */
	// OD_PERSIST_COMM.x1018_identity.productCode = 1;    /* your values */
	// OD_PERSIST_COMM.x1018_identity.revisionNumber = 1;
	if (len > 0) {
		OD_PERSIST_COMM.x1018_identity.serialNumber = crc32_ieee(uid, len);
	} else {
		LOG_WRN("no device ID, LSS serial number not unique");
	}
}

int main(void)
{
	CO_ReturnError_t err;
	CO_NMT_reset_cmd_t reset = CO_RESET_NOT;
	uint32_t heapMemoryUsed = 0;
	uint32_t errInfo;
	uint32_t storage_err = 0;
	const struct device *can_dev = CAN_DEV;
	void *CANptr;
	uint32_t timePrevious;
	uint8_t node_id = CONFIG_CANOPEN_NODE_ID;
	uint16_t bitrate = BITRATE;

	if (!device_is_ready(can_dev)) {
		LOG_ERR("CAN not ready");
		return 0;
	}
	CANptr = (void *)can_dev;

	CO = CO_new(NULL, &heapMemoryUsed);
	if (!CO) {
		LOG_ERR("CO_new failed");
		return 0;
	}
	LOG_INF("Allocated %u bytes", heapMemoryUsed);

#ifdef CONFIG_CANOPENNODE_STORAGE
	/* 0x1018 is part of the stored data: keep the identity of this firmware */
	__typeof__(OD_PERSIST_COMM.x1018_identity) identity =
		OD_PERSIST_COMM.x1018_identity;

	/* Load stored OD data before CO_CANopenInit() uses it */
	if (canopen_storage_init(&storage, CO->CANmodule,
				 OD_ENTRY_H1010_storeParameters,
				 OD_ENTRY_H1011_restoreDefaultParameters,
				 storage_entries, ARRAY_SIZE(storage_entries),
				 &storage_err) != 0) {
		LOG_ERR("storage init failed, using defaults");
	}
	OD_PERSIST_COMM.x1018_identity = identity;
#endif
	identity_init();

#ifdef CONFIG_CANOPENNODE_LSS
	if (canopen_lss_init(can_dev, CONFIG_CANOPEN_NODE_ID, BITRATE) != 0) {
		LOG_ERR("LSS init failed, using defaults");
	}
#endif

	/* NMT "reset communication" re-initializes in-place (no MCU reset) */
	while (reset != CO_RESET_APP) {
		LOG_INF("Reset communication...");

		CO_CANsetConfigurationMode(CANptr);
		CO_CANmodule_disable(CO->CANmodule);

#ifdef CONFIG_CANOPENNODE_LSS
		node_id = canopen_lss_get_node_id();
		bitrate = canopen_lss_get_bitrate();
#endif

		err = CO_CANinit(CO, CANptr, bitrate);
		if (err) { LOG_ERR("CO_CANinit: %d", err); break; }

#ifdef CONFIG_CANOPENNODE_LSS
		CO_LSS_address_t lss_address = {
			.identity = {
				.vendorID = OD_PERSIST_COMM.x1018_identity.vendor_ID,
				.productCode = OD_PERSIST_COMM.x1018_identity.productCode,
				.revisionNumber = OD_PERSIST_COMM.x1018_identity.revisionNumber,
				.serialNumber = OD_PERSIST_COMM.x1018_identity.serialNumber,
			},
		};

		err = canopen_lss_attach(CO, &lss_address);
		if (err) { LOG_ERR("canopen_lss_attach: %d", err); break; }
#endif

		if (node_id > 127U) {
			LOG_INF("Node ID unconfigured, waiting for LSS, %u kbit/s",
				bitrate);
		} else {
			LOG_INF("Node ID %u, %u kbit/s", node_id, bitrate);
		}

		err = CO_CANopenInit(CO, NULL, NULL, OD, NULL, NMT_CONTROL,
				     FIRST_HB_TIME, SDO_SRV_TIMEOUT_TIME,
				     SDO_CLI_TIMEOUT_TIME, SDO_CLI_BLOCK,
				     node_id, &errInfo);
		if (err != CO_ERROR_NO &&
		    err != CO_ERROR_NODE_ID_UNCONFIGURED_LSS) {
			LOG_ERR("CO_CANopenInit: %d (0x%X)", err, errInfo);
			break;
		}

		err = CO_CANopenInitPDO(CO, CO->em, OD,
					node_id, &errInfo);
		if (err != CO_ERROR_NO &&
		    err != CO_ERROR_NODE_ID_UNCONFIGURED_LSS) {
			LOG_ERR("CO_CANopenInitPDO: %d (0x%X)", err, errInfo);
			break;
		}

		#ifdef CONFIG_CANOPENNODE_PROGRAM_DOWNLOAD
		if (canopen_program_download_attach(OD, CO->NMT, CO->em) != 0) {
			LOG_ERR("program download: OD entries missing");
		}
		#endif

		if (storage_err != 0U && !CO->nodeIdUnconfigured) {
			CO_errorReport(CO->em, CO_EM_NON_VOLATILE_MEMORY,
				       CO_EMC_HARDWARE, storage_err);
		}

		CO_CANsetNormalMode(CO->CANmodule);
		led_init(CO->NMT);
		LOG_INF("Running...");

		timePrevious = k_uptime_get();
		reset = CO_RESET_NOT;

		while (reset == CO_RESET_NOT) {
			uint32_t timeNow = k_uptime_get();
			uint32_t timeDiff_us = (timeNow - timePrevious) * 1000U;
			timePrevious = timeNow;

			/* Mainline processing */
			reset = CO_process(CO, false, timeDiff_us, NULL);
			CO_CANmodule_process(CO->CANmodule);

			/* Monitor for CAN bus-off */
			if (CO_isError(CO->em, CO_EM_CAN_TX_BUS_OFF)) {
				LOG_WRN("CAN bus-off");
			}

			k_sleep(K_MSEC(1));
		}

		LOG_INF("NMT reset request: %d (%s)", reset,
			reset == CO_RESET_APP ? "reset node" : "reset communication");
	}
	if (reset == CO_RESET_APP) {
		k_sleep(K_MSEC(50));   /* flush pending CAN TX (e.g. SDO response) */
	}
	/* NMT "reset node" (or init failure): full MCU reset */
	CO_CANsetConfigurationMode(CANptr);
	CO_delete(CO);
	CO = NULL;
	if (reset == CO_RESET_APP) {
		LOG_INF("Node reset requested, rebooting...");
		sys_reboot(SYS_REBOOT_COLD);
	}
	return 0;
}

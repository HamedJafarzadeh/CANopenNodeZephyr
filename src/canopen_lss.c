/*
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * CANopen LSS slave (CiA 305) for CANopenNode v4.x: node ID and bitrate
 * configuration over CAN.
 *
 * "Pending" values are written by the LSS master. A pending node ID becomes
 * active on NMT "reset communication", a pending bitrate only on the LSS
 * "activate bit timing" command. With CONFIG_CANOPENNODE_STORAGE, the LSS
 * "store configuration" command saves both as settings items "lss/node_id"
 * and "lss/bitrate", which are used from the next boot.
 */

#include <errno.h>

#include <zephyr/drivers/can.h>
#include <zephyr/kernel.h>
#ifdef CONFIG_CANOPENNODE_STORAGE
#include <zephyr/settings/settings.h>
#endif

#include <CANopen.h>
#include <canopennode.h>

#define LOG_LEVEL CONFIG_CANOPENNODE_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(canopen_lss);

struct canopen_lss_ctx {
	const struct device *dev;
	CO_t *co;
	uint8_t pending_node_id;
	uint16_t pending_bitrate; /* kbit/s */
	uint16_t active_bitrate;  /* kbit/s */
};

static struct canopen_lss_ctx lss;

/* Can the CAN controller generate this bitrate (kbit/s)? */
static bool_t canopen_lss_check_bitrate(void *object, uint16_t bitrate)
{
	uint32_t bps = bitrate * 1000U;
	struct can_timing timing;
	int err;

	ARG_UNUSED(object);

	if (bps == 0U || bps < can_get_bitrate_min(lss.dev) ||
	    bps > can_get_bitrate_max(lss.dev)) {
		return false;
	}

	/* Same acceptance rule as can_set_bitrate() */
	err = can_calc_timing(lss.dev, &timing, bps, 0);
	return err >= 0 && err <= CONFIG_CAN_SAMPLE_POINT_MARGIN;
}

/*
 * LSS "activate bit timing": stay silent for delay ms, switch, stay silent for
 * another delay ms. Runs inside CO_process(), so blocking here also keeps the
 * stack from transmitting; clearing CANnormal pauses the SYNC thread.
 */
static void canopen_lss_activate_bitrate(void *object, uint16_t delay)
{
	int err;

	ARG_UNUSED(object);

	LOG_INF("Bitrate change: %u -> %u kbit/s, delay %u ms",
		lss.active_bitrate, lss.pending_bitrate, delay);

	lss.co->CANmodule->CANnormal = false;
	k_sleep(K_MSEC(delay));

	CO_CANsetConfigurationMode((void *)lss.dev);
	err = can_set_bitrate(lss.dev, lss.pending_bitrate * 1000U);
	if (err == 0) {
		lss.active_bitrate = lss.pending_bitrate;
	} else {
		LOG_ERR("failed to set bitrate (err %d), keeping %u kbit/s",
			err, lss.active_bitrate);
		lss.pending_bitrate = lss.active_bitrate;
		(void)can_set_bitrate(lss.dev, lss.active_bitrate * 1000U);
	}

	k_sleep(K_MSEC(delay));
	CO_CANsetNormalMode(lss.co->CANmodule);
}

#ifdef CONFIG_CANOPENNODE_STORAGE
/* Called by settings_load_subtree("lss") */
static int canopen_lss_settings_set(const char *name, size_t len,
				    settings_read_cb read_cb, void *cb_arg)
{
	uint8_t id;
	uint16_t bitrate;

	if (lss.dev == NULL) {
		/* settings_load() called before canopen_lss_init() */
		return 0;
	}

	if (settings_name_steq(name, "node_id", NULL)) {
		if (len != sizeof(id) ||
		    read_cb(cb_arg, &id, sizeof(id)) != (ssize_t)sizeof(id)) {
			return -EINVAL;
		}
		if (CO_LSS_NODE_ID_VALID(id)) {
			lss.pending_node_id = id;
		}
		return 0;
	}

	if (settings_name_steq(name, "bitrate", NULL)) {
		if (len != sizeof(bitrate) ||
		    read_cb(cb_arg, &bitrate, sizeof(bitrate)) !=
		    (ssize_t)sizeof(bitrate)) {
			return -EINVAL;
		}
		if (canopen_lss_check_bitrate(NULL, bitrate)) {
			lss.pending_bitrate = bitrate;
		} else {
			LOG_WRN("ignoring unsupported stored bitrate %u", bitrate);
		}
		return 0;
	}

	return -ENOENT;
}

SETTINGS_STATIC_HANDLER_DEFINE(canopen_lss, "lss", NULL,
			       canopen_lss_settings_set, NULL, NULL);

/* Called on the LSS "store configuration" command */
static bool_t canopen_lss_store(void *object, uint8_t id, uint16_t bitrate)
{
	int err;

	ARG_UNUSED(object);

	err = settings_save_one("lss/node_id", &id, sizeof(id));
	if (err == 0) {
		err = settings_save_one("lss/bitrate", &bitrate, sizeof(bitrate));
	}
	if (err) {
		LOG_ERR("failed to store LSS configuration (err %d)", err);
		return false;
	}

	LOG_INF("Stored node ID %u, %u kbit/s", id, bitrate);
	return true;
}
#endif /* CONFIG_CANOPENNODE_STORAGE */

int canopen_lss_init(const struct device *dev, uint8_t node_id, uint16_t bitrate)
{
	int err = 0;

	if (dev == NULL || !CO_LSS_NODE_ID_VALID(node_id)) {
		return -EINVAL;
	}

	lss.dev = dev;
	lss.pending_node_id = node_id;
	lss.pending_bitrate = bitrate;

#ifdef CONFIG_CANOPENNODE_STORAGE
	err = settings_subsys_init();
	if (err == 0) {
		err = settings_load_subtree("lss");
	}
	if (err) {
		LOG_ERR("failed to load LSS configuration (err %d)", err);
	}
#endif

	lss.active_bitrate = lss.pending_bitrate;

	return err;
}

CO_ReturnError_t canopen_lss_attach(CO_t *co, CO_LSS_address_t *address)
{
	CO_ReturnError_t err;

	if (co == NULL || address == NULL || lss.dev == NULL) {
		return CO_ERROR_ILLEGAL_ARGUMENT;
	}

	lss.co = co;

	err = CO_LSSinit(co, address, &lss.pending_node_id, &lss.pending_bitrate);
	if (err != CO_ERROR_NO) {
		return err;
	}

	CO_LSSslave_initCkBitRateCall(co->LSSslave, NULL, canopen_lss_check_bitrate);
	CO_LSSslave_initActBitRateCall(co->LSSslave, NULL, canopen_lss_activate_bitrate);
#ifdef CONFIG_CANOPENNODE_STORAGE
	CO_LSSslave_initCfgStoreCall(co->LSSslave, NULL, canopen_lss_store);
#endif

	return CO_ERROR_NO;
}

uint8_t canopen_lss_get_node_id(void)
{
	return lss.pending_node_id;
}

uint16_t canopen_lss_get_bitrate(void)
{
	return lss.active_bitrate;
}

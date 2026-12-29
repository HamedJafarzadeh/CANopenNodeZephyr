/*
 * Copyright (c) 2019 Vestas Wind Systems A/S
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @defgroup CAN CAN BUS
 * @{
 * @}
 */

/**
 * @brief CANopen Network Stack
 * @defgroup canopen CANopen Network Stack
 * @ingroup CAN
 * @{
 */

#ifndef ZEPHYR_MODULES_CANOPENNODE_CANOPENNODE_H_
#define ZEPHYR_MODULES_CANOPENNODE_CANOPENNODE_H_

/*
 * CANopen.h pulls in CO_driver_target.h, which provides
 * canopen_led_callback_t, canopen_rxmsg_callback_t and
 * canopen_set_rxmsg_callback().
 */
#include <CANopen.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(CONFIG_CANOPENNODE_STORAGE) || defined(__DOXYGEN__)
#include <storage/CO_storage.h>

/**
 * @brief Initialize CANopen object dictionary storage and load stored data.
 *
 * Attaches the CANopenNode storage handlers to OD indexes 0x1010 (Store
 * parameters) and 0x1011 (Restore default parameters) and loads all
 * entries from the Zephyr settings subsystem (key "canopen/<entry key>").
 * Call this once after `CO_new()` and before the first `CO_CANopenInit()`,
 * so that the stack starts with the stored communication parameters.
 *
 * Writing 0x65766173 ('s','a','v','e' from LSB to MSB) to 0x1010 stores
 * entries with the CO_storage_cmd attribute: sub-index 1 stores all of
 * them, any other sub-index the entries with a matching subIndexOD.
 *
 * Writing 0x64616F6C ('l','o','a','d' from LSB to MSB) to 0x1011 deletes
 * entries with the CO_storage_restore attribute from non-volatile storage.
 * The compiled-in defaults take effect after the next reset.
 *
 * Stored data whose size does not match the entry (for example after an
 * object dictionary change) is ignored, and the defaults are kept.
 *
 * @param storage       Storage object, must exist permanently.
 * @param CANmodule     CANopenNode CAN module (CO->CANmodule).
 * @param od_1010       OD entry for 0x1010 (OD_ENTRY_H1010).
 * @param od_1011       OD entry for 0x1011 (OD_ENTRY_H1011).
 * @param entries       Storage entries, must exist permanently.
 * @param entries_count Number of entries (at most 32).
 * @param err_info      Set to a bit mask of the entries (bit n = entries[n])
 *                      that could not be loaded. Report it with
 *                      CO_errorReport(CO_EM_NON_VOLATILE_MEMORY) once the
 *                      stack is initialized.
 *
 * @return 0 on success, negative errno code on failure.
 */
int canopen_storage_init(CO_storage_t *storage, CO_CANmodule_t *CANmodule,
			 OD_entry_t *od_1010, OD_entry_t *od_1011,
			 CO_storage_entry_t *entries, uint8_t entries_count,
			 uint32_t *err_info);

/**
 * @brief Save CANopen object dictionary entries to non-volatile storage.
 *
 * Lets the application store data itself, for example entries with the
 * CO_storage_auto attribute that are not saved through OD 0x1010.
 *
 * @param sub_index 1 to save all entries, otherwise the subIndexOD of the
 *                  entries to save.
 *
 * @return 0 on success, -ENOENT if no entry matches, -EACCES if storage
 *         is not initialized, other negative errno code on failure.
 */
int canopen_storage_save(uint8_t sub_index);
#endif /* CONFIG_CANOPENNODE_STORAGE */

#if defined(CONFIG_CANOPENNODE_LSS) || defined(__DOXYGEN__)
/**
 * @brief Initialize the LSS slave configuration.
 *
 * Sets the default node ID and bitrate. With CONFIG_CANOPENNODE_STORAGE,
 * values stored by an LSS master (settings keys "lss/node_id" and
 * "lss/bitrate") replace them. Call this once, before the first
 * `CO_CANinit()`.
 *
 * @param dev     CAN device, must be ready.
 * @param node_id Default node ID, 1-127 or CO_LSS_NODE_ID_ASSIGNMENT (0xFF)
 *                to start unconfigured.
 * @param bitrate Default bitrate in kbit/s.
 *
 * @return 0 on success, -EINVAL on invalid arguments, other negative errno
 *         code if stored values could not be loaded (defaults are used).
 */
int canopen_lss_init(const struct device *dev, uint8_t node_id, uint16_t bitrate);

/**
 * @brief Attach the LSS slave to the CANopen stack.
 *
 * Call this in every communication reset, after `CO_CANinit()` and before
 * `CO_CANopenInit()`.
 *
 * @param co      CANopenNode object.
 * @param address LSS address, from OD 0x1018. Must be unique on the bus.
 *
 * @return CO_ERROR_NO on success, other CO_ReturnError_t on failure.
 */
CO_ReturnError_t canopen_lss_attach(CO_t *co, CO_LSS_address_t *address);

/**
 * @brief Get the node ID to use for the next communication reset.
 *
 * @return Node ID, or CO_LSS_NODE_ID_ASSIGNMENT (0xFF) if unconfigured.
 */
uint8_t canopen_lss_get_node_id(void);

/**
 * @brief Get the bitrate to pass to `CO_CANinit()`.
 *
 * @return Active bitrate in kbit/s.
 */
uint16_t canopen_lss_get_bitrate(void);
#endif /* CONFIG_CANOPENNODE_LSS */

/**
 * @brief Attach CANopen object dictionary program download handlers.
 *
 * Attach CANopen program download functions to object dictionary
 * indexes 0x1F50, 0x1F51, 0x1F56, and 0x1F57. This function must be
 * called after calling CANopenNode `CO_CANopenInit()`.
 *
 * @param od  CANopenNode object dictionary
 * @param nmt CANopenNode NMT object
 * @param em  CANopenNode Emergency object
 *
 * @return 0 on success, -ENOENT if an OD entry is missing
 */
int canopen_program_download_attach(OD_t *od, CO_NMT_t *nmt, CO_EM_t *em);

/**
 * @brief Initialize CANopen LED indicators.
 *
 * Initialize CANopen LED indicators and attach callbacks for setting
 * their state. Two LED indicators, a red and a green, are supported
 * according to CiA 303-3.
 *
 * @param nmt CANopenNode NMT object.
 * @param green_cb callback for changing state on the green LED indicator.
 * @param green_arg argument to pass to the green LED indicator callback.
 * @param red_cb callback for changing state on the red LED indicator.
 * @param red_arg argument to pass to the red LED indicator callback.
 */
void canopen_leds_init(CO_NMT_t *nmt,
		       canopen_led_callback_t green_cb, void *green_arg,
		       canopen_led_callback_t red_cb, void *red_arg);

/**
 * @brief Indicate CANopen program download in progress
 *
 * Indicate that a CANopen program download is in progress.
 *
 * @param in_progress true if program download is in progress, false otherwise
 */
void canopen_leds_program_download(bool in_progress);

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_MODULES_CANOPENNODE_CANOPENNODE_H_ */

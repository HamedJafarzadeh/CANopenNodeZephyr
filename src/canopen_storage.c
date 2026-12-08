/*
 * Copyright (c) 2019 Vestas Wind Systems A/S
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * CANopen object dictionary storage (OD 0x1010 / 0x1011) for CANopenNode
 * v4.x, backed by the Zephyr settings subsystem.
 *
 * Each CO_storage_entry_t is stored as one settings item named
 * "canopen/<entry->key>". On startup the items are loaded back into the
 * object dictionary, before CO_CANopenInit() reads them. Writing 'save' to
 * 0x1010 stores the matching entries; writing 'load' to 0x1011 deletes
 * them, so the compiled-in defaults apply from the next reset.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/settings/settings.h>

#include <CANopen.h>
#include <storage/CO_storage.h>

#include <canopennode.h>

#define LOG_LEVEL CONFIG_CANOPENNODE_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(canopen_storage);

#define CANOPEN_SETTINGS_ROOT "canopen"
#define CANOPEN_SETTINGS_KEY_MAX (sizeof(CANOPEN_SETTINGS_ROOT) + \
				  SETTINGS_MAX_NAME_LEN)

static CO_storage_t *canopen_storage;
static uint32_t canopen_storage_load_error;

static int canopen_storage_key(const CO_storage_entry_t *entry, char *buf,
			       size_t size)
{
	int len = snprintk(buf, size, CANOPEN_SETTINGS_ROOT "/%s", entry->key);

	return (len < 0 || (size_t)len >= size) ? -ENAMETOOLONG : 0;
}

static int canopen_storage_write(CO_storage_entry_t *entry)
{
	char key[CANOPEN_SETTINGS_KEY_MAX];
	int err;

	err = canopen_storage_key(entry, key, sizeof(key));
	if (err) {
		return err;
	}

	/* Keep the RPDO/SYNC thread from changing the data while it is saved */
	CO_LOCK_OD(canopen_storage->CANmodule);
	err = settings_save_one(key, entry->addr, entry->len);
	CO_UNLOCK_OD(canopen_storage->CANmodule);

	return err;
}

static ODR_t canopen_storage_store_cb(CO_storage_entry_t *entry,
				      CO_CANmodule_t *CANmodule)
{
	int err;

	ARG_UNUSED(CANmodule);

	err = canopen_storage_write(entry);
	if (err) {
		LOG_ERR("failed to store '%s' (err %d)", entry->key, err);
		return ODR_HW;
	}

	LOG_DBG("stored '%s' (%zu bytes)", entry->key, entry->len);
	return ODR_OK;
}

static ODR_t canopen_storage_restore_cb(CO_storage_entry_t *entry,
					CO_CANmodule_t *CANmodule)
{
	char key[CANOPEN_SETTINGS_KEY_MAX];
	int err;

	ARG_UNUSED(CANmodule);

	err = canopen_storage_key(entry, key, sizeof(key));
	if (err == 0) {
		err = settings_delete(key);
	}
	if (err && err != -ENOENT) {
		LOG_ERR("failed to delete '%s' (err %d)", entry->key, err);
		return ODR_HW;
	}

	LOG_DBG("deleted '%s', defaults apply after reset", entry->key);
	return ODR_OK;
}

static int canopen_settings_set(const char *name, size_t len,
				settings_read_cb read_cb, void *cb_arg)
{
	CO_storage_t *storage = canopen_storage;
	ssize_t rlen;

	if (storage == NULL) {
		/* settings_load() called before canopen_storage_init() */
		return 0;
	}

	for (uint8_t i = 0; i < storage->entriesCount; i++) {
		CO_storage_entry_t *entry = &storage->entries[i];

		if (!settings_name_steq(name, entry->key, NULL)) {
			continue;
		}

		if (len != entry->len) {
			/* Object dictionary layout changed since it was stored */
			LOG_WRN("'%s' size mismatch (stored %zu, expected %zu),"
				" using defaults", entry->key, len, entry->len);
			canopen_storage_load_error |= BIT(i);
			return 0;
		}

		rlen = read_cb(cb_arg, entry->addr, entry->len);
		if (rlen != (ssize_t)entry->len) {
			LOG_ERR("failed to load '%s' (err %zd)", entry->key,
				rlen);
			canopen_storage_load_error |= BIT(i);
			return 0;
		}

		LOG_DBG("loaded '%s' (%zu bytes)", entry->key, entry->len);
		return 0;
	}

	LOG_DBG("ignoring unknown key '%s'", name);
	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(canopen, CANOPEN_SETTINGS_ROOT, NULL,
			       canopen_settings_set, NULL, NULL);

int canopen_storage_init(CO_storage_t *storage, CO_CANmodule_t *CANmodule,
			 OD_entry_t *od_1010, OD_entry_t *od_1011,
			 CO_storage_entry_t *entries, uint8_t entries_count,
			 uint32_t *err_info)
{
	CO_ReturnError_t co_err;
	int err;

	if (storage == NULL || entries == NULL || err_info == NULL ||
	    entries_count > 32U) {
		return -EINVAL;
	}

	for (uint8_t i = 0; i < entries_count; i++) {
		if (entries[i].addr == NULL || entries[i].len == 0U ||
		    entries[i].key == NULL || entries[i].key[0] == '\0' ||
		    strlen(entries[i].key) > SETTINGS_MAX_NAME_LEN) {
			LOG_ERR("invalid storage entry %u", i);
			return -EINVAL;
		}
	}

	*err_info = 0U;

	co_err = CO_storage_init(storage, CANmodule, od_1010, od_1011,
				 canopen_storage_store_cb,
				 canopen_storage_restore_cb,
				 entries, entries_count);
	if (co_err != CO_ERROR_NO) {
		LOG_ERR("CO_storage_init failed (err %d)", co_err);
		return -EINVAL;
	}

	canopen_storage = storage;
	canopen_storage_load_error = 0U;

	err = settings_subsys_init();
	if (err) {
		LOG_ERR("failed to initialize settings (err %d)", err);
		*err_info = (uint32_t)BIT64_MASK(entries_count);
		return err;
	}

	err = settings_load_subtree(CANOPEN_SETTINGS_ROOT);
	if (err) {
		LOG_ERR("failed to load settings (err %d)", err);
		*err_info = (uint32_t)BIT64_MASK(entries_count);
		return err;
	}

	storage->enabled = true;
	*err_info = canopen_storage_load_error;

	return 0;
}

int canopen_storage_save(uint8_t sub_index)
{
	CO_storage_t *storage = canopen_storage;
	bool found = false;
	int ret = 0;

	if (storage == NULL || !storage->enabled) {
		return -EACCES;
	}

	for (uint8_t i = 0; i < storage->entriesCount; i++) {
		CO_storage_entry_t *entry = &storage->entries[i];
		int err;

		if (sub_index != 1U && entry->subIndexOD != sub_index) {
			continue;
		}

		found = true;
		err = canopen_storage_write(entry);
		if (err) {
			LOG_ERR("failed to store '%s' (err %d)", entry->key,
				err);
			ret = err;
		}
	}

	return found ? ret : -ENOENT;
}

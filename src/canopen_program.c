/*
 * CiA 302-3 program download for CANopenNode v4.x + MCUboot.
 * Based on upstream canopen_program.c (c) 2020 Vestas Wind Systems A/S
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CANopen program download (CiA 302-3) for CANopenNode v4.x.
 *
 * Implements firmware download over CANopen SDO into the MCUboot secondary
 * slot (slot1) using the object dictionary entries defined by CiA 302-3:
 *
 * | Index    | Name                            | Type   | Access |
 * |----------|---------------------------------|--------|--------|
 * | 0x1F50:1 | Program data                    | DOMAIN | wo     |
 * | 0x1F51:1 | Program control                 | U8     | rw     |
 * | 0x1F56:1 | Program software identification | U32    | ro     |
 * | 0x1F57:1 | Flash status identification     | U32    | ro     |
 *
 * Typical download sequence, as performed by the Zephyr `west flash
 * --runner canopen` runner:
 *
 * -# NMT: enter pre-operational state.
 * -# Write @ref PROGRAM_CTRL_STOP, then @ref PROGRAM_CTRL_CLEAR to 0x1F51:1.
 * -# Download the signed image (`zephyr.signed.bin`) to 0x1F50:1.
 * -# Poll 0x1F57:1 until it reads @ref FLASH_STATUS_NO_ERROR.
 * -# Write @ref PROGRAM_CTRL_START to 0x1F51:1. The node requests an MCUboot
 *    test upgrade and resets.
 * -# After boot-up, enter pre-operational state and write
 *    @ref PROGRAM_CTRL_ZEPHYR_CONFIRM to 0x1F51:1 to make the image permanent.
 *    An unconfirmed image is reverted by MCUboot on the next reset.
 *
 * All OD callbacks run in the context of CO_process() with the OD lock held.
 */

#include <CANopen.h>
#include <canopennode.h>

#include <zephyr/dfu/flash_img.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>

#define LOG_LEVEL CONFIG_CANOPENNODE_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(canopen_program);

/**
 * @name Object dictionary indexes
 * @{
 */
/** Program data: the image is streamed here (DOMAIN, sub-index 1). */
#define OD_H1F50_PROGRAM_DATA 0x1F50
/** Program control: commands and status (U8, sub-index 1). */
#define OD_H1F51_PROGRAM_CTRL 0x1F51
/** Program software identification: CRC32 of the image (U32, sub-index 1). */
#define OD_H1F56_PROGRAM_SWID 0x1F56
/** Flash status identification (U32, sub-index 1). */
#define OD_H1F57_FLASH_STATUS 0x1F57
/** @} */

/**
 * @name Program control commands / status (0x1F51)
 *
 * The same values are written as commands and read back as status.
 * @{
 */
/** Stop the program; required before @ref PROGRAM_CTRL_CLEAR. */
#define PROGRAM_CTRL_STOP           0x00
/** Start the program; boots a newly downloaded image if one is staged. */
#define PROGRAM_CTRL_START          0x01
/** Reset the program (not supported, rejected with ODR_INVALID_VALUE). */
#define PROGRAM_CTRL_RESET          0x02
/** Clear the program; prepares slot1 for a download. */
#define PROGRAM_CTRL_CLEAR          0x03
/**
 * Zephyr specific: confirm the running MCUboot image. Read as status while
 * the running image is not yet confirmed.
 */
#define PROGRAM_CTRL_ZEPHYR_CONFIRM 0x80
/** @} */

/**
 * @name Flash status identification values (0x1F57)
 *
 * Bit 0 indicates an operation in progress, bits 1..7 hold the error code.
 * @{
 */
/** Flash operation in progress. */
#define FLASH_STATUS_IN_PROGRESS         BIT(0)
/** No error. */
#define FLASH_STATUS_NO_ERROR            (0U << 1U)
/** No valid program available. */
#define FLASH_STATUS_NO_VALID_PROGRAM    (1U << 1U)
/** Data format unknown. */
#define FLASH_STATUS_DATA_FORMAT_UNKNOWN (2U << 1U)
/** Data format error or data CRC error (e.g. premature end of download). */
#define FLASH_STATUS_DATA_FORMAT_ERROR   (3U << 1U)
/** Download attempted without a preceding clear command. */
#define FLASH_STATUS_FLASH_NOT_CLEARED   (4U << 1U)
/** Flash write error. */
#define FLASH_STATUS_FLASH_WRITE_ERROR   (5U << 1U)
/** General address error. */
#define FLASH_STATUS_GENERAL_ADDR_ERROR  (6U << 1U)
/** Flash is secured (write access denied). */
#define FLASH_STATUS_FLASH_SECURED       (7U << 1U)
/** Unspecified error. */
#define FLASH_STATUS_UNSPECIFIED_ERROR   (63U << 1U)
/** @} */

/**
 * @brief Program download runtime state.
 */
struct canopen_program_context {
	/** NMT object, used for state checks and to request a node reset. */
	CO_NMT_t *nmt;
	/** Emergency object, used to report non-volatile memory errors. */
	CO_EM_t *em;
	/** Zephyr flash image writer for the secondary slot. */
	struct flash_img_context flash_img_ctx;
	/** Current value reported in 0x1F57:1 (FLASH_STATUS_*). */
	uint32_t flash_status;
	/** Current program status (PROGRAM_CTRL_*), see program_get_status(). */
	uint8_t program_status;
	/** True when a complete image has been written to slot1. */
	bool flash_written;
	/** True once the state has been initialized by the first attach. */
	bool initialized;
	/** OD extension for 0x1F50. Must stay allocated while attached. */
	OD_extension_t ext_1f50;
	/** OD extension for 0x1F51. Must stay allocated while attached. */
	OD_extension_t ext_1f51;
	/** OD extension for 0x1F56. Must stay allocated while attached. */
	OD_extension_t ext_1f56;
	/** OD extension for 0x1F57. Must stay allocated while attached. */
	OD_extension_t ext_1f57;
};

/** Single program download instance (program number 1). */
static struct canopen_program_context ctx;

/**
 * @brief Set the CiA 303-3 program download LED indication.
 *
 * No-op if @kconfig{CONFIG_CANOPENNODE_LEDS} is disabled.
 *
 * @param in_progress true while a download is in progress.
 */
static void leds_program_download(bool in_progress)
{
	if (IS_ENABLED(CONFIG_CANOPENNODE_LEDS)) {
		canopen_leds_program_download(in_progress);
	}
}

/**
 * @brief Report a non-volatile memory error via CANopen emergency.
 *
 * @param err Negative errno value, sent as EMCY info code.
 */
static void report_hw_error(int err)
{
	CO_errorReport(ctx.em, CO_EM_NON_VOLATILE_MEMORY, CO_EMC_HARDWARE,
		       (uint32_t)err);
}

/**
 * @brief Get the current program status.
 *
 * An unconfirmed MCUboot image takes precedence over any other status. This
 * is evaluated on every call, since the application may confirm the image by
 * other means.
 *
 * @return @ref PROGRAM_CTRL_ZEPHYR_CONFIRM if the running image is not
 *         confirmed, otherwise the stored PROGRAM_CTRL_* status.
 */
static uint8_t program_get_status(void)
{
	/* A non-confirmed image takes precedence over any other status */
	if (!boot_is_img_confirmed()) {
		return PROGRAM_CTRL_ZEPHYR_CONFIRM;
	}

	return ctx.program_status;
}

/* ---- 0x1F50 Program data (DOMAIN, write only) ---- */

/**
 * @brief OD write callback for 0x1F50 (program data).
 *
 * Called by the SDO server once per filled SDO buffer. Streams the received
 * bytes into slot1 using the flash image writer. The first call
 * (`dataOffset == 0`) initializes the writer; the last call (offset plus
 * @p count reaches `dataLength`) flushes it and finalizes the status.
 *
 * Requires a preceding @ref PROGRAM_CTRL_CLEAR command.
 *
 * @param stream       OD stream; `dataOffset` is advanced by this function.
 * @param buf          Received data.
 * @param count        Number of bytes in @p buf.
 * @param countWritten Set to the number of bytes consumed.
 *
 * @retval ODR_PARTIAL        More data is expected.
 * @retval ODR_OK             Last segment written.
 * @retval ODR_SUB_NOT_EXIST  Sub-index other than 1.
 * @retval ODR_DATA_DEV_STATE Program not cleared.
 * @retval ODR_HW             Flash init or write failure.
 */
static ODR_t write_1f50(OD_stream_t *stream, const void *buf,
			OD_size_t count, OD_size_t *countWritten)
{
	bool first;
	bool last;
	int err;

	if (stream->subIndex != 1U) {
		return ODR_SUB_NOT_EXIST;
	}

	if (program_get_status() != PROGRAM_CTRL_CLEAR) {
		ctx.flash_status = FLASH_STATUS_FLASH_NOT_CLEARED;
		return ODR_DATA_DEV_STATE;
	}

	first = (stream->dataOffset == 0U);
	/* dataLength is the size announced by the client, or the final size
	 * on the last segment if the client did not announce one.
	 */
	last = (stream->dataLength != 0U) &&
	       ((stream->dataOffset + count) >= stream->dataLength);

	if (first) {
		err = flash_img_init(&ctx.flash_img_ctx);
		if (err) {
			LOG_ERR("failed to init flash img (err %d)", err);
			report_hw_error(err);
			ctx.flash_status = FLASH_STATUS_FLASH_WRITE_ERROR;
			return ODR_HW;
		}
		ctx.flash_status = FLASH_STATUS_IN_PROGRESS;
		leds_program_download(true);
		LOG_DBG("download started, total = %u", stream->dataLength);
	}

	err = flash_img_buffered_write(&ctx.flash_img_ctx, buf, count, last);
	if (err) {
		LOG_ERR("flash write failed (err %d)", err);
		report_hw_error(err);
		ctx.flash_status = FLASH_STATUS_FLASH_WRITE_ERROR;
		leds_program_download(false);
		return ODR_HW;
	}

	stream->dataOffset += count;
	*countWritten = count;

	if (!last) {
		return ODR_PARTIAL;
	}

	if (flash_img_bytes_written(&ctx.flash_img_ctx) != stream->dataLength) {
		LOG_WRN("premature end of program download");
		ctx.flash_status = FLASH_STATUS_DATA_FORMAT_ERROR;
	} else {
		LOG_INF("program downloaded (%u bytes)", stream->dataLength);
		ctx.flash_written = true;
		ctx.flash_status = FLASH_STATUS_NO_ERROR;
	}

	ctx.program_status = PROGRAM_CTRL_STOP;
	leds_program_download(false);

	return ODR_OK;
}

/* ---- 0x1F51 Program control (U8) ---- */

/**
 * @brief Handle the @ref PROGRAM_CTRL_STOP command.
 *
 * @retval ODR_OK             Program stopped.
 * @retval ODR_DATA_DEV_STATE Running image is not confirmed.
 */
static ODR_t cmd_stop(void)
{
	if (program_get_status() == PROGRAM_CTRL_ZEPHYR_CONFIRM) {
		return ODR_DATA_DEV_STATE;
	}
	ctx.program_status = PROGRAM_CTRL_STOP;
	return ODR_OK;
}

/**
 * @brief Handle the @ref PROGRAM_CTRL_START command.
 *
 * If a complete image has been downloaded, requests an MCUboot test upgrade
 * and an NMT node reset. The reset is performed by the application once
 * CO_process() returns CO_RESET_APP. Otherwise only the status is updated.
 *
 * @retval ODR_OK             Started, or upgrade and reset requested.
 * @retval ODR_DATA_DEV_STATE Running image is not confirmed.
 * @retval ODR_HW             boot_request_upgrade() failed.
 */
static ODR_t cmd_start(void)
{
	int err;

	if (program_get_status() == PROGRAM_CTRL_ZEPHYR_CONFIRM) {
		return ODR_DATA_DEV_STATE;
	}

	if (ctx.flash_written) {
		LOG_INF("requesting upgrade and reset");
		err = boot_request_upgrade(BOOT_UPGRADE_TEST);
		if (err) {
			LOG_ERR("failed to request upgrade (err %d)", err);
			report_hw_error(err);
			return ODR_HW;
		}
		CO_NMT_sendInternalCommand(ctx.nmt, CO_NMT_RESET_NODE);
	} else {
		ctx.program_status = PROGRAM_CTRL_START;
	}

	return ODR_OK;
}

/**
 * @brief Handle the @ref PROGRAM_CTRL_CLEAR command.
 *
 * Erases slot1 unless @kconfig{CONFIG_IMG_ERASE_PROGRESSIVELY} is enabled, in
 * which case pages are erased on demand during the download.
 *
 * @warning A full erase blocks CO_process() (heartbeats, SDO) for the whole
 *          erase time. Enabling progressive erase is strongly recommended.
 *
 * @retval ODR_OK             Program cleared, ready for download.
 * @retval ODR_DATA_DEV_STATE Program not stopped.
 * @retval ODR_HW             Erase failed.
 */
static ODR_t cmd_clear(void)
{
	int err;

	if (program_get_status() != PROGRAM_CTRL_STOP) {
		return ODR_DATA_DEV_STATE;
	}

	if (!IS_ENABLED(CONFIG_IMG_ERASE_PROGRESSIVELY)) {
		/* WARNING: blocks CO_process() for the whole erase time */
		err = boot_erase_img_bank(PARTITION_ID(slot1_partition));
		if (err) {
			LOG_ERR("failed to erase image bank (err %d)", err);
			report_hw_error(err);
			return ODR_HW;
		}
	}

	ctx.program_status = PROGRAM_CTRL_CLEAR;
	ctx.flash_status = FLASH_STATUS_NO_ERROR;
	ctx.flash_written = false;

	return ODR_OK;
}

/**
 * @brief Handle the @ref PROGRAM_CTRL_ZEPHYR_CONFIRM command.
 *
 * Marks the running MCUboot image as confirmed so it is not reverted on the
 * next reset. Does nothing if the image is already confirmed.
 *
 * @retval ODR_OK Image confirmed (or already confirmed).
 * @retval ODR_HW boot_write_img_confirmed() failed.
 */
static ODR_t cmd_confirm(void)
{
	int err;

	if (program_get_status() == PROGRAM_CTRL_ZEPHYR_CONFIRM) {
		err = boot_write_img_confirmed();
		if (err) {
			LOG_ERR("failed to confirm image (err %d)", err);
			report_hw_error(err);
			return ODR_HW;
		}
		LOG_INF("program confirmed");
		ctx.program_status = PROGRAM_CTRL_START;
	}

	return ODR_OK;
}

/**
 * @brief OD read callback for 0x1F51 (program control).
 *
 * Sub-index 0 is read from the OD; sub-index 1 returns the current program
 * status from program_get_status().
 *
 * @param stream    OD stream.
 * @param buf       Destination buffer.
 * @param count     Size of @p buf in bytes.
 * @param countRead Set to the number of bytes written to @p buf.
 *
 * @retval ODR_OK           Value read.
 * @retval ODR_DEV_INCOMPAT @p buf too small.
 */
static ODR_t read_1f51(OD_stream_t *stream, void *buf,
		       OD_size_t count, OD_size_t *countRead)
{
	if (stream->subIndex == 0U) {
		return OD_readOriginal(stream, buf, count, countRead);
	}
	if (count < 1U) {
		return ODR_DEV_INCOMPAT;
	}

	((uint8_t *)buf)[0] = program_get_status();
	*countRead = 1U;

	return ODR_OK;
}

/**
 * @brief OD write callback for 0x1F51 (program control).
 *
 * Dispatches the received PROGRAM_CTRL_* command. Commands are only accepted
 * in the NMT pre-operational state. The OD variable itself is never written;
 * the status is held in the program download context.
 *
 * @param stream       OD stream.
 * @param buf          Received command byte.
 * @param count        Number of bytes in @p buf (must be 1).
 * @param countWritten Set to 1 on success.
 *
 * @retval ODR_OK             Command executed.
 * @retval ODR_READONLY       Sub-index other than 1.
 * @retval ODR_TYPE_MISMATCH  Wrong data length.
 * @retval ODR_DATA_DEV_STATE Not pre-operational, or command not allowed in
 *                            the current program status.
 * @retval ODR_INVALID_VALUE  Unsupported command.
 * @retval ODR_HW             Flash or bootloader operation failed.
 */
static ODR_t write_1f51(OD_stream_t *stream, const void *buf,
			OD_size_t count, OD_size_t *countWritten)
{
	uint8_t cmd;
	ODR_t ret;

	if (stream->subIndex != 1U) {
		return ODR_READONLY;
	}
	if (count != 1U) {
		return ODR_TYPE_MISMATCH;
	}
	if (CO_NMT_getInternalState(ctx.nmt) != CO_NMT_PRE_OPERATIONAL) {
		LOG_DBG("not in pre-operational state");
		return ODR_DATA_DEV_STATE;
	}

	cmd = ((const uint8_t *)buf)[0];
	LOG_DBG("program status = %u, cmd = %u", program_get_status(), cmd);

	switch (cmd) {
	case PROGRAM_CTRL_STOP:
		ret = cmd_stop();
		break;
	case PROGRAM_CTRL_START:
		ret = cmd_start();
		break;
	case PROGRAM_CTRL_CLEAR:
		ret = cmd_clear();
		break;
	case PROGRAM_CTRL_ZEPHYR_CONFIRM:
		ret = cmd_confirm();
		break;
	case PROGRAM_CTRL_RESET:
	default:
		LOG_DBG("unsupported command %u", cmd);
		ret = ODR_INVALID_VALUE;
		break;
	}

	if (ret == ODR_OK) {
		*countWritten = 1U;
	}

	return ret;
}

/* ---- 0x1F56 Program software identification (U32, CRC32 of image) ---- */

/**
 * @brief Calculate the CRC32 (IEEE) of a region in a flash area.
 *
 * @param fa     Flash area to read from; must be open.
 * @param offset Offset within the flash area to start at.
 * @param size   Number of bytes to include in the calculation.
 * @param pcrc   Set to the calculated CRC on success.
 *
 * @return 0 on success, negative errno from flash_area_read() on failure.
 */
static int flash_crc(const struct flash_area *fa, off_t offset, size_t size,
		     uint32_t *pcrc)
{
	uint32_t crc = 0;
	uint8_t buffer[32];

	while (size > 0) {
		size_t len = MIN(size, sizeof(buffer));
		int err = flash_area_read(fa, offset, buffer, len);

		if (err) {
			return err;
		}
		crc = crc32_ieee_update(crc, buffer, len);
		offset += len;
		size -= len;
	}

	*pcrc = crc;
	return 0;
}

/**
 * @brief OD read callback for 0x1F56 (program software identification).
 *
 * Returns the CRC32 of the image that is running (slot0) or, if a new image
 * has been downloaded, of the image that will boot on the next
 * @ref PROGRAM_CTRL_START (slot1). The CRC covers the MCUboot header and the
 * image body (`image_size` bytes), but not the trailing TLVs. Reads 0 if no
 * valid MCUboot v1 header is found.
 *
 * The OD lock is released while reading flash, since this can take 100 ms or
 * more, and re-acquired before returning.
 *
 * @param stream    OD stream.
 * @param buf       Destination buffer (little-endian U32 on success).
 * @param count     Size of @p buf in bytes.
 * @param countRead Set to 4 on success.
 *
 * @retval ODR_OK           Value read.
 * @retval ODR_DEV_INCOMPAT @p buf too small.
 * @retval ODR_HW           Flash access failed.
 */
static ODR_t read_1f56(OD_stream_t *stream, void *buf,
		       OD_size_t count, OD_size_t *countRead)
{
	const struct flash_area *fa;
	struct mcuboot_img_header header;
	uint32_t crc = 0;
	uint8_t fa_id;
	ODR_t ret = ODR_OK;
	int err;

	if (stream->subIndex == 0U) {
		return OD_readOriginal(stream, buf, count, countRead);
	}
	if (count < sizeof(uint32_t)) {
		return ODR_DEV_INCOMPAT;
	}

	/* Reading flash can take 100+ ms; don't hold the OD lock meanwhile */
	CO_UNLOCK_OD(NULL);

	fa_id = ctx.flash_written ? PARTITION_ID(slot1_partition)
				  : PARTITION_ID(slot0_partition);

	err = boot_read_bank_header(fa_id, &header, sizeof(header));
	if (err || header.mcuboot_version != 1) {
		LOG_WRN("no valid image header (err %d)", err);
		crc = 0U;
		goto out;
	}

	err = flash_area_open(fa_id, &fa);
	if (err) {
		report_hw_error(err);
		ret = ODR_HW;
		goto out;
	}

	err = flash_crc(fa, 0, header.h.v1.image_size, &crc);
	flash_area_close(fa);
	if (err) {
		report_hw_error(err);
		ret = ODR_HW;
	}

out:
	CO_LOCK_OD(NULL);

	if (ret == ODR_OK) {
		sys_put_le32(crc, buf);
		*countRead = sizeof(uint32_t);
	}
	return ret;
}

/* ---- 0x1F57 Flash status identification (U32) ---- */

/**
 * @brief OD read callback for 0x1F57 (flash status identification).
 *
 * @param stream    OD stream.
 * @param buf       Destination buffer (little-endian U32 on success).
 * @param count     Size of @p buf in bytes.
 * @param countRead Set to 4 on success.
 *
 * @retval ODR_OK           Value read (FLASH_STATUS_*).
 * @retval ODR_DEV_INCOMPAT @p buf too small.
 */
static ODR_t read_1f57(OD_stream_t *stream, void *buf,
		       OD_size_t count, OD_size_t *countRead)
{
	if (stream->subIndex == 0U) {
		return OD_readOriginal(stream, buf, count, countRead);
	}
	if (count < sizeof(uint32_t)) {
		return ODR_DEV_INCOMPAT;
	}

	sys_put_le32(ctx.flash_status, buf);
	*countRead = sizeof(uint32_t);

	return ODR_OK;
}

/* ---- attach ---- */

/**
 * @brief Register read/write callbacks for one OD entry.
 *
 * The extension applies to all sub-indexes of the entry, so the callbacks
 * must handle sub-index 0 themselves (typically via OD_readOriginal()).
 *
 * @param od    Object dictionary.
 * @param index OD index to extend.
 * @param ext   Extension storage; must remain valid while attached.
 * @param rd    Read callback, or NULL to disable reads.
 * @param wr    Write callback, or NULL to disable writes.
 *
 * @retval 0       Success.
 * @retval -ENOENT @p index does not exist in @p od.
 */
static int attach(OD_t *od, uint16_t index, OD_extension_t *ext,
		  ODR_t (*rd)(OD_stream_t *, void *, OD_size_t, OD_size_t *),
		  ODR_t (*wr)(OD_stream_t *, const void *, OD_size_t, OD_size_t *))
{
	ext->object = NULL;
	ext->read = rd;
	ext->write = wr;

	if (OD_extension_init(OD_find(od, index), ext) != ODR_OK) {
		LOG_ERR("OD entry 0x%04X missing", index);
		return -ENOENT;
	}
	return 0;
}

/**
 * @brief Attach CANopen object dictionary program download handlers.
 *
 * See canopennode.h for the public API description. May be called again
 * after every NMT communication reset; the download state is initialized
 * only on the first call, so a staged image survives communication resets.
 */
int canopen_program_download_attach(OD_t *od, CO_NMT_t *nmt, CO_EM_t *em)
{
	int err = 0;

	ctx.nmt = nmt;
	ctx.em = em;

	/* Keep download state across NMT communication resets */
	if (!ctx.initialized) {
		ctx.program_status = PROGRAM_CTRL_START;
		ctx.flash_status = FLASH_STATUS_NO_ERROR;
		ctx.flash_written = false;
		ctx.initialized = true;
	}

	err |= attach(od, OD_H1F50_PROGRAM_DATA, &ctx.ext_1f50,
		      OD_readOriginal, write_1f50);
	err |= attach(od, OD_H1F51_PROGRAM_CTRL, &ctx.ext_1f51,
		      read_1f51, write_1f51);
	err |= attach(od, OD_H1F56_PROGRAM_SWID, &ctx.ext_1f56,
		      read_1f56, NULL);
	err |= attach(od, OD_H1F57_FLASH_STATUS, &ctx.ext_1f57,
		      read_1f57, NULL);

	return err ? -ENOENT : 0;
}

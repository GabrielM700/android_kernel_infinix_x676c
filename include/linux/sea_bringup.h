/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Redmi Note 12S bring-up safety net (CONFIG_ARM64_SEA_BRINGUP).
 *
 * Android formats partitions it cannot mount. While drivers are missing, no
 * command that could change the internal storage may reach it.
 */
#ifndef _LINUX_SEA_BRINGUP_H
#define _LINUX_SEA_BRINGUP_H

#include <linux/kconfig.h>
#include <linux/types.h>
#include <scsi/scsi_proto.h>

static inline bool sea_bringup(void)
{
	return IS_ENABLED(CONFIG_ARM64_SEA_BRINGUP);
}

struct scsi_device;
#ifdef CONFIG_ARM64_SEA_BRINGUP
bool sea_scsi_external(struct scsi_device *sdev);
bool sea_scsi_scratch(struct scsi_device *sdev);
#else
static inline bool sea_scsi_external(struct scsi_device *sdev)
{
	return true;
}

static inline bool sea_scsi_scratch(struct scsi_device *sdev)
{
	return false;
}
#endif

/* Allow list: anything not known to be harmless is refused. */
static inline bool sea_scsi_cmd_allowed(const u8 *cdb)
{
	if (!sea_bringup())
		return true;

	switch (cdb[0]) {
	case TEST_UNIT_READY:
	case REQUEST_SENSE:
	case INQUIRY:
	case REPORT_LUNS:
	case MODE_SENSE:
	case MODE_SENSE_10:
	case READ_CAPACITY:
	case READ_6:
	case READ_10:
	case READ_12:
	case READ_16:
	case START_STOP:
	case SYNCHRONIZE_CACHE:
	case SYNCHRONIZE_CACHE_16:
	case SECURITY_PROTOCOL_IN:
	case MAINTENANCE_IN:
	case LOG_SENSE:
	case GET_EVENT_STATUS_NOTIFICATION:
		return true;
	case SERVICE_ACTION_IN_16:
		return (cdb[1] & 0x1f) == SAI_READ_CAPACITY_16;
	default:
		return false;
	}
}

#endif

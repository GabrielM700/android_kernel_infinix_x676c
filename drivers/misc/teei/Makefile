# SPDX-License-Identifier: GPL-2.0
obj-$(CONFIG_MICROTRUST_TEEI) += isee.o

isee-y := tz_driver/teei_client_main.o tz_driver/fdrv.o \
	tz_driver/backward_driver.o tz_driver/irq_register.o \
	tz_driver/notify_queue.o tz_driver/teei_fp.o \
	tz_driver/teei_smc_call.o tz_driver/tz_log.o \
	tz_driver/switch_queue.o tz_driver/teei_keymaster.o \
	tz_driver/teei_cancel_cmd.o tz_driver/teei_client_transfer_data.o \
	tz_driver/sysfs.o tz_driver/teei_task_link.o \
	tz_vfs/vfsFun.o tz_vfs/fp_vendor.o \
	tee/tee_core.o tee/tee_shm.o tee/tee_shm_pool.o \
	tee/tee_client_api.o tee/capi_proxy.o \
	tee/soter/core.o tee/soter/call.o \
	ut_keymaster/ut_keymaster.o teei_fp/fp_func.o tz_dcih/tz_dcih.o

ccflags-y += -include $(src)/teei_compat.h
ccflags-y += -I$(src)/common/include -I$(src)/tz_driver \
	-I$(src)/tz_driver/include -I$(src)/tee -DUT_DMA_ZONE
# vendor code: keep it close to the original instead of chasing style warnings
ccflags-y += -Wno-missing-prototypes -Wno-missing-declarations \
	-Wno-unused-variable -Wno-unused-but-set-variable \
	-Wno-macro-redefined -Wno-format

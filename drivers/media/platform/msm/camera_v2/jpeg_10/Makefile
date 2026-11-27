# SPDX-License-Identifier: GPL-2.0-only
ccflags-y += -I$(srctree)/drivers/media/platform/msm/camera_v2
ccflags-y += -I$(srctree)/drivers/media/platform/msm/camera_v2/jpeg_10
ccflags-y += -I$(srctree)/drivers/media/platform/msm/camera_v2/sensor/io
ccflags-y += -I$(srctree)/drivers/media/platform/msm/camera_v2/smmu
ccflags-y += -include $(srctree)/drivers/media/platform/msm/camera_v2/cam_compat.h
ccflags-y += -Wno-missing-prototypes

obj-$(CONFIG_MSMB_JPEG) += msm_jpeg_dev.o msm_jpeg_sync.o msm_jpeg_core.o msm_jpeg_hw.o msm_jpeg_platform.o

# Copyright (c) 2026 SwanLink (Jiangsu) Technology Development Co., LTD.
#
# This software is licensed under the terms of the GNU General Public
# License version 2, as published by the Free Software Foundation, and
# may be copied, distributed, and modified under those terms.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU General Public License for more details.

# P7885 (Unisoc wukong100) UADM audio board driver.
# Gated by CONFIG_DRIVERS_HDF_AUDIO_UADM_P7885 (default n).

KHDF_AUDIO_KHDF_ROOT_DIR = drivers/hdf/khdf
KHDF_FRAMEWORK_ROOT_DIR = drivers/hdf/framework
# drivers/hdf/framework links to drivers/hdf_core/framework, so three ".." climb back to the source root.
# Keep the board path in one variable so include and source paths cannot drift apart.
KHDF_AUDIO_UADM_P7885_DIR = drivers/hdf/framework/../../../device/board/revoview/wukong100/audio_uadm_drivers
KHDF_AUDIO_UADM_P7885_INC_DIR = $(KHDF_AUDIO_UADM_P7885_DIR)

obj-$(CONFIG_DRIVERS_HDF_AUDIO_UADM_P7885) += \
        hdf_device/primary/p7885_uadm_gate.o \
        hdf_device/primary/p7885_uadm_codec.o \
        hdf_device/primary/p7885_uadm_dai.o \
        hdf_device/primary/p7885_uadm_dma.o \
        hdf_device/primary/p7885_uadm_dsp.o \
        hdf_device/primary/p7885_uadm_vbc_dsp.o \
        hdf_device/headset_monitor/analog_headset_monitor.o

ccflags-$(CONFIG_DRIVERS_HDF_AUDIO_UADM_P7885) += \
        -I$(srctree)/$(KHDF_AUDIO_KHDF_ROOT_DIR)/osal/include \
        -I$(srctree)/$(KHDF_FRAMEWORK_ROOT_DIR)/include/core \
        -I$(srctree)/drivers/hdf/inner_api/osal/shared \
        -I$(srctree)/drivers/hdf/inner_api/host/shared \
        -I$(srctree)/drivers/hdf/inner_api/utils \
        -I$(srctree)/drivers/hdf/inner_api/core \
        -I$(srctree)/$(KHDF_FRAMEWORK_ROOT_DIR)/include/utils \
        -I$(srctree)/$(KHDF_FRAMEWORK_ROOT_DIR)/include/osal \
        -I$(srctree)/$(KHDF_FRAMEWORK_ROOT_DIR)/include/platform \
        -I$(srctree)/$(KHDF_FRAMEWORK_ROOT_DIR)/include/config \
        -I$(srctree)/$(KHDF_FRAMEWORK_ROOT_DIR)/include/audio \
        -I$(srctree)/$(KHDF_FRAMEWORK_ROOT_DIR)/ability/sbuf/include \
        -I$(srctree)/$(KHDF_FRAMEWORK_ROOT_DIR)/core/common/include/host \
        -I$(srctree)/$(KHDF_FRAMEWORK_ROOT_DIR)/core/host/include \
        -I$(srctree)/$(KHDF_FRAMEWORK_ROOT_DIR)/model/audio/uadm/hdf_driver/interface \
        -I$(srctree)/$(KHDF_FRAMEWORK_ROOT_DIR)/model/audio/uadm/hdf_driver/driver_common/include \
        -I$(srctree)/bounds_checking_function/include \
        -I$(srctree)/$(KHDF_AUDIO_UADM_P7885_INC_DIR)/hdf_device/primary

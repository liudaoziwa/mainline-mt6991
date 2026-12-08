# SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note
#
# (C) COPYRIGHT 2012-2023 ARM Limited. All rights reserved.
#
# This program is free software and is provided to you under the terms of the
# GNU General Public License version 2 as published by the Free Software
# Foundation, and any use by you of this program is subject to the terms
# of such GNU license.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, you can access it online at
# http://www.gnu.org/licenses/gpl-2.0.html.
#
#

# RMX6688 mainline integration: no Android/MTK build-time policy overrides.
KO_CODE_PATH := $(src)
MALI_PLATFORM_DIR := $(subst ",,$(CONFIG_MALI_PLATFORM_NAME))
MALI_RELEASE_NAME := '"r49p1-mainline"'
MALI_USE_CSF := 1
MALI_CUSTOMER_RELEASE := 1
MALI_UNIT_TEST := 0
MALI_COVERAGE := 0
MALI_KERNEL_TEST_API := 0
MALI_JIT_PRESSURE_LIMIT_BASE := 0
MALI_INCREMENTAL_RENDERING_JM := 0

ccflags-y += -DMALI_KBASE_BUILD -DMALI_USE_CSF=1 \
    -DMALI_CUSTOMER_RELEASE=1 -DMALI_UNIT_TEST=0 -DMALI_COVERAGE=0 \
    -DMALI_KERNEL_TEST_API=0 -DMALI_JIT_PRESSURE_LIMIT_BASE=0 \
    -DMALI_INCREMENTAL_RENDERING_JM=0 \
    -DMALI_RELEASE_NAME=$(MALI_RELEASE_NAME) \
    -I$(src) -I$(src)/include -I$(src)/include/uapi \
    -I$(src)/platform/$(MALI_PLATFORM_DIR) -I$(src)/backend/gpu \
    -I$(src)/debug
subdir-ccflags-y += $(ccflags-y)

obj-$(CONFIG_MALI_MIDGARD) += mali_kbase.o
include $(src)/platform/$(MALI_PLATFORM_DIR)/Kbuild

mali_kbase-y += \
    mali_kbase_cache_policy.o \
    mali_kbase_ccswe.o \
    mali_kbase_mem.o \
    mali_kbase_reg_track.o \
    mali_kbase_mem_migrate.o \
    mali_kbase_mem_pool_group.o \
    mali_kbase_native_mgm.o \
    mali_kbase_ctx_sched.o \
    mali_kbase_gpuprops.o \
    mali_kbase_pm.o \
    mali_kbase_config.o \
    mali_kbase_kinstr_prfcnt.o \
    mali_kbase_softjobs.o \
    mali_kbase_hw.o \
    mali_kbase_debug.o \
    mali_kbase_gpu_memory_debugfs.o \
    mali_kbase_gator_api.o \
    mali_kbase_mem_linux.o \
    mali_kbase_core_linux.o \
    mali_kbase_mem_profile_debugfs.o \
    mali_kbase_disjoint_events.o \
    mali_kbase_debug_mem_view.o \
    mali_kbase_debug_mem_zones.o \
    mali_kbase_debug_mem_allocs.o \
    mali_kbase_smc.o \
    mali_kbase_mem_pool.o \
    mali_kbase_mem_pool_debugfs.o \
    mali_kbase_debugfs_helper.o \
    mali_kbase_as_fault_debugfs.o \
    mali_kbase_regs_history_debugfs.o \
    mali_kbase_dvfs_debugfs.o \
    mali_power_gpu_frequency_trace.o \
    mali_kbase_trace_gpu_mem.o \
    mali_kbase_pbha.o

mali_kbase-$(CONFIG_DEBUG_FS) += mali_kbase_pbha_debugfs.o

mali_kbase-$(CONFIG_MALI_CINSTR_GWT) += mali_kbase_gwt.o

mali_kbase-$(CONFIG_SYNC_FILE) += \
    mali_kbase_fence_ops.o \
    mali_kbase_sync_file.o \
    mali_kbase_sync_common.o

mali_kbase-$(CONFIG_MALI_TRACE_POWER_GPU_WORK_PERIOD) += \
        mali_power_gpu_work_period_trace.o \
        mali_kbase_gpu_metrics.o

ifneq ($(CONFIG_MALI_CSF_SUPPORT),y)
    mali_kbase-y += \
        mali_kbase_jm.o \
        mali_kbase_dummy_job_wa.o \
        mali_kbase_debug_job_fault.o \
        mali_kbase_event.o \
        mali_kbase_jd.o \
        mali_kbase_jd_debugfs.o \
        mali_kbase_js.o \
        mali_kbase_js_ctx_attr.o \
        mali_kbase_kinstr_jm.o

    mali_kbase-$(CONFIG_SYNC_FILE) += \
        mali_kbase_fence_ops.o \
        mali_kbase_fence.o
endif


INCLUDE_SUBDIR = \
    $(KO_CODE_PATH)/context/Kbuild \
    $(KO_CODE_PATH)/debug/Kbuild \
    $(KO_CODE_PATH)/device/Kbuild \
    $(KO_CODE_PATH)/backend/gpu/Kbuild \
    $(KO_CODE_PATH)/mmu/Kbuild \
    $(KO_CODE_PATH)/tl/Kbuild \
    $(KO_CODE_PATH)/hwcnt/Kbuild \
    $(KO_CODE_PATH)/gpu/Kbuild \
    $(KO_CODE_PATH)/hw_access/Kbuild \
    $(KO_CODE_PATH)/thirdparty/Kbuild \
#    $(KO_CODE_PATH)/platform/$(MALI_PLATFORM_DIR)/Kbuild

ifeq ($(CONFIG_MALI_CSF_SUPPORT),y)
    INCLUDE_SUBDIR += $(KO_CODE_PATH)/csf/Kbuild
endif

ifeq ($(CONFIG_MALI_ARBITER_SUPPORT),y)
    INCLUDE_SUBDIR += $(KO_CODE_PATH)/arbiter/Kbuild
endif

ifeq ($(CONFIG_MALI_DEVFREQ),y)
    ifeq ($(CONFIG_DEVFREQ_THERMAL),y)
        INCLUDE_SUBDIR += $(KO_CODE_PATH)/ipa/Kbuild
    endif
endif

ifeq ($(KBUILD_EXTMOD),)
# in-tree
    include $(INCLUDE_SUBDIR)
else
# out-of-tree
    include $(INCLUDE_SUBDIR)
endif

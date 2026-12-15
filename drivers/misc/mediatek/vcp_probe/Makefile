# SPDX-License-Identifier: GPL-2.0
obj-m += mt6991_vcp_probe.o
obj-m += mt6991_vdec_test.o
mt6991_vdec_test-y := decode.o video.o
mt6991_vcp_probe-y := probe.o hfrp.o codec.o
ccflags-y += -I$(srctree)/drivers/iommu/arm/arm-smmu-v3

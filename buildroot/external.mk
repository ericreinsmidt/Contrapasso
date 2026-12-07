include $(sort $(wildcard $(BR2_EXTERNAL_CONTRAPASSO_PATH)/package/*/*.mk))

# The RG DS Plus device tree comes from ROCKNIX (board/rgdsplus/dts). Copied in
# before every kernel build, not once after the source is patched, so an edit
# to the DTS always reaches a rebuilt kernel (plastron learned this the hard
# way). The board is one of ROCKNIX's RK3566 family; the DTS is an RK3568 part.
define CONTRAPASSO_LINUX_ADD_DTS
	cp $(BR2_EXTERNAL_CONTRAPASSO_PATH)/board/rgdsplus/dts/* $(@D)/arch/arm64/boot/dts/rockchip/
	grep -q rk3568-anbernic-rg-ds-plus $(@D)/arch/arm64/boot/dts/rockchip/Makefile || \
		echo 'dtb-$$(CONFIG_ARCH_ROCKCHIP) += rk3568-anbernic-rg-ds-plus.dtb' >> $(@D)/arch/arm64/boot/dts/rockchip/Makefile
endef
LINUX_PRE_BUILD_HOOKS += CONTRAPASSO_LINUX_ADD_DTS

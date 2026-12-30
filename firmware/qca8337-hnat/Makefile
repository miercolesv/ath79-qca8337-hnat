# SPDX-License-Identifier: GPL-2.0-only
# The sources are put into src/ by scripts/build_release.sh
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=qca8337-hnat
PKG_RELEASE:=2
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/qca8337-hnat
  SUBMENU:=Network Devices
  TITLE:=Hardware NAT for the AR8337/QCA8337 switch
  DEPENDS:=@TARGET_ath79_generic +kmod-nft-offload
  FILES:=$(PKG_BUILD_DIR)/qca8337_hnat.ko
  AUTOLOAD:=$(call AutoLoad,99,qca8337_hnat)
endef

define KernelPackage/qca8337-hnat/description
  Lets the switch forward established IPv4 connections between LAN and WAN when
  hardware flow offloading is enabled in the firewall. Used on the TP-Link
  Archer C7 v5.
endef

define Build/Compile
	+$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,qca8337-hnat))

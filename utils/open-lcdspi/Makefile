include $(TOPDIR)/rules.mk

PKG_NAME:=open-lcdspi
PKG_VERSION:=1.1.0
PKG_RELEASE:=1

PKG_LICENSE:=GPL-2.0-or-later
PKG_MAINTAINER:=wackejohn <cao88yu@gmail.com>

include $(INCLUDE_DIR)/package.mk

define Package/open-lcdspi
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=Open-source ST7789V SPI LCD daemon for Yespeed Smart PDU
  DEPENDS:=+libubus +libubox +libuci +libblobmsg-json +kmod-spi-dev +input-support +kmod-input-evdev
endef

define Package/open-lcdspi/description
  Lightweight native C daemon driving the ST7789V 240x320 SPI TFT LCD
  and front-panel buttons on Yespeed YS-NT6835 Smart PDUs, displaying
  live power/metering/sensor data from open-pdud over ubus.
endef

define Package/open-lcdspi/conffiles
/etc/config/open_lcdspi
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(MAKE) -C $(PKG_BUILD_DIR) \
		CC="$(TARGET_CC)" \
		CFLAGS="$(TARGET_CFLAGS) $(TARGET_CPPFLAGS)" \
		LDFLAGS="$(TARGET_LDFLAGS)"
endef

define Package/open-lcdspi/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/open-lcdspi $(1)/usr/sbin/open-lcdspi
	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/open_lcdspi.config $(1)/etc/config/open_lcdspi
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/open-lcdspi.init $(1)/etc/init.d/open-lcdspi
endef

$(eval $(call BuildPackage,open-lcdspi))

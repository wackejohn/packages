include $(TOPDIR)/rules.mk

PKG_NAME:=open-pdud
PKG_VERSION:=1.1.0
PKG_RELEASE:=1

PKG_LICENSE:=GPL-2.0-or-later
PKG_MAINTAINER:=wackejohn <cao88yu@gmail.com>

include $(INCLUDE_DIR)/package.mk

define Package/open-pdud
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=Open-source Modbus RTU daemon for Yespeed Smart PDU
  DEPENDS:=+libmodbus +libubus +libubox +libuci +libblobmsg-json +libpthread
endef

define Package/open-pdud/description
  Native open-source ubus daemon for Yespeed YS-NT6835 (and compatible)
  smart PDUs with scheduling, ping watchdog, threshold triggers, device
  groups, history sampling, external Modbus TCP slave, MQTT/HA bridge,
  Webhook notifications, and SNMP integration.
endef

define Package/open-pdud/conffiles
/etc/config/open_pdu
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

define Package/open-pdud/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/open-pdud $(1)/usr/sbin/open-pdud
	$(INSTALL_DIR) $(1)/usr/libexec
	$(INSTALL_BIN) ./files/open-pdu-notify $(1)/usr/libexec/open-pdu-notify
	$(INSTALL_BIN) ./files/open-pdu-mqtt $(1)/usr/libexec/open-pdu-mqtt
	$(INSTALL_BIN) ./files/open-pdu-snmp $(1)/usr/libexec/open-pdu-snmp
	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/open_pdu.config $(1)/etc/config/open_pdu
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/open-pdud.init $(1)/etc/init.d/open-pdud
	$(INSTALL_BIN) ./files/open-pdu-mqtt.init $(1)/etc/init.d/open-pdu-mqtt
endef

$(eval $(call BuildPackage,open-pdud))

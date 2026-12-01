################################################################################
#
# romtech-nursecall
#
################################################################################

ROMTECH_NURSECALL_VERSION = 1.0
ROMTECH_NURSECALL_SITE = $(ROMTECH_NURSECALL_PKGDIR)/src
ROMTECH_NURSECALL_SITE_METHOD = local
ROMTECH_NURSECALL_LICENSE = BSD-3-Clause (webrtc, speexdsp), Public Domain (libg722)
ROMTECH_NURSECALL_LICENSE_FILES = third_party/webrtc/COPYING third_party/speexdsp/COPYING third_party/libg722/LICENSE

ROMTECH_NURSECALL_AP_PSK = $(call qstrip,$(BR2_PACKAGE_ROMTECH_NURSECALL_AP_PSK))

define ROMTECH_NURSECALL_BUILD_CMDS
	$(MAKE) $(TARGET_CONFIGURE_OPTS) -C $(@D) sip_call
endef

define ROMTECH_NURSECALL_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/sip_call $(TARGET_DIR)/usr/bin/sip_call
	$(INSTALL) -D -m 0755 $(ROMTECH_NURSECALL_PKGDIR)/files/aec3d $(TARGET_DIR)/usr/bin/aec3d
	$(INSTALL) -D -m 0755 $(ROMTECH_NURSECALL_PKGDIR)/files/nursecall-run $(TARGET_DIR)/usr/sbin/nursecall-run
	$(INSTALL) -D -m 0755 $(ROMTECH_NURSECALL_PKGDIR)/files/nc-wifiwatch $(TARGET_DIR)/usr/sbin/nc-wifiwatch
	$(INSTALL) -D -m 0755 $(ROMTECH_NURSECALL_PKGDIR)/files/nc-button $(TARGET_DIR)/usr/sbin/nc-button
	$(INSTALL) -D -m 0755 $(ROMTECH_NURSECALL_PKGDIR)/files/nc-btnscan $(TARGET_DIR)/usr/sbin/nc-btnscan
	$(INSTALL) -D -m 0755 $(ROMTECH_NURSECALL_PKGDIR)/files/S14nc-buttonpull $(TARGET_DIR)/etc/init.d/S14nc-buttonpull
	$(INSTALL) -D -m 0755 $(ROMTECH_NURSECALL_PKGDIR)/files/S95nursecall $(TARGET_DIR)/etc/init.d/S95nursecall
	$(INSTALL) -D -m 0755 $(ROMTECH_NURSECALL_PKGDIR)/files/S97nc-io $(TARGET_DIR)/etc/init.d/S97nc-io
	$(INSTALL) -D -m 0755 $(ROMTECH_NURSECALL_PKGDIR)/files/nc-io $(TARGET_DIR)/usr/sbin/nc-io
	$(INSTALL) -D -m 0755 $(ROMTECH_NURSECALL_PKGDIR)/files/nc-mqtt $(TARGET_DIR)/usr/sbin/nc-mqtt
	$(INSTALL) -D -m 0644 $(ROMTECH_NURSECALL_PKGDIR)/files/sounds/emergency.wav $(TARGET_DIR)/usr/share/nursecall/emergency.wav
	$(INSTALL) -D -m 0644 $(ROMTECH_NURSECALL_PKGDIR)/files/sounds/infus.wav $(TARGET_DIR)/usr/share/nursecall/infus.wav
	$(INSTALL) -D -m 0644 $(ROMTECH_NURSECALL_PKGDIR)/files/sounds/respond.wav $(TARGET_DIR)/usr/share/nursecall/respond.wav
	$(INSTALL) -D -m 0644 $(ROMTECH_NURSECALL_PKGDIR)/files/sounds/startup.wav $(TARGET_DIR)/usr/share/nursecall/startup.wav
	$(INSTALL) -D -m 0644 $(ROMTECH_NURSECALL_PKGDIR)/files/sounds/busy.wav $(TARGET_DIR)/usr/share/nursecall/busy.wav
	$(INSTALL) -D -m 0755 $(ROMTECH_NURSECALL_PKGDIR)/files/S96nc-wifiwatch $(TARGET_DIR)/etc/init.d/S96nc-wifiwatch
endef

# Runs after every package and the rootfs overlays: replaces the Thingino web UI
# and captive portal pages, and adapts the Wi-Fi portal and button mappings.
define ROMTECH_NURSECALL_ROOTFS_FIXUP
	sh $(ROMTECH_NURSECALL_PKGDIR)/rootfs-fixup.sh $(TARGET_DIR) \
		$(ROMTECH_NURSECALL_PKGDIR)/files "$(ROMTECH_NURSECALL_AP_PSK)"
endef

ifeq ($(BR2_PACKAGE_ROMTECH_NURSECALL),y)
ROOTFS_PRE_CMD_HOOKS += ROMTECH_NURSECALL_ROOTFS_FIXUP
endif

$(eval $(generic-package))

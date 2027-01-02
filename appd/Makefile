NAME := appd
include ../common.mk

WARNINGS := $(CHECKED)
SECURITY := $(ROOT)/userspace/security/selinux
LOGGER := $(DAEMONS_BUILD)/logger/libopenwave-logger.a
CPPFLAGS_$(NAME) = -I$(SECURITY) -I$(DAEMONS_DIR)/logger/include $(GLIB_CFLAGS) $(call QT_CFLAGS,Core Gui) -fPIC
SOURCES := main.c registry.c process.c background.c dbus.c session.c identity.c isolation.c storage.c user-folders.c namespace.c manifest.cpp services.cpp seccomp.c webapps.cpp uninstall.cpp uninstall-storage.c android.cpp android-cache.c deploy.cpp defaults.c file-types.cpp app-details.cpp file-delivery.c desktop.c mimeapps.c desktop-registry.c preferences.c android-support.c trace.c trash.c app-storage.c user-entries.c
PROGRAMS := $(OUT)/appd $(OUT)/openwave-namespace-keeper $(OUT)/openwave-launch

all: $(PROGRAMS)

$(OUT)/appd: $(call objects,$(SOURCES)) $(OUT)/OpenWaveSELinux.o $(LOGGER)
	$(CXX) $(filter %.o,$^) -o $@ $(RPATH) -lQt6Gui -lopenwave-identity $(LOGGER) $(GLIB_LIBS) -ldl -lGLESv2 -lEGL -lQt6Core -lopenwave-xml -lselinux

$(OUT)/OpenWaveSELinux.o: $(SECURITY)/OpenWaveSELinux.c Makefile $(DAEMONS_DIR)/common.mk
	@mkdir -p $(@D)
	$(CC) -I$(SECURITY) $(OPTIMIZE) $(STRICT) -MMD -MP -c $< -o $@

$(LOGGER): FORCE
	$(MAKE) -C $(DAEMONS_DIR)/logger DAEMONS_BUILD="$(DAEMONS_BUILD)" $(LOGGER)

$(OUT)/namespace-keeper.o: CPPFLAGS_$(NAME) =
$(OUT)/namespace-keeper.o: WARNINGS :=
$(OUT)/openwave-namespace-keeper: $(OUT)/namespace-keeper.o
	$(CC) $^ -o $@

$(OUT)/launch.o: CPPFLAGS_$(NAME) = -isystem $(SYSROOT)/usr/include/OpenWave $(call QT_CFLAGS,Core Network) -fPIC
$(OUT)/launch.o: WARNINGS :=
$(OUT)/openwave-launch: $(OUT)/launch.o
	$(CXX) $^ -o $@ $(RPATH) -lopenwave-applications -lQt6Network -lQt6Core

install: all
	$(PROGRAM) $(OUT)/appd $(SERVICES)/com.openwave.appd/bin/appd
	$(PROGRAM) $(OUT)/openwave-namespace-keeper $(SERVICES)/com.openwave.appd/bin/openwave-namespace-keeper
	$(PROGRAM) $(OUT)/openwave-launch $(SERVICES)/openwave-launch
	$(DATA) $(ROOT)/config/appd/appd.conf $(DESTDIR)/etc/openwave/appd.conf
	$(DATA) $(DBUS_CONFIG)/org.openwave.Applications.conf $(DBUS_SYSTEM)/org.openwave.Applications.conf
	$(DATA) com.openwave.appd.service $(SYSTEMD_SYSTEM)/com.openwave.appd.service
	$(DATA) com.openwave.appd.preset $(DESTDIR)/usr/lib/systemd/system-preset/50-com.openwave.appd.preset
	$(DATA) com.openwave.appd.tmpfiles $(DESTDIR)/usr/lib/tmpfiles.d/com.openwave.appd.conf

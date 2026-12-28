NAME := connectivityd
include ../common.mk

WARNINGS := $(CHECKED)
CPPFLAGS_$(NAME) := -I$(SYSROOT)/usr/include/libnm $(GLIB_CFLAGS)

all: $(OUT)/connectivityd

$(OUT)/connectivityd: $(call objects,main.c service.c dbus.c network_manager.c hostname.c wifi.c ethernet.c wifi_profiles.c wifi_operations.c bluetooth.c cellular.c telephony.c mobile_data.c bluetooth_agent.c)
	$(CC) $^ -o $@ $(RPATH) -lopenwave-half -lopenwave-identity -lnm $(GLIB_LIBS) -lopenwave-xml

install: all
	$(PROGRAM) $(OUT)/connectivityd $(SERVICES)/connectivityd
	$(DATA) $(DBUS_CONFIG)/org.openwave.Connectivity.conf $(DBUS_SYSTEM)/org.openwave.Connectivity.conf
	$(DATA) connectivityd.service $(SYSTEMD_SYSTEM)/connectivityd.service
	mkdir -p $(SYSTEMD_SYSTEM)/multi-user.target.wants
	ln -sfn ../connectivityd.service $(SYSTEMD_SYSTEM)/multi-user.target.wants/connectivityd.service

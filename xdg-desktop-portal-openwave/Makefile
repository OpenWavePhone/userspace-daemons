NAME := xdg-desktop-portal-openwave
include ../common.mk

WARNINGS := $(STRICT)
CPPFLAGS_$(NAME) := $(GLIB_CFLAGS) $(call QT_CFLAGS,Core) -fPIC
PORTAL := $(ROOT)/config/portal

all: $(OUT)/xdg-desktop-portal-openwave

$(OUT)/xdg-desktop-portal-openwave: $(call objects,main.cpp SettingsPortal.cpp)
	$(CXX) $^ -o $@ $(RPATH) -lQt6Core -lopenwave-xml $(GLIB_LIBS)

install: all
	$(PROGRAM) $(OUT)/xdg-desktop-portal-openwave $(SERVICES)/xdg-desktop-portal-openwave
	$(DATA) $(PORTAL)/org.freedesktop.impl.portal.desktop.openwave.service $(DBUS_SESSION)/org.freedesktop.impl.portal.desktop.openwave.service
	$(DATA) openwave.portal $(DESTDIR)/usr/share/xdg-desktop-portal/portals/openwave.portal
	$(DATA) $(PORTAL)/openwave-portals.conf $(DESTDIR)/usr/share/xdg-desktop-portal/openwave-portals.conf

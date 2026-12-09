NAME := permissiond
include ../common.mk

WARNINGS := -Wall -Wextra
CPPFLAGS_$(NAME) := $(call QT_CFLAGS,Core) $(GLIB_CFLAGS) -fPIC
SOURCES := main.cpp PermissionService.cpp PolicyStore.cpp LifecycleBridge.cpp PermissionRegistry.cpp

all: $(OUT)/permissiond

$(OUT)/permissiond: $(call objects,$(SOURCES))
	$(CXX) $^ -o $@ $(RPATH) -lQt6Core -lopenwave-identity -lopenwave-xml $(GLIB_LIBS)

install: all
	$(PROGRAM) $(OUT)/permissiond $(SERVICES)/permissiond
	$(DATA) $(DBUS_CONFIG)/org.openwave.Permissions.conf $(DBUS_SYSTEM)/org.openwave.Permissions.conf
	$(DATA) permissiond.service $(SYSTEMD_SYSTEM)/permissiond.service
	mkdir -p $(SYSTEMD_SYSTEM)/multi-user.target.wants
	ln -sfn ../permissiond.service $(SYSTEMD_SYSTEM)/multi-user.target.wants/permissiond.service

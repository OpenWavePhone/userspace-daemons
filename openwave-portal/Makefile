NAME := openwave-portal
include ../common.mk

WARNINGS := $(CHECKED)
CPPFLAGS_$(NAME) := $(GLIB_CFLAGS)

all: $(OUT)/openwave-portal

$(OUT)/openwave-portal: $(call objects,main.c)
	$(CC) $^ -o $@ $(RPATH) -lopenwave-identity $(GLIB_LIBS) -lopenwave-xml

install: all
	$(PROGRAM) $(OUT)/openwave-portal $(SERVICES)/openwave-portal
	$(DATA) $(DBUS_CONFIG)/org.openwave.portal.conf $(DBUS_SYSTEM)/org.openwave.portal.conf
	$(DATA) openwave-portal.service $(SYSTEMD_USER)/openwave-portal.service
	mkdir -p $(SYSTEMD_USER)/default.target.wants
	ln -sfn ../openwave-portal.service $(SYSTEMD_USER)/default.target.wants/openwave-portal.service

NAME := camerad
include ../common.mk

WARNINGS := $(STRICT)
CPPFLAGS_$(NAME) := $(GLIB_CFLAGS) -isystem $(SYSROOT)/usr/include/gio-unix-2.0

all: $(OUT)/camerad

$(OUT)/camerad: $(call objects,main.c device.c choose.c picture.c album.c)
	$(CC) $^ -o $@ $(RPATH) -lopenwave-identity -lopenwave-xml -ljpeg -lm $(GLIB_LIBS)

install: all
	$(PROGRAM) $(OUT)/camerad $(SERVICES)/camerad
	$(DATA) $(DBUS_CONFIG)/org.openwave.Camera.conf $(DBUS_SYSTEM)/org.openwave.Camera.conf
	$(DATA) org.openwave.camera.json $(DESTDIR)/etc/openwave/permissions.d/org.openwave.camera.json
	$(DATA) camerad.identity $(DESTDIR)/etc/openwave/identity.d/camerad.identity
	$(DATA) camerad.service $(SYSTEMD_SYSTEM)/camerad.service
	mkdir -p $(SYSTEMD_SYSTEM)/multi-user.target.wants
	ln -sfn ../camerad.service $(SYSTEMD_SYSTEM)/multi-user.target.wants/camerad.service

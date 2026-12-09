NAME := wallpaperagentd
include ../common.mk

WARNINGS := $(CHECKED)
CPPFLAGS_$(NAME) := $(GLIB_CFLAGS) -isystem $(SYSROOT)/usr/include/libpng16

all: $(OUT)/wallpaperagentd

$(OUT)/wallpaperagentd: $(call objects,main.c)
	$(CC) $^ -o $@ $(RPATH) -lopenwave-identity $(GLIB_LIBS) -lpng16 -ljpeg -lm -lopenwave-xml -lz

install: all
	$(PROGRAM) $(OUT)/wallpaperagentd $(SERVICES)/wallpaperagentd
	$(DATA) $(DBUS_CONFIG)/org.openwave.Wallpaper.conf $(DBUS_SYSTEM)/org.openwave.Wallpaper.conf
	$(DATA) wallpaperagentd.service $(SYSTEMD_USER)/wallpaperagentd.service
	mkdir -p $(SYSTEMD_USER)/default.target.wants
	ln -sfn ../wallpaperagentd.service $(SYSTEMD_USER)/default.target.wants/wallpaperagentd.service

NAME := audiod
include ../common.mk

WARNINGS := $(CHECKED)
CPPFLAGS_$(NAME) := -I$(SYSROOT)/usr/include/wireplumber-0.5 -I$(SYSROOT)/usr/include/pipewire-0.3 -I$(SYSROOT)/usr/include/spa-0.2 $(GLIB_CFLAGS)

all: $(OUT)/audiod

$(OUT)/audiod: $(call objects,main.c sounds.c ringtones.c clip.c)
	$(CC) $^ -o $@ $(RPATH) -lopenwave-xml -lopenwave-identity -lwireplumber-0.5 -lpipewire-0.3 $(GLIB_LIBS)

install: all
	$(PROGRAM) $(OUT)/audiod $(SERVICES)/audiod
	$(DATA) $(DBUS_CONFIG)/org.openwave.Audio.conf $(DBUS_SYSTEM)/org.openwave.Audio.conf
	$(DATA) audiod.service $(SYSTEMD_SYSTEM)/audiod.service
	mkdir -p $(SYSTEMD_SYSTEM)/multi-user.target.wants
	ln -sfn ../audiod.service $(SYSTEMD_SYSTEM)/multi-user.target.wants/audiod.service

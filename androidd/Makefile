NAME := androidd
include ../common.mk

WARNINGS := $(STRICT)
CPPFLAGS_$(NAME) := -I$(SYSROOT)/usr/include/glib-2.0 -I$(SYSROOT)/usr/lib64/glib-2.0/include

all: $(OUT)/openwave-android-agent

$(OUT)/openwave-android-agent: $(call objects,androidd.c) $(OUT)/uninstall-storage.o
	$(CC) $^ -o $@ $(RPATH) $(GLIB_LIBS)

$(OUT)/uninstall-storage.o: ../appd/uninstall-storage.c Makefile $(DAEMONS_DIR)/common.mk
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS_$(NAME)) $(OPTIMIZE) $(WARNINGS) -MMD -MP -c $< -o $@

install: all
	$(PROGRAM) $(OUT)/openwave-android-agent $(DESTDIR)/usr/libexec/openwave-android-agent
	$(PROGRAM) openwave-android-start $(DESTDIR)/usr/libexec/openwave-android-start
	$(DATA) $(DBUS_CONFIG)/org.openwave.Android.conf $(DBUS_SYSTEM)/org.openwave.Android.conf
	$(DATA) openwave-android.service $(SYSTEMD_SYSTEM)/openwave-android.service
	mkdir -p $(SYSTEMD_SYSTEM)/multi-user.target.wants
	ln -sfn ../openwave-android.service $(SYSTEMD_SYSTEM)/multi-user.target.wants/openwave-android.service
	$(DATA) assets/icon.svg $(DESTDIR)/usr/share/openwave-android/icon.svg

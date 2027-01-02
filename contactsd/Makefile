NAME := contactsd
include ../common.mk

WARNINGS := $(STRICT)
CPPFLAGS_$(NAME) := -std=c++20 -DQT_NO_KEYWORDS $(GLIB_CFLAGS) -isystem $(SYSROOT)/usr/include/gio-unix-2.0 \
    -isystem $(SYSROOT)/usr/include/qtcontacts-sqlite-qt6-extensions $(call QT_CFLAGS,Core Contacts Versit)

all: $(OUT)/contactsd

$(OUT)/contactsd: $(call objects,main.cpp store.cpp card.cpp number.cpp)
	$(CXX) $^ -o $@ $(RPATH) -lopenwave-identity -lopenwave-xml -lQt6Versit -lQt6Contacts -lQt6Core $(GLIB_LIBS)

install: all
	$(PROGRAM) $(OUT)/contactsd $(SERVICES)/contactsd
	$(DATA) $(DBUS_CONFIG)/org.openwave.Contacts.conf $(DBUS_SYSTEM)/org.openwave.Contacts.conf
	$(DATA) org.openwave.contacts.read.json $(DESTDIR)/etc/openwave/permissions.d/org.openwave.contacts.read.json
	$(DATA) org.openwave.contacts.write.json $(DESTDIR)/etc/openwave/permissions.d/org.openwave.contacts.write.json
	$(DATA) contactsd.identity $(DESTDIR)/etc/openwave/identity.d/contactsd.identity
	$(DATA) contactsd.tmpfiles $(DESTDIR)/usr/lib/tmpfiles.d/contactsd.conf
	$(DATA) contactsd.service $(SYSTEMD_SYSTEM)/contactsd.service
	mkdir -p $(SYSTEMD_SYSTEM)/multi-user.target.wants
	ln -sfn ../contactsd.service $(SYSTEMD_SYSTEM)/multi-user.target.wants/contactsd.service

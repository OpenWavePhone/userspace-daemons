NAME := powerd
include ../common.mk

WARNINGS := $(STRICT)
CPPFLAGS_$(NAME) := $(GLIB_CFLAGS)

all: $(OUT)/powerd

$(OUT)/powerd: $(call objects,main.c)
	$(CC) $^ -o $@ $(RPATH) -lopenwave-identity -lopenwave-xml $(GLIB_LIBS)

install: all
	$(PROGRAM) $(OUT)/powerd $(SERVICES)/powerd
	$(DATA) $(DBUS_CONFIG)/org.openwave.Power.conf $(DBUS_SYSTEM)/org.openwave.Power.conf
	$(DATA) powerd.service $(SYSTEMD_SYSTEM)/powerd.service
	mkdir -p $(SYSTEMD_SYSTEM)/multi-user.target.wants
	ln -sfn ../powerd.service $(SYSTEMD_SYSTEM)/multi-user.target.wants/powerd.service

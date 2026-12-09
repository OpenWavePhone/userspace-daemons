NAME := timed
include ../common.mk

WARNINGS := $(CHECKED)
CPPFLAGS_$(NAME) := $(GLIB_CFLAGS)

all: $(OUT)/timed

$(OUT)/timed: $(call objects,main.c)
	$(CC) $^ -o $@ $(RPATH) -lopenwave-xml $(GLIB_LIBS)

install: all
	$(PROGRAM) $(OUT)/timed $(SERVICES)/timed
	$(DATA) $(DBUS_CONFIG)/org.openwave.Time.conf $(DBUS_SYSTEM)/org.openwave.Time.conf
	$(DATA) timed.service $(SYSTEMD_SYSTEM)/timed.service
	mkdir -p $(SYSTEMD_SYSTEM)/multi-user.target.wants
	ln -sfn ../timed.service $(SYSTEMD_SYSTEM)/multi-user.target.wants/timed.service

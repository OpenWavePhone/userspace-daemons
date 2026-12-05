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

NAME := promptd
include ../common.mk

WARNINGS := $(CHECKED)
CPPFLAGS_$(NAME) := $(GLIB_CFLAGS)

all: $(OUT)/promptd

$(OUT)/promptd: $(call objects,main.c)
	$(CC) $^ -o $@ $(RPATH) -lopenwave-identity $(GLIB_LIBS) -lopenwave-xml

install: all
	$(PROGRAM) $(OUT)/promptd $(SERVICES)/promptd
	$(DATA) $(DBUS_CONFIG)/org.openwave.Prompt.service $(DBUS_SESSION)/org.openwave.Prompt.service

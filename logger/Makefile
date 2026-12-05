NAME := logger
include ../common.mk

WARNINGS := $(STRICT)
CPPFLAGS_$(NAME) := -I. -Iinclude
PROGRAMS := $(OUT)/loggerd $(OUT)/loggerctl $(OUT)/diagbridge
LOGGER := $(OUT)/libopenwave-logger.a
RECORD := $(OUT)/libopenwave-logger-record.a

all: $(PROGRAMS) $(LOGGER)

$(OUT)/liblogger.o: CPPFLAGS_$(NAME) += -fPIC
$(OUT)/diagbridge.o: CPPFLAGS_$(NAME) += -isystem $(SYSROOT)/usr/include/dbus-1.0 -isystem $(SYSROOT)/usr/lib64/dbus-1.0/include

$(LOGGER): $(call objects,liblogger.c)
	rm -f $@
	$(AR) rcs $@ $^

$(RECORD): $(call objects,record.c query.c)
	rm -f $@
	$(AR) rcs $@ $^

$(OUT)/loggerd: $(call objects,loggerd.c) $(RECORD) $(LOGGER)
	$(CC) $^ -o $@

$(OUT)/loggerctl: $(call objects,loggerctl.c) $(RECORD)
	$(CC) $^ -o $@

$(OUT)/diagbridge: $(call objects,diagbridge.c) $(RECORD)
	$(CC) $^ -o $@ -ldbus-1

install: all
	$(PROGRAM) $(OUT)/loggerd $(SERVICES)/loggerd
	$(PROGRAM) $(OUT)/loggerctl $(SERVICES)/loggerctl
	$(PROGRAM) $(OUT)/diagbridge $(SERVICES)/diagbridge
	install -d -m 0700 $(DESTDIR)/var/log/openwave

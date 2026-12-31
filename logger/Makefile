NAME := logger
include ../common.mk

WARNINGS := $(STRICT)
CPPFLAGS_$(NAME) := -I. -Iinclude
PROGRAMS := $(OUT)/loggerd $(OUT)/loggerctl $(OUT)/diagbridge $(OUT)/diagshell $(OUT)/halfctl
SHELL_ROOT := $(DESTDIR)/usr/share/openwave/diagshell
LOGGER := $(OUT)/libopenwave-logger.a
RECORD := $(OUT)/libopenwave-logger-record.a

all: $(PROGRAMS) $(LOGGER)

$(OUT)/liblogger.o: CPPFLAGS_$(NAME) += -fPIC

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

$(OUT)/diagbridge: $(call objects,diagbridge.c)
	$(CC) $^ -o $@

$(OUT)/diagshell: $(call objects,diagshell.c)
	$(CC) $^ -o $@

$(OUT)/halfctl: $(call objects,halfctl.c)
	$(CC) $^ -o $@

ifeq ($(firstword $(subst -, ,$(TRIPLE))),aarch64)
LOADER := /lib/ld-linux-aarch64.so.1
else
LOADER := /lib64/ld-linux-x86-64.so.2
endif

install: all
	$(PROGRAM) $(OUT)/loggerd $(SERVICES)/loggerd
	$(PROGRAM) $(OUT)/loggerctl $(SERVICES)/loggerctl
	$(PROGRAM) $(OUT)/diagbridge $(SERVICES)/diagbridge
	install -d -m 0700 $(DESTDIR)/var/log/openwave
	$(DATA) loggerd.service $(SYSTEMD_SYSTEM)/loggerd.service
	mkdir -p $(SYSTEMD_SYSTEM)/multi-user.target.wants
	ln -sfn ../loggerd.service $(SYSTEMD_SYSTEM)/multi-user.target.wants/loggerd.service
	$(DATA) loggerd.tmpfiles.conf $(DESTDIR)/usr/lib/tmpfiles.d/openwave-logger.conf
	$(DATA) diagbridge.service $(SYSTEMD_SYSTEM)/diagbridge.service
	mkdir -p $(SYSTEMD_SYSTEM)/multi-user.target.wants
	ln -sfn ../diagbridge.service $(SYSTEMD_SYSTEM)/multi-user.target.wants/diagbridge.service
	$(DATA) diagshell.socket $(SYSTEMD_SYSTEM)/diagshell.socket
	$(DATA) diagshell@.service $(SYSTEMD_SYSTEM)/diagshell@.service
	sed -i "s|/lib64/ld-linux-x86-64.so.2|$(LOADER)|" $(SYSTEMD_SYSTEM)/diagshell@.service
	mkdir -p $(SYSTEMD_SYSTEM)/sockets.target.wants
	ln -sfn ../diagshell.socket $(SYSTEMD_SYSTEM)/sockets.target.wants/diagshell.socket
	install -d -m 0755 $(addprefix $(SHELL_ROOT)/,bin dev etc lib64 proc run sys tmp var/log/openwave var/tmp)
	$(PROGRAM) $(OUT)/diagshell $(SHELL_ROOT)/bin/diagshell
	$(PROGRAM) $(OUT)/loggerctl $(SHELL_ROOT)/bin/loggerctl
	$(PROGRAM) $(OUT)/halfctl $(SHELL_ROOT)/bin/halfctl
	$(DATA) diagshell.passwd $(SHELL_ROOT)/etc/passwd
	install -d -m 0755 $(dir $(SHELL_ROOT)$(LOADER))
	touch $(SHELL_ROOT)$(LOADER) $(addprefix $(SHELL_ROOT)/lib64/,libc.so.6 libm.so.6) $(SHELL_ROOT)/var/half.sock
	for applet in $$(cat diagshell.applets); do ln -sfn busybox $(SHELL_ROOT)/bin/$$applet; done

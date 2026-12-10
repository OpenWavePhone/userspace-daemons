NAME := identityd
include ../common.mk

WARNINGS := $(STRICT)

all: $(OUT)/openwave-identityd $(OUT)/register-service-identity

$(OUT)/openwave-identityd: $(call objects,identityd.c services.c)
	$(CC) $^ -o $@

$(OUT)/register-service-identity: $(call objects,register-service-identity.c services.c)
	$(CC) $^ -o $@

install: all
	$(PROGRAM) $(OUT)/openwave-identityd $(SERVICES)/openwave-identityd
	$(PROGRAM) $(OUT)/register-service-identity $(SERVICES)/openwave-register-service-identity
	$(DATA) openwave-identityd.socket $(SYSTEMD_SYSTEM)/openwave-identityd.socket
	$(DATA) openwave-identityd.service $(SYSTEMD_SYSTEM)/openwave-identityd.service
	$(DATA) openwave-identityd.preset $(DESTDIR)/usr/lib/systemd/system-preset/50-openwave-identityd.preset

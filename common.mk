DAEMONS_DIR := $(patsubst %/,%,$(dir $(lastword $(MAKEFILE_LIST))))
ROOT := $(abspath $(DAEMONS_DIR)/../..)
SDK := $(OPENWAVE_SDK)
TRIPLE := $(OPENWAVE_TARGET_TRIPLE)
SYSROOT := $(OPENWAVE_SYSROOT)

ifeq ($(and $(SDK),$(TRIPLE),$(SYSROOT)),)
$(error Run "source env.sh --build" first)
endif

DAEMONS_BUILD ?= $(ROOT)/out/daemons-$(TRIPLE)
OUT := $(DAEMONS_BUILD)/$(NAME)
DBUS_CONFIG := $(ROOT)/config/dbus

CC := $(SDK)/bin/clang --target=$(TRIPLE) --sysroot=$(SYSROOT)
CXX := $(SDK)/bin/clang++ --target=$(TRIPLE) --sysroot=$(SYSROOT)
AR := $(SDK)/bin/llvm-ar
OPTIMIZE ?= -O3 -DNDEBUG
RPATH := -Wl,-rpath,/usr/lib64:/usr/lib

STRICT := -Wall -Wextra -Werror
CHECKED := -Wall -Wextra -Werror=implicit-function-declaration

GLIB_CFLAGS := -isystem $(SYSROOT)/usr/include/glib-2.0 -isystem $(SYSROOT)/usr/lib64/glib-2.0/include
GLIB_LIBS := -lgio-2.0 -lgobject-2.0 -lglib-2.0
QT_CFLAGS = -DQT_NO_DEBUG -isystem $(SYSROOT)/usr/mkspecs/linux-clang $(foreach m,$(1),-DQT_$(shell echo $(m) | tr a-z A-Z)_LIB -isystem $(SYSROOT)/usr/include/Qt$(m))

SERVICES := $(DESTDIR)/System/Services
DBUS_SYSTEM := $(DESTDIR)/usr/share/dbus-1/system.d
DBUS_SESSION := $(DESTDIR)/usr/share/dbus-1/services
PROGRAM := install -D -m 0755
DATA := install -D -m 0644
SYSTEMD_SYSTEM := $(DESTDIR)/usr/lib/systemd/system
SYSTEMD_USER := $(DESTDIR)/usr/lib/systemd/user

objects = $(addprefix $(OUT)/,$(addsuffix .o,$(basename $(1))))

.PHONY: all install clean FORCE
all:

$(OUT)/%.o: %.c Makefile $(DAEMONS_DIR)/common.mk
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS_$(NAME)) $(OPTIMIZE) $(WARNINGS) -MMD -MP -c $< -o $@

$(OUT)/%.o: %.cpp Makefile $(DAEMONS_DIR)/common.mk
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS_$(NAME)) $(OPTIMIZE) $(WARNINGS) -MMD -MP -c $< -o $@

clean:
	rm -rf -- "$(OUT)"

FORCE:

-include $(wildcard $(OUT)/*.d $(OUT)/*/*.d)

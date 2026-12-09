DAEMONS := identityd logger androidd appd audiod connectivityd openwave-portal permissiond powerd promptd timed wallpaperagentd xdg-desktop-portal-openwave

.PHONY: all install clean $(DAEMONS)

all: $(DAEMONS)

$(DAEMONS):
	$(MAKE) -C $@

appd: logger

install: all
	@set -e; for daemon in $(DAEMONS); do $(MAKE) -C $$daemon install; done

clean:
	@set -e; for daemon in $(DAEMONS); do $(MAKE) -C $$daemon clean; done

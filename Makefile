DAEMONS := logger androidd audiod camerad connectivityd contactsd openwave-portal powerd timed wallpaperagentd xdg-desktop-portal-openwave

.PHONY: all install clean $(DAEMONS)

all: $(DAEMONS)

$(DAEMONS):
	$(MAKE) -C $@


install: all
	@set -e; for daemon in $(DAEMONS); do $(MAKE) -C $$daemon install; done

clean:
	@set -e; for daemon in $(DAEMONS); do $(MAKE) -C $$daemon clean; done

CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -std=c11
PREFIX ?= /usr/local
UNITDIR ?= $(HOME)/.config/systemd/user

zd: zd.c
	$(CC) $(CFLAGS) -o $@ $<

# PREFIX: /usr/local by default; on Termux the environment already sets PREFIX (no sudo needed)
install: zd
	install -Dm755 zd $(DESTDIR)$(PREFIX)/bin/zd
	ln -sf zd $(DESTDIR)$(PREFIX)/bin/zakomi-dlp
	@[ -f $(DESTDIR)/etc/zd.conf ] || install -Dm644 zd.conf.example $(DESTDIR)/etc/zd.conf 2>/dev/null \
	  || echo "note: /etc/zd.conf not installed - use ~/.config/zd/zd.conf for settings"
	@echo "installed: zd (also: zakomi-dlp)"

# background worker as a systemd USER service (run as your normal user, not root)
install-user:
	@[ "$$(id -u)" != 0 ] || { echo "run 'make install-user' as your normal user, not root"; exit 1; }
	mkdir -p $(UNITDIR)
	sed 's|/usr/local/bin/zd|$(PREFIX)/bin/zd|' zd-worker.service > $(UNITDIR)/zd-worker.service
	systemctl --user daemon-reload
	systemctl --user enable zd-worker.service
	@echo "worker installed. Optional: sudo loginctl enable-linger $$USER"

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/zd $(DESTDIR)$(PREFIX)/bin/zakomi-dlp

uninstall-user:
	-systemctl --user disable --now zd-worker.service
	rm -f $(UNITDIR)/zd-worker.service
	systemctl --user daemon-reload

clean:
	rm -f zd

.PHONY: install install-user uninstall uninstall-user clean

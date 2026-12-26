PREFIX ?= $(HOME)/.local
CFLAGS ?= -O2 -Wall -Wextra

iview: iview.c
	$(CC) $(CFLAGS) $$(pkg-config --cflags gtk4) -o $@ $< $$(pkg-config --libs gtk4) -lm $(LDFLAGS)

install: iview
	install -Dm755 iview $(DESTDIR)$(PREFIX)/bin/iview
	install -Dm644 iview.desktop $(DESTDIR)$(PREFIX)/share/applications/iview.desktop
	install -Dm644 iview.png $(DESTDIR)$(PREFIX)/share/icons/hicolor/512x512/apps/iview.png

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/iview $(DESTDIR)$(PREFIX)/share/applications/iview.desktop \
		$(DESTDIR)$(PREFIX)/share/icons/hicolor/512x512/apps/iview.png

clean:
	rm -f iview

.PHONY: install uninstall clean

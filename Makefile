PREFIX ?= $(HOME)/.local
CFLAGS ?= -O2 -Wall -Wextra

iview: iview.c
	$(CC) $(CFLAGS) $$(pkg-config --cflags gtk4) -o $@ $< $$(pkg-config --libs gtk4) -lm $(LDFLAGS)

install: iview
	install -Dm755 iview $(DESTDIR)$(PREFIX)/bin/iview
	install -Dm644 iview.desktop $(DESTDIR)$(PREFIX)/share/applications/iview.desktop

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/iview $(DESTDIR)$(PREFIX)/share/applications/iview.desktop

clean:
	rm -f iview

.PHONY: install uninstall clean

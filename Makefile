# pm3-bridge - USB-to-TCP bridge that lets a Proxmark3 work with Termux
# without root. See README.md.
#
# make            build the bridge binary (into ./bin)
# make install    install the bridge and helper scripts into $PREFIX/bin
# make clean      remove build artifacts
# make uninstall  remove the installed files
#
# PREFIX defaults to the standard Termux location; in Termux the $PREFIX
# environment variable is set and is used automatically.

PREFIX ?= /data/data/com.termux/files/usr

# Prefer clang (what Termux ships; its "gcc" is a clang wrapper too).
# Override with: make CC=<compiler>
CC := $(shell command -v clang >/dev/null 2>&1 && echo clang || (command -v gcc >/dev/null 2>&1 && echo gcc || echo cc))
CFLAGS ?= -O2 -Wall -Wextra

BRIDGE = bin/pm3-bridge
SCRIPTS = scripts/pm3-usb scripts/pm3-usb-stop scripts/proxmark

.PHONY: all install clean uninstall

all: $(BRIDGE)

$(BRIDGE): src/pm3-bridge.c
	@mkdir -p bin
	$(CC) $(CFLAGS) -o $@ $<
	@echo "built $@"

install: all
	install -d $(PREFIX)/bin
	install -m 755 $(BRIDGE) $(PREFIX)/bin/pm3-bridge
	install -m 755 $(SCRIPTS) $(PREFIX)/bin/
	@echo "installed to $(PREFIX)/bin"

clean:
	rm -rf bin

uninstall:
	rm -f $(PREFIX)/bin/pm3-bridge \
	      $(PREFIX)/bin/pm3-usb \
	      $(PREFIX)/bin/pm3-usb-stop \
	      $(PREFIX)/bin/proxmark
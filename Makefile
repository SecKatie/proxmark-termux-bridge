# pm3-bridge - USB-to-TCP bridge that lets a Proxmark3 work with Termux
# without root. See README.md.
#
# make            build the bridge binary (into ./bin)
# make test       run regression tests without USB hardware
# make install    install the bridge and helper scripts into $PREFIX/bin
# make clean      remove build artifacts
# make uninstall  remove the installed files
#
# PREFIX defaults to the standard Termux location; in Termux the $PREFIX
# environment variable is set and is used automatically.

PREFIX ?= /data/data/com.termux/files/usr

# Prefer clang on Termux, but honor CC from the environment or command line.
ifneq ($(filter default undefined,$(origin CC)),)
CC := $(shell command -v clang >/dev/null 2>&1 && echo clang || echo cc)
endif
CFLAGS ?= -O2 -Wall -Wextra

BRIDGE = bin/pm3-bridge
TEST = bin/bridge-test
SCRIPTS = scripts/pm3-usb scripts/pm3-usb-stop scripts/proxmark
BINDIR = $(DESTDIR)$(PREFIX)/bin

.PHONY: all test install clean uninstall

all: $(BRIDGE)

$(BRIDGE): src/pm3-bridge.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread $(LDFLAGS) -o $@ $< $(LDLIBS)

$(TEST): tests/bridge-test.c src/pm3-bridge.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread $(LDFLAGS) -o $@ $< $(LDLIBS)

test: $(TEST)
	"$(abspath $(TEST))"
	@for script in $(SCRIPTS); do sh -n "$$script" || exit; done

install: all
	install -d "$(BINDIR)"
	install -m 755 $(BRIDGE) $(SCRIPTS) "$(BINDIR)/"

clean:
	rm -rf bin

uninstall:
	rm -f "$(BINDIR)/pm3-bridge" "$(BINDIR)/pm3-usb" \
	      "$(BINDIR)/pm3-usb-stop" "$(BINDIR)/proxmark"
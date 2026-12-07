# The install prefix follows the caller:
#   make install        -> ~/.local (current user)
#   sudo make install   -> /usr/local (system-wide)
# PREFIX and DESTDIR can still be overridden for packaging.
ifeq ($(shell id -u),0)
PREFIX ?= /usr/local
else
PREFIX ?= $(HOME)/.local
endif

BINDIR := $(DESTDIR)$(PREFIX)/bin
SERVICEDIR := $(DESTDIR)$(PREFIX)/share/systemd/user
CXX ?= g++
CXXFLAGS ?= -Os -std=c++20 -Wall -Wextra -Wpedantic
SIZE_CXXFLAGS ?= -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections
SIZE_LDFLAGS ?= -Wl,--gc-sections -static-libstdc++ -static-libgcc
STRIP_LDFLAGS ?= -s
LDLIBS := -lwayland-client -ljson-c -lm

.PHONY: build check install install-service uninstall clean

build: build/wshift

build/wshift: src/main.cpp Makefile
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $(SIZE_CXXFLAGS) -o $@ $< $(LDFLAGS) $(SIZE_LDFLAGS) $(STRIP_LDFLAGS) $(LDLIBS)

check:
	$(CXX) $(CXXFLAGS) $(SIZE_CXXFLAGS) -Werror -fsyntax-only src/main.cpp

install: build
	install -Dm755 build/wshift $(BINDIR)/wshift
	install -d $(SERVICEDIR)
	sed 's|@BINDIR@|$(PREFIX)/bin|g' packaging/wshift.service.in > $(SERVICEDIR)/wshift.service
	@echo "Installed wshift to $(BINDIR)"
	@echo "Enable the user unit with: systemctl --user daemon-reload && systemctl --user enable --now wshift"

install-service: install

uninstall:
	rm -f $(BINDIR)/wshift $(SERVICEDIR)/wshift.service

clean:
	rm -rf build

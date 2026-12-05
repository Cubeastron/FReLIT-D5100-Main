INDI_PREFIX ?= $(shell [ -d /opt/quarcs/indi-2.0.8 ] && echo /opt/quarcs/indi-2.0.8 || echo /usr)
CXX ?= g++
PYTHON ?= python3
CXXFLAGS := -O2 -std=c++17 -Wall -Wextra -pthread
USB_CFLAGS := $(shell pkg-config --cflags libusb-1.0)
USB_LIBS := $(shell pkg-config --libs libusb-1.0)

INDI_CFLAGS := -I$(INDI_PREFIX)/include -I$(INDI_PREFIX)/include/libindi
INDI_LIBS := -L$(INDI_PREFIX)/lib -Wl,-rpath,$(INDI_PREFIX)/lib -lindidriver -lcfitsio -lz -lm

MAIN_PAYLOAD := vcmos_d5100_main_raw14.bin

.PHONY: all main install install-main clean
all: d5100_libusb_test indi_frelit_d5100 main

main: indi_frelit_d5100_main $(MAIN_PAYLOAD)

d5100_libusb_test: d5100_libusb_test.cpp d5100_ptp_usb.cpp d5100_ptp_usb.h
	$(CXX) $(CXXFLAGS) $(USB_CFLAGS) -o $@ d5100_libusb_test.cpp d5100_ptp_usb.cpp $(USB_LIBS)

indi_frelit_d5100: indi_frelit_d5100.cpp d5100_ptp_usb.cpp d5100_ptp_usb.h
	$(CXX) $(CXXFLAGS) $(USB_CFLAGS) $(INDI_CFLAGS) -o $@ indi_frelit_d5100.cpp d5100_ptp_usb.cpp $(INDI_LIBS) $(USB_LIBS)

indi_frelit_d5100_main: indi_frelit_d5100.cpp d5100_ptp_usb.cpp d5100_ptp_usb.h
	$(CXX) $(CXXFLAGS) -DFRELIT_MAIN_ONLY $(USB_CFLAGS) $(INDI_CFLAGS) -o $@ indi_frelit_d5100.cpp d5100_ptp_usb.cpp $(INDI_LIBS) $(USB_LIBS)

$(MAIN_PAYLOAD): ../firmware/build_payload.py ../firmware/fr80_asm.py
	$(PYTHON) -B $< --main-only --output $@

install: indi_frelit_d5100
	install -m 0755 indi_frelit_d5100 $(INDI_PREFIX)/bin/indi_frelit_d5100
	install -m 0644 ../firmware/vcmos_d5100_raw14.bin $(INDI_PREFIX)/share/indi/vcmos_d5100_raw14.bin

install-main: main
	install -D -m 0755 indi_frelit_d5100_main $(DESTDIR)$(INDI_PREFIX)/bin/indi_frelit_d5100_main
	install -D -m 0644 $(MAIN_PAYLOAD) $(DESTDIR)$(INDI_PREFIX)/share/indi/$(MAIN_PAYLOAD)
	install -D -m 0644 indi_frelit_d5100_main.xml $(DESTDIR)$(INDI_PREFIX)/share/indi/indi_frelit_d5100_main.xml

clean:
	rm -f d5100_libusb_test indi_frelit_d5100 indi_frelit_d5100_main $(MAIN_PAYLOAD) $(MAIN_PAYLOAD:.bin=.json)

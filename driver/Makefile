# Build the goodix532d libfprint-tod driver module.
#   make            -> libfprint-tod-goodix-532d.so
#   sudo make install / sudo make uninstall
# Ubuntu/Debian build deps:
#   sudo apt install build-essential pkg-config libfprint-2-tod-dev libgusb-dev \
#                    libssl-dev libopencv-dev

MODULE  := libfprint-tod-goodix-532d.so
TODDIR  ?= $(shell pkg-config --variable=libdir libfprint-2-tod-1 2>/dev/null || echo /usr/lib/x86_64-linux-gnu)/libfprint-2/tod-1

PKGS    := libfprint-2-tod-1 gusb gmodule-2.0 openssl
CFLAGS  ?= -O2 -Wall -Wno-unused-parameter
CXXFLAGS?= -O2
CFLAGS  += -fPIC $(shell pkg-config --cflags $(PKGS))
CXXFLAGS+= -fPIC -std=c++17 $(shell pkg-config --cflags opencv4)
LDLIBS  := $(shell pkg-config --libs $(PKGS)) -lopencv_features2d -lopencv_core -lm

all: $(MODULE)

goodix532d.o: goodix532d.c goodix532d_data.h sigfm/sigfm.h
	$(CC) $(CFLAGS) -c $< -o $@

sigfm.o: sigfm/sigfm.cpp sigfm/sigfm.h sigfm/binary.hpp sigfm/img-info.hpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(MODULE): goodix532d.o sigfm.o
	$(CXX) -shared -o $@ $^ $(LDLIBS)

install: $(MODULE)
	install -D -m 0644 $(MODULE) $(DESTDIR)$(TODDIR)/$(MODULE)
	-systemctl try-restart fprintd.service

uninstall:
	rm -f $(DESTDIR)$(TODDIR)/$(MODULE)
	-systemctl try-restart fprintd.service

clean:
	rm -f *.o $(MODULE)

.PHONY: all install uninstall clean

CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O3 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

PROTOCOL := ../protocol
TRANSPORT := ../../rocev2-dpdk/src
CPPFLAGS += -I. -I$(PROTOCOL) -I$(TRANSPORT)
CORE := inc_core.c $(TRANSPORT)/roce_rc.c $(TRANSPORT)/roce_wire.c
CORE_HEADERS := inc_core.h $(PROTOCOL)/inc_protocol.h $(TRANSPORT)/roce_rc.h $(TRANSPORT)/roce_wire.h
CONTROL := $(PROTOCOL)/inc_control.c $(TRANSPORT)/roce_lab.c
CONTROL_HEADERS := $(PROTOCOL)/inc_control.h $(TRANSPORT)/roce_lab.h
DPDK_IO := $(TRANSPORT)/roce_dpdk_io.c $(TRANSPORT)/roce_dpdk_io.h
DPDK_CFLAGS = $$($(PKG_CONFIG) --cflags libdpdk)
DPDK_LIBS = $$($(PKG_CONFIG) --libs libdpdk)

.PHONY: all check check-service clean
all: build/inc_service

check: build/test_inc
	./build/test_inc

check-service: build/test_service
	./build/test_service -l $$(awk '/Cpus_allowed_list/ {split($$2, fields, /[-,]/); print fields[1]}' /proc/self/status) \
	    --no-huge --no-pci --no-shconf --no-telemetry

build/test_inc: tests/test_inc.c $(CORE) $(CORE_HEADERS) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^)

build/test_service: tests/test_service.c inc_service.c $(CORE) $(CORE_HEADERS) $(CONTROL) $(CONTROL_HEADERS) $(DPDK_IO) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DPDK_CFLAGS) $(LDFLAGS) \
	    -o $@ $(filter-out inc_service.c,$(filter %.c,$^)) $(DPDK_LIBS) \
	    -Wl,--no-as-needed -lrte_mempool_ring -Wl,--as-needed

build/inc_service: inc_service.c $(CORE) $(CORE_HEADERS) $(CONTROL) $(CONTROL_HEADERS) $(DPDK_IO) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DPDK_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(DPDK_LIBS)

build:
	mkdir -p $@

clean:
	rm -rf build

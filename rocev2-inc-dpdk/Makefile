CC ?= cc
MPICXX ?= mpicxx
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O3 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Werror
CXXFLAGS ?= -O2 -g
CUDA_HOME ?= /usr/local/cuda
MSCCLPP_PREFIX ?= /usr/local
MSCCLPP_INCLUDE ?= $(MSCCLPP_PREFIX)/include
MSCCLPP_LIB ?= $(MSCCLPP_PREFIX)/lib
TRANSPORT := ../rocev2-dpdk/src
CPPFLAGS += -I. -I$(TRANSPORT)
CORE := inc_core.c $(TRANSPORT)/roce_rc.c $(TRANSPORT)/roce_wire.c
CORE_HEADERS := inc_core.h $(TRANSPORT)/roce_rc.h $(TRANSPORT)/roce_wire.h
CONTROL := inc_control.c $(TRANSPORT)/roce_lab.c
CONTROL_HEADERS := inc_control.h $(TRANSPORT)/roce_lab.h
CLIENT := build/inc_client.o build/inc_control.o build/roce_lab.o build/roce_rc.o
CLIENT_HEADERS := inc_client.h $(CORE_HEADERS) $(CONTROL_HEADERS)
VERBS_CFLAGS = $$($(PKG_CONFIG) --cflags libibverbs)
VERBS_LIBS = $$($(PKG_CONFIG) --libs libibverbs)
MSCCLPP_CFLAGS := -std=c++20 -Wall -Wextra -isystem $(MSCCLPP_INCLUDE) -isystem $(CUDA_HOME)/include

.PHONY: all check check-service mscclpp clean
all: build/inc_service build/inc_component_worker build/test_inc

check: build/test_inc
	./build/test_inc

check-service: build/test_service
	./build/test_service -l $$(awk '/Cpus_allowed_list/ {split($$2, fields, /[-,]/); print fields[1]}' /proc/self/status) \
	    --no-huge --no-pci --no-shconf --no-telemetry

mscclpp: build/inc_mscclpp_smoke

build/test_inc: tests/test_inc.c $(CORE) $(CORE_HEADERS) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^)

build/test_service: tests/test_service.c inc_service.c $(CORE) $(CORE_HEADERS) $(CONTROL) $(CONTROL_HEADERS) \
                    $(TRANSPORT)/roce_dpdk_io.c $(TRANSPORT)/roce_dpdk_io.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $$($(PKG_CONFIG) --cflags libdpdk) $(LDFLAGS) \
	    -o $@ $(filter-out inc_service.c,$(filter %.c,$^)) $$($(PKG_CONFIG) --libs libdpdk) \
	    -Wl,--no-as-needed -lrte_mempool_ring -Wl,--as-needed

build/inc_service: inc_service.c $(CORE) $(CORE_HEADERS) $(CONTROL) $(CONTROL_HEADERS) \
                   $(TRANSPORT)/roce_dpdk_io.c $(TRANSPORT)/roce_dpdk_io.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $$($(PKG_CONFIG) --cflags libdpdk) $(LDFLAGS) \
	    -o $@ $(filter %.c,$^) $$($(PKG_CONFIG) --libs libdpdk)

build/inc_component_worker: tests/inc_component_worker.c tests/worker_args.h inc_fixture.h $(CLIENT) $(CLIENT_HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(VERBS_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(VERBS_LIBS)

build/inc_client.o: inc_client.c $(CLIENT_HEADERS) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(VERBS_CFLAGS) -c $< -o $@

build/inc_control.o: inc_control.c $(CLIENT_HEADERS) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/roce_lab.o: $(TRANSPORT)/roce_lab.c $(CLIENT_HEADERS) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/roce_rc.o: $(TRANSPORT)/roce_rc.c $(CORE_HEADERS) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/inc_mscclpp_smoke: tests/inc_mscclpp_smoke.cc inc_fixture.h | build
	$(MPICXX) $(CPPFLAGS) $(CXXFLAGS) $(MSCCLPP_CFLAGS) -isystem $(MSCCLPP_INCLUDE)/mscclpp/ext/nccl $(LDFLAGS) \
	    -o $@ $< -L$(MSCCLPP_LIB) -Wl,-rpath-link,$(MSCCLPP_LIB) -L$(CUDA_HOME)/lib64 -lmscclpp_nccl -lcudart

build:
	mkdir -p $@

clean:
	rm -rf build

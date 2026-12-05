CC ?= cc
MPICXX ?= mpicxx
MPIRUN ?= mpirun
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O3 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Werror
CXXFLAGS ?= -O2 -g
CUDA_HOME ?= /usr/local/cuda
MSCCLPP_PREFIX ?= /usr/local
MSCCLPP_INCLUDE ?= $(MSCCLPP_PREFIX)/include
MSCCLPP_LIB ?= $(MSCCLPP_PREFIX)/lib
INC_TEST_RANKS ?= 4
INC_TEST_COUNT ?= 262147

PROTOCOL := ../protocol
TRANSPORT := ../../rocev2-dpdk/src
CPPFLAGS += -I. -I$(PROTOCOL) -I$(TRANSPORT)
ROCE_HEADERS := $(TRANSPORT)/roce_rc.h $(TRANSPORT)/roce_wire.h
CONTROL_HEADERS := $(PROTOCOL)/inc_control.h $(PROTOCOL)/inc_protocol.h $(TRANSPORT)/roce_lab.h $(ROCE_HEADERS)
CLIENT := build/inc_client.o build/inc_control.o build/roce_lab.o build/roce_rc.o
CLIENT_HEADERS := inc_client.h $(CONTROL_HEADERS)
VERBS_CFLAGS = $$($(PKG_CONFIG) --cflags libibverbs)
VERBS_LIBS = $$($(PKG_CONFIG) --libs libibverbs)
MSCCLPP_CFLAGS := -std=c++20 -Wall -Wextra -isystem $(MSCCLPP_INCLUDE) -isystem $(CUDA_HOME)/include
MSCCLPP_LDFLAGS = -L$(MSCCLPP_LIB) -Wl,-rpath-link,$(MSCCLPP_LIB) -L$(CUDA_HOME)/lib64

.PHONY: all mscclpp check-mscclpp bench clean
all: build/inc_component_worker

mscclpp: build/inc_mscclpp_smoke build/libmscclpp_inc.so

bench: build/inc_bench build/libmscclpp_inc.so

check-mscclpp: mscclpp build/libinc_test_transport.so
	timeout 120s $(MPIRUN) --host localhost:$(INC_TEST_RANKS) -np $(INC_TEST_RANKS) env \
	    LD_LIBRARY_PATH="$(abspath $(MSCCLPP_LIB)):$(CUDA_HOME)/lib64:$${LD_LIBRARY_PATH:-}" \
	    LD_PRELOAD="$(abspath build/libinc_test_transport.so):$(abspath build/libmscclpp_inc.so)" \
	    MSCCLPP_SOCKET_IFNAME=lo MSCCLPP_SOCKET_FAMILY=AF_INET MSCCLPP_NCCL_LIB_PATH= \
	    MSCCLPP_INC_CONTROL_IP=127.0.0.1 MSCCLPP_INC_CONTROL_PORT=8500 MSCCLPP_INC_PMTU=1024 \
	    MSCCLPP_INC_DEVICE=simulated MSCCLPP_INC_VERBS_PORT=1 MSCCLPP_INC_GID_INDEX=0 \
	    MSCCLPP_INC_DATA_IP=192.0.2.1 MSCCLPP_INC_SERVICE_IP=192.0.2.2 MSCCLPP_INC_CAPACITY=$(INC_TEST_COUNT) \
	    ./build/inc_mscclpp_smoke suite $(INC_TEST_COUNT)

build/inc_component_worker: tests/inc_component_worker.c tests/worker_args.h tests/inc_fixture.h $(CLIENT) $(CLIENT_HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(VERBS_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(VERBS_LIBS)

build/inc_client.o: inc_client.c $(CLIENT_HEADERS) Makefile | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(VERBS_CFLAGS) -fPIC -c $< -o $@

build/inc_control.o: $(PROTOCOL)/inc_control.c $(CONTROL_HEADERS) Makefile | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -fPIC -c $< -o $@

build/roce_lab.o: $(TRANSPORT)/roce_lab.c $(TRANSPORT)/roce_lab.h $(ROCE_HEADERS) Makefile | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -fPIC -c $< -o $@

build/roce_rc.o: $(TRANSPORT)/roce_rc.c $(ROCE_HEADERS) Makefile | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -fPIC -c $< -o $@

build/inc_mscclpp_smoke: tests/inc_mscclpp_smoke.cc tests/inc_fixture.h | build
	$(MPICXX) $(CPPFLAGS) $(CXXFLAGS) $(MSCCLPP_CFLAGS) -isystem $(MSCCLPP_INCLUDE)/mscclpp/ext/nccl $(LDFLAGS) \
	    -o $@ $< $(MSCCLPP_LDFLAGS) -lmscclpp_nccl -lcudart

build/inc_bench: tests/inc_bench.cc tests/inc_fixture.h tests/worker_args.h $(CLIENT_HEADERS) build/libinc_client.so
	$(MPICXX) $(CPPFLAGS) $(CXXFLAGS) $(MSCCLPP_CFLAGS) -isystem $(MSCCLPP_INCLUDE)/mscclpp/ext/nccl $(LDFLAGS) \
	    -o $@ $< -Lbuild -Wl,-rpath,'$$ORIGIN' -linc_client $(MSCCLPP_LDFLAGS) -lmscclpp_nccl -lcudart

build/libinc_client.so: $(CLIENT)
	$(CC) -shared $(LDFLAGS) -o $@ $^ $(VERBS_LIBS)

build/libmscclpp_inc.so: inc_mscclpp_preload.cc inc_mscclpp_broadcast.cc inc_mscclpp.cc \
                         inc_mscclpp_broadcast.hpp inc_mscclpp.hpp $(CLIENT) $(CLIENT_HEADERS)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(MSCCLPP_CFLAGS) -fPIC -shared $(LDFLAGS) \
	    -o $@ $(filter %.cc %.o,$^) $(MSCCLPP_LDFLAGS) \
	    -lmscclpp_collectives -lmscclpp -lcudart -ldl $(VERBS_LIBS)

build/libinc_test_transport.so: tests/inc_test_transport.cc inc_client.h $(PROTOCOL)/inc_protocol.h | build
	$(MPICXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++20 -Wall -Wextra -fPIC -shared $(LDFLAGS) -o $@ $<

build:
	mkdir -p $@

clean:
	rm -rf build

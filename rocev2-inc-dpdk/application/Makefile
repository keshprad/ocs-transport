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

.PHONY: all mscclpp clean
all: build/inc_component_worker

mscclpp: build/inc_mscclpp_smoke build/libmscclpp_inc.so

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

build/libmscclpp_inc.so: inc_mscclpp_preload.cc inc_mscclpp_broadcast.cc inc_mscclpp.cc \
                         inc_mscclpp_broadcast.hpp inc_mscclpp.hpp $(CLIENT) $(CLIENT_HEADERS)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(MSCCLPP_CFLAGS) -fPIC -shared $(LDFLAGS) \
	    -o $@ $(filter %.cc %.o,$^) $(MSCCLPP_LDFLAGS) \
	    -lmscclpp_collectives -lmscclpp -lcudart -ldl $(VERBS_LIBS)

build:
	mkdir -p $@

clean:
	rm -rf build

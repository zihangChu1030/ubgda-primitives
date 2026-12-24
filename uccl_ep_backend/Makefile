# Build on the target Kunpeng/MACA machine; does not build/install UMDK.
UMDK_ROOT ?= ../UMDK_Metax
PT := $(UMDK_ROOT)/src/urma/tools/urma_perftest
URMA_INC := $(UMDK_ROOT)/src/urma/lib/urma/core/include
COMMON_INC := $(UMDK_ROOT)/src/urma/common/include
BOND_INC := $(UMDK_ROOT)/src/urma/lib/urma/bond/include
UDMA_INC := $(UMDK_ROOT)/src/urma/hw/udma/include
CC ?= cc
CXX ?= g++
CFLAGS ?= -O2 -g -std=gnu11 -Wall -Wextra
CPPFLAGS += -I$(PT) -I$(URMA_INC) -I$(COMMON_INC) -I$(BOND_INC) \
            -I$(UDMA_INC) -Iinclude -I../integration/include
LDLIBS ?= -lurma -lurma_common -lpthread -lm -ldl

MACA_PATH ?= /opt/maca
CUCC_PATH ?= $(MACA_PATH)/tools/cu-bridge
CUDA_PATH ?= $(CUCC_PATH)
CUDA_HOME ?= $(CUDA_PATH)
MACA_CLANG_PATH ?= $(MACA_PATH)/mxgpu_llvm/bin
export MACA_PATH CUCC_PATH CUDA_PATH CUDA_HOME MACA_CLANG_PATH
GPUC ?= $(CUCC_PATH)/bin/cucc
GPUFLAGS ?= -O2 -std=c++14
GPU_CPPFLAGS += -I$(CUCC_PATH)/include -I$(MACA_PATH)/include -Iinclude
GPU_LDFLAGS ?= -L$(MACA_PATH)/lib -lmcruntime

PT_SRCS := perftest_parameters.c perftest_communication.c perftest_resources.c \
           perftest_gpu_alloc.c perftest_cuda_loader.c perftest_metax_loader.c \
           perftest_gdrcopy_loader.c
PT_OBJS := $(addprefix build/,$(PT_SRCS:.c=.o))

.PHONY: all test host backend clean
all: test_layout test_adapter_sim host backend

test: test_layout test_adapter_sim
	./test_layout
	./test_adapter_sim

test_layout: tests/test_layout.c include/ubgda_moe_layout.h
	$(CC) -O2 -g -std=gnu11 -Wall -Wextra -Werror -Iinclude $< -o $@

test_adapter_sim: tests/test_adapter_sim.cpp include/ubgda_uccl_ep_device.cuh \
                  include/ubgda_uccl_ep_device.h include/ubgda_ep_codec.h
	$(CXX) -O2 -g -std=c++14 -Wall -Wextra -Werror -Iinclude $< -o $@

host: moe_uccl_ep_probe

build:
	mkdir -p build

build/%.o: $(PT)/%.c | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/moe_uccl_ep_probe.o: moe_uccl_ep_probe.c include/ubgda_moe_layout.h \
                           include/ubgda_moe_backend_api.h \
                           include/ubgda_ep_codec.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

moe_uccl_ep_probe: build/moe_uccl_ep_probe.o $(PT_OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

backend:
	$(GPUC) $(GPUFLAGS) $(GPU_CPPFLAGS) -shared -Xcompiler -fPIC \
	  src/ubgda_moe_backend.cu $(GPU_LDFLAGS) -o libubgda_moe_backend.so

clean:
	rm -rf build moe_uccl_ep_probe libubgda_moe_backend.so test_layout test_adapter_sim

# Build on the existing Kunpeng/MACA machine; does not build/install UMDK.
UMDK_ROOT ?= ../../../UMDK_Metax
PT := $(UMDK_ROOT)/src/urma/tools/urma_perftest
URMA_INC := $(UMDK_ROOT)/src/urma/lib/urma/core/include
COMMON_INC := $(UMDK_ROOT)/src/urma/common/include
BOND_INC := $(UMDK_ROOT)/src/urma/lib/urma/bond/include
UDMA_INC := $(UMDK_ROOT)/src/urma/hw/udma/include
CC ?= cc
CFLAGS ?= -O2 -g -std=gnu11 -Wall -Wextra
CPPFLAGS += -I$(PT) -I$(URMA_INC) -I$(COMMON_INC) -I$(BOND_INC) -I$(UDMA_INC)
LDLIBS ?= -lurma -lurma_common -lpthread -lm -ldl
MACA_PATH ?= /opt/maca
CUCC_PATH ?= $(MACA_PATH)/tools/cu-bridge
CUDA_PATH ?= $(CUCC_PATH)
CUDA_HOME ?= $(CUDA_PATH)
MACA_CLANG_PATH ?= $(MACA_PATH)/mxgpu_llvm/bin
export MACA_PATH CUCC_PATH CUDA_PATH CUDA_HOME MACA_CLANG_PATH
GPUC ?= $(CUCC_PATH)/bin/cucc
GPUFLAGS ?= -O2 -std=c++14
# cu-bridge injects __macro_mxcc.h and supplies cuda_runtime.h.
GPU_CPPFLAGS += -I$(CUCC_PATH)/include -I$(MACA_PATH)/include
GPU_LDFLAGS ?= -L$(MACA_PATH)/lib -lmcruntime
PT_SRCS := perftest_parameters.c perftest_communication.c perftest_resources.c \
           perftest_gpu_alloc.c perftest_cuda_loader.c perftest_metax_loader.c \
           perftest_gdrcopy_loader.c
PT_OBJS := $(addprefix build/,$(PT_SRCS:.c=.o))
.PHONY: all backend host check-source test
all: gpu_queue_probe gpu_put_probe backend

test: test_codec test_put_codec
	./test_codec
	./test_put_codec
test_codec: test_codec.cpp queue_codec.h
	$(CXX) -std=c++14 -Wall -Wextra -Werror -O2 $< -o $@
test_put_codec: test_put_codec.cpp gpu_put_codec.h queue_codec.h
	$(CXX) -std=c++14 -Wall -Wextra -Werror -O2 $< -o $@
host: gpu_queue_probe gpu_put_probe
build:
	mkdir -p build
build/%.o: $(PT)/%.c | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
build/gpu_queue_probe.o: gpu_queue_probe.c gpu_backend_api.h gpu_queue_api.h queue_codec.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
gpu_queue_probe: build/gpu_queue_probe.o $(PT_OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@
build/gpu_put_probe.o: gpu_put_probe.c gpu_put_backend_api.h gpu_put_codec.h gpu_queue_api.h queue_codec.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
gpu_put_probe: build/gpu_put_probe.o $(PT_OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@
# The original backend remains CPU-doorbell only; the put backend imports MMIO.
backend:
	$(GPUC) $(GPUFLAGS) $(GPU_CPPFLAGS) -shared -Xcompiler -fPIC gpu_queue_backend.cu $(GPU_LDFLAGS) -o libgpu_queue_backend.so
	$(GPUC) $(GPUFLAGS) $(GPU_CPPFLAGS) -shared -Xcompiler -fPIC gpu_put_backend.cu $(GPU_LDFLAGS) -o libgpu_put_backend.so
check-source:
	python3 check_source.py

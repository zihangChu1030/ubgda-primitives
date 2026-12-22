# Integrated UBGDA probe build. Run from repository root or via
# `bash integration/build.sh host|backend`.
# Host probe build mirrors operators/put/Makefile but links all validated
# variant probe implementations into one executable.
UMDK_ROOT ?= UMDK_Metax
PT := $(UMDK_ROOT)/src/urma/tools/urma_perftest
URMA_INC := $(UMDK_ROOT)/src/urma/lib/urma/core/include
COMMON_INC := $(UMDK_ROOT)/src/urma/common/include
BOND_INC := $(UMDK_ROOT)/src/urma/lib/urma/bond/include
UDMA_INC := $(UMDK_ROOT)/src/urma/hw/udma/include

CC ?= cc
CFLAGS ?= -O2 -g -std=gnu11 -Wall -Wextra
CPPFLAGS += -I$(PT) -I$(URMA_INC) -I$(COMMON_INC) -I$(BOND_INC) -I$(UDMA_INC) -Iintegration/include
LDLIBS ?= -lurma -lurma_common -lpthread -lm -ldl

MACA_PATH ?= /opt/maca
CUCC_PATH ?= $(MACA_PATH)/tools/cu-bridge
CUDA_PATH ?= $(CUCC_PATH)
CUDA_HOME ?= $(CUDA_PATH)
MACA_CLANG_PATH ?= $(MACA_PATH)/mxgpu_llvm/bin
export MACA_PATH CUCC_PATH CUDA_PATH CUDA_HOME MACA_CLANG_PATH
GPUC ?= $(CUCC_PATH)/bin/cucc
GPUFLAGS ?= -O2 -std=c++14
GPU_CPPFLAGS += -I$(CUCC_PATH)/include -I$(MACA_PATH)/include
GPU_LDFLAGS ?= -L$(MACA_PATH)/lib -lmcruntime

PT_SRCS := perftest_parameters.c perftest_communication.c perftest_resources.c \
           perftest_gpu_alloc.c perftest_cuda_loader.c perftest_metax_loader.c \
           perftest_gdrcopy_loader.c
PT_OBJS := $(addprefix build/pt/,$(PT_SRCS:.c=.o))

VARIANTS := put_value get signal_add wait quiet flush wait_signal put_tail_add
PROBE_OBJS := $(addprefix build/probe_,$(addsuffix .o,$(VARIANTS)))
BACKEND_LIBS := $(addprefix build/libgpu_put_backend_,$(addsuffix .so,$(VARIANTS)))

.PHONY: all host backend clean
all: host

host: gpu_put_probe

build build/pt:
	mkdir -p $@

build/pt/%.o: $(PT)/%.c | build/pt
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

# -Dmain=... isolates each variant's entry point; all helper functions in the
# variant probe sources are static.  Quoted includes resolve to the variant's
# own headers first (source directory), so differing ABI/API headers in each
# variant compile independently in their own translation unit.
build/probe_%.o: primitives/%/gpu_put_probe.c | build
	$(CC) $(CPPFLAGS) -Iprimitives/$* $(CFLAGS) -Dmain=gpup_probe_$*_main -c $< -o $@

build/dispatcher.o: gpu_put_probe_all.c | build
	$(CC) $(CFLAGS) -c $< -o $@

gpu_put_probe: build/dispatcher.o $(PROBE_OBJS) $(PT_OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

# One backend shared object per validated variant.  The launcher selects the
# backend matching GPUP_OP via GPUP_BACKEND.
backend: $(BACKEND_LIBS)

build/libgpu_put_backend_%.so: primitives/%/gpu_put_backend.cu | build
	$(GPUC) $(GPUFLAGS) $(GPU_CPPFLAGS) -Iprimitives/$* -shared -Xcompiler -fPIC $< $(GPU_LDFLAGS) -o $@

clean:
	rm -rf build gpu_put_probe

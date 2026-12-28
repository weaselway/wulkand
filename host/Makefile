# Builds wulkan-host.exe with mingw-w64 from two more checkouts: weaselway's virglrenderer, and
# venus-protocol in the version of its subprojects/venus-protocol.wrap (needs Python's mako).
VIRGLRENDERER  ?= ../../virglrenderer
VENUS_PROTOCOL ?= ../../venus-protocol
V    := $(VIRGLRENDERER)/src
B    := ../build/host
CC   := x86_64-w64-mingw32-gcc
INC  := -I. -include config.h -Icompat -I$(B)/gen -I$(VENUS_PROTOCOL)/include -I$(V) -I$(V)/mesa -I$(V)/mesa/compat -I$(V)/mesa/pipe -I$(V)/venus
CFLAGS := -O2 -g -std=gnu11 -fno-strict-aliasing -D_WIN32_WINNT=0x0A00 $(INC) -MMD -MP \
          -Wall -Wno-unused-function -Werror=implicit-function-declaration -Werror=incompatible-pointer-types
LIBS := -static -lws2_32 -lpthread -ld3d12 -ldxgi -ldxguid -lole32

# without the parts for Linux and Android
VSRC := $(filter-out %/vkr_allocator.c %/vkr_android.c %/vkr_device_memory.c,$(wildcard $(V)/venus/*.c)) \
        $(V)/virgl_util.c \
        $(addprefix $(V)/mesa/util/,bitscan.c hash_table.c os_misc.c ralloc.c u_cpu_detect.c u_debug.c u_math.c)
SRC  := $(wildcard *.c)
OBJ  := $(patsubst $(V)/%.c,$(B)/v/%.o,$(VSRC)) $(SRC:%.c=$(B)/%.o)

all: $(B)/wulkan-host.exe
$(B)/wulkan-host.exe: $(OBJ)
	$(CC) -o $@ $^ $(LIBS)

$(OBJ): $(B)/gen/stamp
$(B)/gen/stamp: $(V)/venus/vkr_device_object.py $(V)/venus/vkr_device_object.json
	mkdir -p $(@D)
	python3 $< -o $(@D) $(word 2,$^)
	python3 $(VENUS_PROTOCOL)/vn_protocol.py --renderer --outdir $(@D)
	touch $@
$(B)/v/%.o: $(V)/%.c
	@mkdir -p $(@D)
	@echo CC $<; $(CC) $(CFLAGS) -c -o $@ $<
$(B)/%.o: %.c
	@mkdir -p $(@D)
	@echo CC $<; $(CC) $(CFLAGS) -c -o $@ $<
clean:
	rm -rf $(B)
-include $(OBJ:.o=.d)
.PHONY: all test clean
test: $(B)/pool_test.exe $(B)/d3d12_test.exe
$(B)/pool_test.exe: wk_pool.c wk_pool.h
	$(CC) -O2 -g -DWK_POOL_TEST -o $@ $< -static
$(B)/d3d12_test.exe: wk_d3d12.c wk_d3d12.h $(B)/gen/stamp
	$(CC) -O2 -g $(INC) -DWK_D3D12_TEST -o $@ $< $(LIBS)

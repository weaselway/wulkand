# Builds wulkan-host.exe with mingw-w64. Vulkan headers come from the distro (libvulkan-dev)
# unless VULKAN_HEADERS says otherwise.
V    := ../third_party/virglrenderer/src
B    := ../build/host
CC   := x86_64-w64-mingw32-gcc
VULKAN_HEADERS ?= /usr/include
INC  := -I. -include config.h -Icompat -I$(B)/gen -I$(B)/vk -I$(V) -I$(V)/mesa -I$(V)/mesa/compat -I$(V)/mesa/pipe -I$(V)/venus
CFLAGS := -O2 -g -std=gnu11 -fno-strict-aliasing -D_WIN32_WINNT=0x0A00 $(INC) -MMD -MP \
          -Wall -Wno-unused-function -Werror=implicit-function-declaration -Werror=incompatible-pointer-types
LIBS := -static -lws2_32 -lpthread -ld3d12 -ldxgi -ldxguid -lole32

VSRC := $(wildcard $(V)/venus/*.c) $(V)/mman_win32.c $(V)/virgl_util.c \
        $(addprefix $(V)/mesa/util/,anon_file.c bitscan.c hash_table.c os_file.c os_misc.c ralloc.c u_cpu_detect.c u_debug.c u_math.c)
SRC  := $(wildcard *.c)
OBJ  := $(patsubst $(V)/%.c,$(B)/v/%.o,$(VSRC)) $(SRC:%.c=$(B)/%.o)

all: $(B)/wulkan-host.exe
$(B)/wulkan-host.exe: $(OBJ)
	$(CC) -o $@ $^ $(LIBS)

$(OBJ): $(B)/gen/stamp
$(B)/gen/stamp: $(V)/venus/vkr_device_object.py $(V)/venus/vkr_device_object.json
	mkdir -p $(@D) $(B)/vk
	ln -sfn $(VULKAN_HEADERS)/vulkan $(B)/vk/vulkan
	ln -sfn $(VULKAN_HEADERS)/vk_video $(B)/vk/vk_video
	python3 $< -o $(@D) $(word 2,$^)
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
test: $(B)/pool_test.exe
$(B)/pool_test.exe: wk_pool.c wk_pool.h
	$(CC) -O2 -g -DWK_POOL_TEST -o $@ $< -static

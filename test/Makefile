# make run: the dma-buf test on the wulkan device
CFLAGS ?= -O1 -g -Wall
export VK_DRIVER_FILES ?= /usr/share/vulkan/icd.d/virtio_icd.json

run: dmabuf
	./dmabuf

dmabuf: dmabuf.c clip_vert.h pattern_frag.h
	$(CC) $(CFLAGS) -o $@ $< -lvulkan

submit: submit.c
	$(CC) $(CFLAGS) -o $@ $< -lvulkan

clip_vert.h: clip.vert
	glslangValidator -V --vn clip_vert -o $@ $<
pattern_frag.h: pattern.frag
	glslangValidator -V --vn pattern_frag -o $@ $<

# the presenter and the Windows side of kms.sh
.PHONY: kms
kms: present scanout.exe
present: present.c ../proto/wulkan_display.h
	$(CC) $(CFLAGS) $$(pkg-config --cflags --libs libdrm) -o $@ $< $$(pkg-config --libs libdrm)
scanout.exe: scanout.cpp
	x86_64-w64-mingw32-g++ -O1 -g -Wall -o $@ $< -static -ld3d11 -ldxgi -ldxguid -luuid

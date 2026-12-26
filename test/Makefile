# make run: the dma-buf test on the wulkan device
CFLAGS ?= -O1 -g -Wall
export VK_DRIVER_FILES ?= /usr/share/vulkan/icd.d/virtio_icd.json

run: dmabuf
	./dmabuf

dmabuf: dmabuf.c clip_vert.h pattern_frag.h
	$(CC) $(CFLAGS) -o $@ $< -lvulkan

clip_vert.h: ../spike/clip.vert
	glslangValidator -V --vn clip_vert -o $@ $<
pattern_frag.h: pattern.frag
	glslangValidator -V --vn pattern_frag -o $@ $<

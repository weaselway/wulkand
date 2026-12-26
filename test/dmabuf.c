/* One process draws a pattern into an image and exports it as dma-buf together with a
 * sync file. A second process imports both, reads the image back, and compares it with
 * the pattern drawn into an ordinary image of its own. Covers all modifiers of a few formats.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include "clip_vert.h"
#include "pattern_frag.h"

#define CHECK(x) do { VkResult r_ = (x); if (r_) { printf("%s:%d: %d\n", __func__, __LINE__, r_); exit(1); } } while (0)
#define W 333
#define H 217

static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static VkCommandBuffer cb;
static VkPhysicalDeviceMemoryProperties mp;
#define PFN(x) PFN_vk##x x = (PFN_vk##x)vkGetDeviceProcAddr(dev, "vk" #x)

static const struct { VkFormat fmt; const char *name; int bpp; } formats[] = {
	{ VK_FORMAT_B8G8R8A8_UNORM, "BGRA8", 4 }, { VK_FORMAT_R8G8B8A8_SRGB, "RGBA8 sRGB", 4 },
	{ VK_FORMAT_A2B10G10R10_UNORM_PACK32, "A2B10G10R10", 4 }, { VK_FORMAT_R16G16B16A16_SFLOAT, "RGBA16F", 8 },
};

/* what the first process tells the second, with the dma-buf and sync file */
struct share { uint64_t modifier, size; VkSubresourceLayout layout; };

static void init_vulkan(void)
{
	VkInstance inst; uint32_t n = 1; float prio = 1;
	CHECK(vkCreateInstance(&(VkInstanceCreateInfo){ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
		.pApplicationInfo = &(VkApplicationInfo){ VK_STRUCTURE_TYPE_APPLICATION_INFO,
			.apiVersion = VK_API_VERSION_1_3 } }, NULL, &inst));
	vkEnumeratePhysicalDevices(inst, &n, &phys);
	if (!n) { printf("no Vulkan device\n"); exit(1); }
	vkGetPhysicalDeviceMemoryProperties(phys, &mp);
	const char *exts[] = { "VK_EXT_image_drm_format_modifier", "VK_EXT_external_memory_dma_buf",
		"VK_KHR_external_memory_fd", "VK_KHR_external_semaphore_fd", "VK_EXT_queue_family_foreign",
		"VK_EXT_depth_clip_control" };
	VkPhysicalDeviceDepthClipControlFeaturesEXT clip = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT, NULL, 1 };
	VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
		&clip, .dynamicRendering = 1 };
	CHECK(vkCreateDevice(phys, &(VkDeviceCreateInfo){ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13,
		.queueCreateInfoCount = 1, .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
			VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio },
		.enabledExtensionCount = sizeof(exts) / sizeof(*exts), .ppEnabledExtensionNames = exts }, NULL, &dev));
	vkGetDeviceQueue(dev, 0, 0, &queue);
	VkCommandPool pool;
	CHECK(vkCreateCommandPool(dev, &(VkCommandPoolCreateInfo){ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT }, NULL, &pool));
	CHECK(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){
		VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1 }, &cb));
}

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags flags)
{
	for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
		if (bits >> i & 1 && (mp.memoryTypes[i].propertyFlags & flags) == flags)
			return i;
	printf("no memory type for bits %x flags %x\n", bits, flags);
	exit(1);
}

/* fd < 0: allocate exportable memory; modifier NULL: an ordinary image */
static VkImage make_image(VkFormat fmt, const uint64_t *modifier, const VkSubresourceLayout *layout,
			  int fd, VkDeviceMemory *mem)
{
	VkImage img; VkMemoryRequirements r;
	VkImageDrmFormatModifierListCreateInfoEXT list = {
		VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, NULL, 1, modifier };
	VkSubresourceLayout plane = layout ? *layout : (VkSubresourceLayout){};
	plane.size = 0;
	VkImageDrmFormatModifierExplicitCreateInfoEXT explicit = {
		VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, NULL,
		modifier ? *modifier : 0, 1, &plane };
	VkExternalMemoryImageCreateInfo ext = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
		layout ? (void *)&explicit : (void *)&list, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
	CHECK(vkCreateImage(dev, &(VkImageCreateInfo){ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
		modifier ? &ext : NULL, .imageType = VK_IMAGE_TYPE_2D, .format = fmt, .extent = { W, H, 1 },
		.mipLevels = 1, .arrayLayers = 1, .samples = 1,
		.tiling = modifier ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_OPTIMAL,
		.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT }, NULL, &img));
	vkGetImageMemoryRequirements(dev, img, &r);
	uint32_t bits = r.memoryTypeBits;
	if (fd >= 0) {
		PFN(GetMemoryFdPropertiesKHR);
		VkMemoryFdPropertiesKHR p = { VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR };
		CHECK(GetMemoryFdPropertiesKHR(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &p));
		bits &= p.memoryTypeBits;
	}
	VkMemoryDedicatedAllocateInfo ded = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, NULL, img };
	VkExportMemoryAllocateInfo exp = { VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &ded,
		VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
	VkImportMemoryFdInfoKHR imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, &ded,
		VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd };
	CHECK(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		!modifier ? NULL : fd >= 0 ? (void *)&imp : (void *)&exp, r.size, mem_type(bits, 0) }, NULL, mem));
	CHECK(vkBindImageMemory(dev, img, *mem, 0));
	return img;
}

static void barrier(VkImage img, VkImageLayout from, VkImageLayout to, uint32_t src, uint32_t dst)
{
	vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1,
		&(VkImageMemoryBarrier){ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT,
			VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, from, to, src, dst, img,
			{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } });
}

static VkShaderModule shader(const uint32_t *code, size_t size)
{
	VkShaderModule m;
	CHECK(vkCreateShaderModule(dev, &(VkShaderModuleCreateInfo){ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = size, .pCode = code }, NULL, &m));
	return m;
}

static void cmd_draw(VkImage img, VkFormat fmt)
{
	VkImageView view; VkPipelineLayout layout; VkPipeline pipe;
	VkViewport viewport = { 0, 0, W, H, 0, 1 }; VkRect2D scissor = { .extent = { W, H } };
	CHECK(vkCreateImageView(dev, &(VkImageViewCreateInfo){ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
		.viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } }, NULL, &view));
	CHECK(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }, NULL, &layout));
	VkPipelineShaderStageCreateInfo stages[] = {
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = shader(clip_vert, sizeof(clip_vert)), .pName = "main" },
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = shader(pattern_frag, sizeof(pattern_frag)), .pName = "main" } };
	VkPipelineViewportDepthClipControlCreateInfoEXT clip = {
		VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT, NULL, VK_TRUE };
	CHECK(vkCreateGraphicsPipelines(dev, 0, 1, &(VkGraphicsPipelineCreateInfo){ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
		&(VkPipelineRenderingCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt },
		.stageCount = 2, .pStages = stages,
		.pVertexInputState = &(VkPipelineVertexInputStateCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO },
		.pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST },
		.pViewportState = &(VkPipelineViewportStateCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, &clip, 0, 1, &viewport, 1, &scissor },
		.pRasterizationState = &(VkPipelineRasterizationStateCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1 },
		.pMultisampleState = &(VkPipelineMultisampleStateCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = 1 },
		.pColorBlendState = &(VkPipelineColorBlendStateCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &(VkPipelineColorBlendAttachmentState){ .colorWriteMask = 15 } },
		.layout = layout }, NULL, &pipe));

	barrier(img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, -1, -1);
	vkCmdBeginRendering(cb, &(VkRenderingInfo){ VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = scissor, .layerCount = 1,
		.colorAttachmentCount = 1, .pColorAttachments = &(VkRenderingAttachmentInfo){ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
			.imageView = view, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE } });
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
	vkCmdDraw(cb, 3, 1, 0, 0);
	vkCmdEndRendering(cb);
}

static unsigned char *cmd_read(VkImage img, int bpp)
{
	VkBuffer buf; VkDeviceMemory mem; VkMemoryRequirements r; void *px;
	CHECK(vkCreateBuffer(dev, &(VkBufferCreateInfo){ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = W * H * bpp,
		.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT }, NULL, &buf));
	vkGetBufferMemoryRequirements(dev, buf, &r);
	CHECK(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, r.size,
		mem_type(r.memoryTypeBits, 6) }, NULL, &mem));
	CHECK(vkBindBufferMemory(dev, buf, mem, 0));
	CHECK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, &px));
	vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &(VkBufferImageCopy){
		.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { W, H, 1 } });
	return px;
}

static void begin(void)
{
	CHECK(vkBeginCommandBuffer(cb, &(VkCommandBufferBeginInfo){ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }));
}

static void submit(VkSemaphore wait, VkSemaphore signal)
{
	VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	CHECK(vkEndCommandBuffer(cb));
	CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){ VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, !!wait, &wait, &stage,
		1, &cb, !!signal, &signal }, 0));
}

static void send_share(int sock, const struct share *s, int *fds)
{
	char ctl[CMSG_SPACE(2 * sizeof(int))] = {};
	struct iovec iov = { (void *)s, sizeof(*s) };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof(ctl) };
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(2 * sizeof(int));
	memcpy(CMSG_DATA(c), fds, 2 * sizeof(int));
	if (sendmsg(sock, &m, 0) != sizeof(*s)) exit(1);
	close(fds[0]); close(fds[1]);
}

static int recv_share(int sock, struct share *s, int *fds)
{
	char ctl[CMSG_SPACE(2 * sizeof(int))];
	struct iovec iov = { s, sizeof(*s) };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof(ctl) };
	if (recvmsg(sock, &m, 0) != sizeof(*s)) return -1;
	memcpy(fds, CMSG_DATA(CMSG_FIRSTHDR(&m)), 2 * sizeof(int));
	return 0;
}

static void producer(int sock)
{
	init_vulkan();
	PFN(GetMemoryFdKHR); PFN(GetSemaphoreFdKHR);
	for (unsigned f = 0; f < sizeof(formats) / sizeof(*formats); f++) {
		VkDrmFormatModifierPropertiesEXT mods[16];
		VkDrmFormatModifierPropertiesListEXT list = { VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT, NULL, 16, mods };
		vkGetPhysicalDeviceFormatProperties2(phys, formats[f].fmt, &(VkFormatProperties2){ VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &list });
		for (unsigned i = 0; i < list.drmFormatModifierCount; i++) {
			struct share s = { .modifier = mods[i].drmFormatModifier };
			VkDeviceMemory mem; VkSemaphore sem; int fds[2]; char ack;
			VkImage img = make_image(formats[f].fmt, &s.modifier, NULL, -1, &mem);
			vkGetImageSubresourceLayout(dev, img, &(VkImageSubresource){ VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT }, &s.layout);
			CHECK(vkCreateSemaphore(dev, &(VkSemaphoreCreateInfo){ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
				&(VkExportSemaphoreCreateInfo){ VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, NULL, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT } }, NULL, &sem));
			begin();
			cmd_draw(img, formats[f].fmt);
			barrier(img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, 0, VK_QUEUE_FAMILY_FOREIGN_EXT);
			submit(0, sem);
			CHECK(GetMemoryFdKHR(dev, &(VkMemoryGetFdInfoKHR){ VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, NULL, mem, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT }, &fds[0]));
			CHECK(GetSemaphoreFdKHR(dev, &(VkSemaphoreGetFdInfoKHR){ VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, NULL, sem, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT }, &fds[1]));
			s.size = lseek(fds[0], 0, SEEK_END);
			if (fds[1] < 0 || write(sock, &f, sizeof(f)) != sizeof(f)) exit(1);
			send_share(sock, &s, fds);
			/* the dma-buf must keep the memory alive */
			CHECK(vkQueueWaitIdle(queue));
			vkDestroyImage(dev, img, NULL); vkFreeMemory(dev, mem, NULL);
			if (read(sock, &ack, 1) != 1) exit(1);
		}
	}
	exit(0);
}

static int consumer(int sock)
{
	int bad = 0; unsigned f;
	init_vulkan();
	PFN(ImportSemaphoreFdKHR);
	while (read(sock, &f, sizeof(f)) == sizeof(f)) {
		struct share s; int fds[2]; VkDeviceMemory mem, refmem; VkSemaphore sem;
		int bpp = formats[f].bpp;
		if (recv_share(sock, &s, fds)) return 1;
		int keep = dup(fds[0]);
		VkImage img = make_image(formats[f].fmt, &s.modifier, &s.layout, fds[0], &mem);
		VkImage ref = make_image(formats[f].fmt, NULL, NULL, -1, &refmem);
		CHECK(vkCreateSemaphore(dev, &(VkSemaphoreCreateInfo){ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO }, NULL, &sem));
		CHECK(ImportSemaphoreFdKHR(dev, &(VkImportSemaphoreFdInfoKHR){ VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR, NULL, sem,
			VK_SEMAPHORE_IMPORT_TEMPORARY_BIT, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT, fds[1] }));
		begin();
		barrier(img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_FOREIGN_EXT, 0);
		cmd_draw(ref, formats[f].fmt);
		barrier(ref, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, -1, -1);
		unsigned char *a = cmd_read(img, bpp), *b = cmd_read(ref, bpp);
		submit(sem, 0);
		CHECK(vkQueueWaitIdle(queue));
		int ok = !memcmp(a, b, W * H * bpp) && memcmp(b, b + bpp, bpp);
		const char *cpu = "";
		unsigned char *map = mmap(NULL, s.size, PROT_READ, MAP_SHARED, keep, 0);
		if (s.modifier) {
			if (map != MAP_FAILED) { cpu = ", but can be mapped"; ok = 0; }
		} else {
			cpu = ", mmap ok";
			for (int y = 0; y < H && map != MAP_FAILED; y++)
				if (memcmp(map + s.layout.offset + y * s.layout.rowPitch, b + y * W * bpp, W * bpp)) map = MAP_FAILED;
			if (map == MAP_FAILED) { cpu = ", mmap WRONG"; ok = 0; }
		}
		printf("%-12s modifier %016lx pitch %5lu: %s%s\n", formats[f].name, s.modifier, s.layout.rowPitch, ok ? "ok" : "WRONG", cpu);
		bad += !ok;
		close(keep);
		if (write(sock, "x", 1) != 1) break;
	}
	return bad;
}

int main(void)
{
	int s[2], status;
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, s)) return 1;
	if (!fork()) { close(s[1]); producer(s[0]); }
	close(s[0]);
	int bad = consumer(s[1]);
	close(s[1]);
	wait(&status);
	if (status) printf("the producer failed\n");
	return bad || status;
}

/* Checks VK_EXT_depth_clip_control: draws at depth -0.5 with negativeOneToOne set in the
 * pipeline, for all combinations of the ways to give the viewport and to set the flag.
 * Runs on Linux (Venus) and natively on Windows.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "clip_vert.h"
#include "clip_frag.h"

#define CHECK(x) do { VkResult r_ = (x); if (r_) { printf("%s: %d\n", #x, r_); exit(1); } } while (0)
#define SZ 16

int main(void)
{
	VkInstance inst; VkPhysicalDevice phys; VkDevice dev; VkQueue queue; uint32_t n = 1;
	VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
	CHECK(vkCreateInstance(&(VkInstanceCreateInfo){ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
		.pApplicationInfo = &app }, NULL, &inst));
	vkEnumeratePhysicalDevices(inst, &n, &phys);
	if (!n) { printf("no Vulkan device\n"); exit(1); }
	VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(phys, &props);
	printf("%s\n", props.deviceName);

	VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3 = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT,
		.extendedDynamicState3DepthClipNegativeOneToOne = 1 };
	VkPhysicalDeviceDepthClipControlFeaturesEXT clipf = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT, &eds3, 1 };
	VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
		&clipf, .dynamicRendering = 1, .synchronization2 = 1 };
	float prio = 1;
	const char *exts[] = { "VK_EXT_depth_clip_control", "VK_EXT_extended_dynamic_state3" };
	VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
		.pQueuePriorities = &prio };
	CHECK(vkCreateDevice(phys, &(VkDeviceCreateInfo){ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13,
		.queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .enabledExtensionCount = 2,
		.ppEnabledExtensionNames = exts }, NULL, &dev));
	vkGetDeviceQueue(dev, 0, 0, &queue);
	PFN_vkCmdSetDepthClipNegativeOneToOneEXT set_clip = (void *)vkGetDeviceProcAddr(dev,
		"vkCmdSetDepthClipNegativeOneToOneEXT");

	VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(phys, &mp);
	VkImage img; VkImageView view; VkBuffer buf; VkDeviceMemory imem, bmem; VkMemoryRequirements r;
	VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
	CHECK(vkCreateImage(dev, &(VkImageCreateInfo){ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
		.imageType = VK_IMAGE_TYPE_2D, .format = fmt, .extent = { SZ, SZ, 1 }, .mipLevels = 1,
		.arrayLayers = 1, .samples = 1,
		.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT }, NULL, &img));
	vkGetImageMemoryRequirements(dev, img, &r);
	CHECK(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.allocationSize = r.size, .memoryTypeIndex = __builtin_ctz(r.memoryTypeBits) }, NULL, &imem));
	CHECK(vkBindImageMemory(dev, img, imem, 0));
	VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	CHECK(vkCreateImageView(dev, &(VkImageViewCreateInfo){ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
		.image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
		.subresourceRange = range }, NULL, &view));
	CHECK(vkCreateBuffer(dev, &(VkBufferCreateInfo){ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
		.size = SZ * SZ * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT }, NULL, &buf));
	vkGetBufferMemoryRequirements(dev, buf, &r);
	uint32_t type = 0;
	while (!(r.memoryTypeBits >> type & 1) || (mp.memoryTypes[type].propertyFlags & 6) != 6) type++;
	CHECK(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.allocationSize = r.size, .memoryTypeIndex = type }, NULL, &bmem));
	CHECK(vkBindBufferMemory(dev, buf, bmem, 0));
	unsigned char *px; CHECK(vkMapMemory(dev, bmem, 0, VK_WHOLE_SIZE, 0, (void **)&px));

	VkShaderModule vs, fs; VkPipelineLayout layout; VkCommandPool pool; VkCommandBuffer cb;
	CHECK(vkCreateShaderModule(dev, &(VkShaderModuleCreateInfo){ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = sizeof(clip_vert), .pCode = clip_vert }, NULL, &vs));
	CHECK(vkCreateShaderModule(dev, &(VkShaderModuleCreateInfo){ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = sizeof(clip_frag), .pCode = clip_frag }, NULL, &fs));
	CHECK(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
		VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }, NULL, &layout));
	CHECK(vkCreateCommandPool(dev, &(VkCommandPoolCreateInfo){ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT }, NULL, &pool));
	CHECK(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){
		VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
		.commandBufferCount = 1 }, &cb));

	int bad = 0;
	/* viewport: 0 static, 1 dynamic, 2 dynamic with count; flag: 0 pipeline, 1 dynamic */
	for (int vp = 0; vp < 3; vp++) for (int dynflag = 0; dynflag < 2; dynflag++) {
		VkViewport viewport = { 0, 0, SZ, SZ, 0, 1 }; VkRect2D scissor = { .extent = { SZ, SZ } };
		VkPipelineShaderStageCreateInfo stages[] = {
			{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
			{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" } };
		VkPipelineViewportDepthClipControlCreateInfoEXT clip = {
			VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT, NULL, VK_TRUE };
		VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
			dynflag ? NULL : &clip, 0, vp == 2 ? 0 : 1, &viewport, vp == 2 ? 0 : 1, &scissor };
		VkDynamicState dyn[3]; uint32_t ndyn = 0;
		if (vp == 1) { dyn[ndyn++] = VK_DYNAMIC_STATE_VIEWPORT; dyn[ndyn++] = VK_DYNAMIC_STATE_SCISSOR; }
		if (vp == 2) { dyn[ndyn++] = VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT; dyn[ndyn++] = VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT; }
		if (dynflag) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE_EXT;
		VkPipelineColorBlendAttachmentState att = { .colorWriteMask = 15 };
		VkPipeline pipe;
		CHECK(vkCreateGraphicsPipelines(dev, 0, 1, &(VkGraphicsPipelineCreateInfo){
			VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
			&(VkPipelineRenderingCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
				.colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt },
			.stageCount = 2, .pStages = stages,
			.pVertexInputState = &(VkPipelineVertexInputStateCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO },
			.pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST },
			.pViewportState = &vps,
			.pRasterizationState = &(VkPipelineRasterizationStateCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1 },
			.pMultisampleState = &(VkPipelineMultisampleStateCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = 1 },
			.pColorBlendState = &(VkPipelineColorBlendStateCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &att },
			.pDynamicState = &(VkPipelineDynamicStateCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn, .pDynamicStates = dyn },
			.layout = layout }, NULL, &pipe));

		CHECK(vkBeginCommandBuffer(cb, &(VkCommandBufferBeginInfo){ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }));
		VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0,
			VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
			VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, -1, -1, img, range };
		vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b);
		VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view,
			.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE };
		vkCmdBeginRendering(cb, &(VkRenderingInfo){ VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = scissor,
			.layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca });
		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
		if (vp == 1) { vkCmdSetViewport(cb, 0, 1, &viewport); vkCmdSetScissor(cb, 0, 1, &scissor); }
		if (vp == 2) { vkCmdSetViewportWithCount(cb, 1, &viewport); vkCmdSetScissorWithCount(cb, 1, &scissor); }
		if (dynflag) set_clip(cb, VK_TRUE);
		vkCmdDraw(cb, 3, 1, 0, 0);
		vkCmdEndRendering(cb);
		b.srcAccessMask = b.dstAccessMask; b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		b.oldLayout = b.newLayout; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
		vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &(VkBufferImageCopy){
			.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { SZ, SZ, 1 } });
		CHECK(vkEndCommandBuffer(cb));
		CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){ VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb }, 0));
		CHECK(vkQueueWaitIdle(queue));
		unsigned char *p = px + (SZ * SZ / 2 + SZ / 2) * 4;
		int ok = p[0] == 255 && p[1] >= 63 && p[1] <= 65; /* depth 0.25 */
		printf("viewport %-10s flag %-8s: %s (%d %d)\n", (char *[]){ "static", "dynamic", "with count" }[vp],
		       dynflag ? "dynamic" : "pipeline", ok ? "ok" : "WRONG", p[0], p[1]);
		bad += !ok;
		vkDestroyPipeline(dev, pipe, NULL);
	}
	return !!bad;
}

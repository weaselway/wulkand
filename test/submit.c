/* Time from a small submit until the CPU knows that it is done, for each way to submit.
 * "submit hang" leaves a submit that waits for a timeline semaphore nobody signals, to
 * test that the host cleans up after a killed program.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define CHECK(x) do { VkResult r_ = (x); if (r_) { printf("%s:%d: %d\n", __func__, __LINE__, r_); exit(1); } } while (0)
#define COUNT 3000

static double now_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static int compare(const void *a, const void *b)
{
	const double x = *(const double *)a, y = *(const double *)b;
	return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
	const int hang = argc > 1 && !strcmp(argv[1], "hang");
	VkInstance inst; VkPhysicalDevice phys; VkDevice dev; VkQueue queue;
	uint32_t n = 1; float prio = 1;
	CHECK(vkCreateInstance(&(VkInstanceCreateInfo){ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
		.pApplicationInfo = &(VkApplicationInfo){ VK_STRUCTURE_TYPE_APPLICATION_INFO,
			.apiVersion = VK_API_VERSION_1_3 } }, NULL, &inst));
	vkEnumeratePhysicalDevices(inst, &n, &phys);
	if (!n) { printf("no Vulkan device\n"); return 1; }
	VkPhysicalDeviceVulkan12Features f12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
		.timelineSemaphore = 1 };
	VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
		&f12, .synchronization2 = 1 };
	CHECK(vkCreateDevice(phys, &(VkDeviceCreateInfo){ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13,
		.queueCreateInfoCount = 1, .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
			VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio } },
		NULL, &dev));
	vkGetDeviceQueue(dev, 0, 0, &queue);

	VkBuffer buffer; VkDeviceMemory memory; VkMemoryRequirements reqs;
	CHECK(vkCreateBuffer(dev, &(VkBufferCreateInfo){ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
		.size = 4096, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT }, NULL, &buffer));
	vkGetBufferMemoryRequirements(dev, buffer, &reqs);
	CHECK(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.allocationSize = reqs.size, .memoryTypeIndex = __builtin_ctz(reqs.memoryTypeBits) },
		NULL, &memory));
	CHECK(vkBindBufferMemory(dev, buffer, memory, 0));

	VkCommandPool pool; VkCommandBuffer cb;
	CHECK(vkCreateCommandPool(dev, &(VkCommandPoolCreateInfo){
		VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO }, NULL, &pool));
	CHECK(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){
		VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1 }, &cb));
	CHECK(vkBeginCommandBuffer(cb, &(VkCommandBufferBeginInfo){ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }));
	vkCmdFillBuffer(cb, buffer, 0, VK_WHOLE_SIZE, 7);
	CHECK(vkEndCommandBuffer(cb));

	VkFence fence; VkSemaphore timeline;
	CHECK(vkCreateFence(dev, &(VkFenceCreateInfo){ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }, NULL, &fence));
	CHECK(vkCreateSemaphore(dev, &(VkSemaphoreCreateInfo){ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
		&(VkSemaphoreTypeCreateInfo){ VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
			.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE } }, NULL, &timeline));
	uint64_t value = 0;

	if (hang) {
		const VkSemaphoreSubmitInfo wait = { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
			.semaphore = timeline, .value = 1000000, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT };
		CHECK(vkQueueSubmit2(queue, 1, &(VkSubmitInfo2){ VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
			.waitSemaphoreInfoCount = 1, .pWaitSemaphoreInfos = &wait,
			.commandBufferInfoCount = 1, .pCommandBufferInfos = &(VkCommandBufferSubmitInfo){
				VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb } }, fence));
		printf("waiting: %d\n", vkWaitForFences(dev, 1, &fence, 1, 100000000));
		fflush(stdout);
		pause();
	}

	static const char *names[] = { "vkQueueSubmit", "vkQueueSubmit, timeline", "vkQueueSubmit2",
		"vkQueueSubmit2, timeline" };
	static double times[COUNT];
	for (int kind = 0; kind < 4; kind++) {
		for (int i = 0; i < COUNT; i++) {
			const double start = now_us();
			value++;
			if (kind < 2) {
				const VkTimelineSemaphoreSubmitInfo values = {
					VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
					.signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &value };
				CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){ VK_STRUCTURE_TYPE_SUBMIT_INFO,
					kind ? &values : NULL, .commandBufferCount = 1, .pCommandBuffers = &cb,
					.signalSemaphoreCount = kind, .pSignalSemaphores = &timeline }, fence));
			} else {
				CHECK(vkQueueSubmit2(queue, 1, &(VkSubmitInfo2){ VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
					.commandBufferInfoCount = 1, .pCommandBufferInfos = &(VkCommandBufferSubmitInfo){
						VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb },
					.signalSemaphoreInfoCount = kind - 2, .pSignalSemaphoreInfos = &(VkSemaphoreSubmitInfo){
						VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = timeline, .value = value,
						.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT } }, fence));
			}
			CHECK(vkWaitForFences(dev, 1, &fence, 1, UINT64_MAX));
			times[i] = now_us() - start;
			CHECK(vkResetFences(dev, 1, &fence));
		}
		qsort(times, COUNT, sizeof(*times), compare);
		printf("%-26s median %6.0f us, 95%% %6.0f us\n", names[kind], times[COUNT / 2],
		       times[COUNT * 95 / 100]);
	}

	/* The ring thread of the host has gone to sleep by the time of the next submit. A query
	 * shows how much of the time that takes, without the GPU.
	 */
	for (int gap = 0; gap <= 8000; gap = gap ? gap * 2 : 500) {
		static double calls[300];
		for (int i = 0; i < 300; i++) {
			VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = {
				VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT };
			usleep(gap);
			double start = now_us();
			vkGetPhysicalDeviceMemoryProperties2(phys, &(VkPhysicalDeviceMemoryProperties2){
				VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &budget });
			calls[i] = now_us() - start;
			usleep(gap);
			start = now_us();
			CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){ VK_STRUCTURE_TYPE_SUBMIT_INFO,
				.commandBufferCount = 1, .pCommandBuffers = &cb }, fence));
			CHECK(vkWaitForFences(dev, 1, &fence, 1, UINT64_MAX));
			times[i] = now_us() - start;
			CHECK(vkResetFences(dev, 1, &fence));
		}
		qsort(times, 300, sizeof(*times), compare);
		qsort(calls, 300, sizeof(*calls), compare);
		printf("after %4d us idle:         median %6.0f us, 95%% %6.0f us, a query %4.0f us, 95%% %4.0f us\n",
		       gap, times[150], times[285], calls[150], calls[285]);
	}
	return 0;
}

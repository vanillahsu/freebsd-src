/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Off-screen Vulkan 1.3 render-pass clear and readback verification for Mesa
 * v3dv on Raspberry Pi 5.
 *
 * NOTE: This test verifies render pass clear and image-to-buffer readback
 * only; it does not draw shaders, vertices, or triangles.
 *
 * Build on macOS:
 *   WITH_VULKAN=1 sh src/tools/rpi/mesa-rpi5/build.sh <work-dir>
 *   (packages vulkan/bin/vkgfxtest into rpi5-vulkan-test.txz)
 *
 * Required kernel tunables (before loading v3d.ko):
 *   hw.v3d.enable=1 hw.v3d.render_node=1
 *   hw.v3d.csd=1 hw.v3d.multisync=1 hw.v3d.tfu=1 hw.v3d.cpu_queue=1
 *
 * Usage on Pi 5 (from the directory above the unpacked vulkan/ directory):
 *   VK_ICD_FILENAMES=$PWD/vulkan/share/vulkan/icd.d/broadcom_icd.aarch64.json \
 *       ./vulkan/bin/vkgfxtest [-r word]
 *
 *   -r word   Require word to appear in the selected physical device name
 *             (default: prefer an integrated GPU whose name contains "V3D").
 *
 * Opens the Vulkan loader (libvulkan.so), which selects Mesa v3dv
 * (libvulkan_broadcom.so) on /dev/dri/renderD128 via the installed ICD JSON.
 * Override with VK_ICD_FILENAMES if testing an uninstalled build.
 *
 * Test flow:
 *   1. Enumerate physical devices and print name, type, API, and driver info.
 *   2. Select the integrated V3D GPU and a graphics-capable queue family.
 *   3. Create a 256x256 R8G8B8A8_UNORM off-screen image and host-visible
 *      readback buffer.
 *   4. Run a minimal render pass that clears the image to a known color,
 *      copy the image into the buffer, and wait on a fence with a 5 s timeout.
 *   5. Verify every pixel in the readback buffer matches the expected color.
 */

#include <sys/types.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <vulkan/vulkan.h>

#define	TEST_WIDTH	256u
#define	TEST_HEIGHT	256u
#define	FENCE_TIMEOUT	(5ULL * 1000ULL * 1000ULL * 1000ULL)	/* 5 seconds */

/* Known clear color: RGBA (64, 128, 192, 255). */
#define	CLEAR_R		64u
#define	CLEAR_G		128u
#define	CLEAR_B		192u
#define	CLEAR_A		255u

static int failures;

#define	check(ok, ...) do {						\
	bool ok_ = (ok);						\
	printf("%s ", ok_ ? "PASS" : "FAIL");				\
	printf(__VA_ARGS__);						\
	printf("\n");							\
	fflush(stdout);							\
	if (!ok_)							\
		failures++;						\
} while (0)

static const char *
device_type_name(VkPhysicalDeviceType type)
{
	switch (type) {
	case VK_PHYSICAL_DEVICE_TYPE_OTHER:
		return ("other");
	case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
		return ("integrated GPU");
	case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
		return ("discrete GPU");
	case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
		return ("virtual GPU");
	case VK_PHYSICAL_DEVICE_TYPE_CPU:
		return ("CPU");
	default:
		return ("unknown");
	}
}

static uint32_t
find_memory_type(const VkPhysicalDeviceMemoryProperties *mem_props,
    uint32_t type_bits, VkMemoryPropertyFlags required,
    VkMemoryPropertyFlags preferred, bool *has_preferred)
{
	uint32_t i, fallback;

	fallback = UINT32_MAX;
	if (has_preferred != NULL)
		*has_preferred = false;

	for (i = 0; i < mem_props->memoryTypeCount; i++) {
		VkMemoryPropertyFlags flags;

		if ((type_bits & (1u << i)) == 0)
			continue;
		flags = mem_props->memoryTypes[i].propertyFlags;
		if ((flags & (required | preferred)) == (required | preferred)) {
			if (has_preferred != NULL)
				*has_preferred = true;
			return (i);
		}
		if (fallback == UINT32_MAX && (flags & required) == required)
			fallback = i;
	}
	return (fallback);
}

static uint32_t
find_graphics_queue_family(VkPhysicalDevice phys)
{
	VkQueueFamilyProperties *families;
	uint32_t count, i, selected;

	count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(phys, &count, NULL);
	if (count == 0)
		return (UINT32_MAX);

	families = calloc(count, sizeof(*families));
	if (families == NULL)
		return (UINT32_MAX);
	vkGetPhysicalDeviceQueueFamilyProperties(phys, &count, families);

	selected = UINT32_MAX;
	for (i = 0; i < count; i++) {
		if (families[i].queueCount > 0 &&
		    (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) {
			selected = i;
			break;
		}
	}
	free(families);
	return (selected);
}

static VkPhysicalDevice
select_physical_device(VkInstance instance, const char *req_word)
{
	VkPhysicalDevice *devs;
	VkPhysicalDevice selected;
	uint32_t count, i;

	count = 0;
	if (vkEnumeratePhysicalDevices(instance, &count, NULL) != VK_SUCCESS ||
	    count == 0) {
		check(false, "enumerate physical devices (none found)");
		return (VK_NULL_HANDLE);
	}

	devs = calloc(count, sizeof(*devs));
	if (devs == NULL) {
		check(false, "allocate physical device list");
		return (VK_NULL_HANDLE);
	}
	if (vkEnumeratePhysicalDevices(instance, &count, devs) != VK_SUCCESS) {
		free(devs);
		check(false, "enumerate physical devices");
		return (VK_NULL_HANDLE);
	}

	printf("physical devices: %u\n", count);
	selected = VK_NULL_HANDLE;
	for (i = 0; i < count; i++) {
		VkPhysicalDeviceDriverProperties drv_props;
		VkPhysicalDeviceProperties2 props2;
		const VkPhysicalDeviceProperties *p;
		bool is_igpu, match;

		memset(&drv_props, 0, sizeof(drv_props));
		drv_props.sType =
		    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;

		memset(&props2, 0, sizeof(props2));
		props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
		props2.pNext = &drv_props;

		vkGetPhysicalDeviceProperties2(devs[i], &props2);
		p = &props2.properties;

		printf("  [%u] %s (%s), API %u.%u.%u, driver %s (%s), "
		    "vendor %#x device %#x\n",
		    i, p->deviceName, device_type_name(p->deviceType),
		    VK_API_VERSION_MAJOR(p->apiVersion),
		    VK_API_VERSION_MINOR(p->apiVersion),
		    VK_API_VERSION_PATCH(p->apiVersion),
		    drv_props.driverName[0] != '\0' ?
		        drv_props.driverName : "unknown",
		    drv_props.driverInfo[0] != '\0' ?
		        drv_props.driverInfo : "unknown",
		    p->vendorID, p->deviceID);

		is_igpu = (p->deviceType ==
		    VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
		if (req_word != NULL) {
			match = strstr(p->deviceName, req_word) != NULL;
			if (match && selected == VK_NULL_HANDLE)
				selected = devs[i];
		} else {
			match = is_igpu &&
			    strstr(p->deviceName, "V3D") != NULL;
			if (match && selected == VK_NULL_HANDLE)
				selected = devs[i];
		}
	}
	free(devs);

	if (req_word != NULL) {
		check(selected != VK_NULL_HANDLE,
		    "selected device matching '%s'", req_word);
	} else {
		check(selected != VK_NULL_HANDLE,
		    "selected integrated V3D GPU");
	}
	return (selected);
}

static void
usage(void)
{
	fprintf(stderr, "usage: vkgfxtest [-r word]\n");
	exit(2);
}

int
main(int argc, char *argv[])
{
	VkApplicationInfo app_info;
	VkInstanceCreateInfo inst_info;
	VkInstance instance = VK_NULL_HANDLE;
	VkPhysicalDevice phys = VK_NULL_HANDLE;
	VkPhysicalDeviceMemoryProperties mem_props;
	VkDevice device = VK_NULL_HANDLE;
	VkQueue queue = VK_NULL_HANDLE;
	VkImage image = VK_NULL_HANDLE;
	VkDeviceMemory image_mem = VK_NULL_HANDLE;
	VkImageView image_view = VK_NULL_HANDLE;
	VkBuffer readback_buf = VK_NULL_HANDLE;
	VkDeviceMemory buf_mem = VK_NULL_HANDLE;
	VkRenderPass render_pass = VK_NULL_HANDLE;
	VkFramebuffer framebuffer = VK_NULL_HANDLE;
	VkCommandPool cmd_pool = VK_NULL_HANDLE;
	VkCommandBuffer cmd_buf = VK_NULL_HANDLE;
	VkFence fence = VK_NULL_HANDLE;
	VkResult res;
	VkDeviceSize buf_size;
	const char *req_word = NULL;
	uint32_t qfamily, mem_type;
	bool buf_coherent = false;
	bool fence_ok = false;
	int ch;

	while ((ch = getopt(argc, argv, "r:")) != -1) {
		switch (ch) {
		case 'r':
			req_word = optarg;
			break;
		default:
			usage();
		}
	}
	if (optind != argc)
		usage();

	buf_size = (VkDeviceSize)TEST_WIDTH * (VkDeviceSize)TEST_HEIGHT * 4u;

	memset(&app_info, 0, sizeof(app_info));
	app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app_info.pApplicationName = "vkgfxtest";
	app_info.applicationVersion = VK_MAKE_API_VERSION(0, 1, 0, 0);
	app_info.pEngineName = "vkgfxtest";
	app_info.engineVersion = VK_MAKE_API_VERSION(0, 1, 0, 0);
	app_info.apiVersion = VK_API_VERSION_1_3;

	memset(&inst_info, 0, sizeof(inst_info));
	inst_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	inst_info.pApplicationInfo = &app_info;

	res = vkCreateInstance(&inst_info, NULL, &instance);
	check(res == VK_SUCCESS, "vkCreateInstance (res=%d)", (int)res);
	if (res != VK_SUCCESS)
		goto out;

	phys = select_physical_device(instance, req_word);
	if (phys == VK_NULL_HANDLE)
		goto out;

	qfamily = find_graphics_queue_family(phys);
	check(qfamily != UINT32_MAX, "graphics queue family %u", qfamily);
	if (qfamily == UINT32_MAX)
		goto out;

	vkGetPhysicalDeviceMemoryProperties(phys, &mem_props);

	{
		float prio = 1.0f;
		VkDeviceQueueCreateInfo qinfo;
		VkDeviceCreateInfo dinfo;

		memset(&qinfo, 0, sizeof(qinfo));
		qinfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
		qinfo.queueFamilyIndex = qfamily;
		qinfo.queueCount = 1;
		qinfo.pQueuePriorities = &prio;

		memset(&dinfo, 0, sizeof(dinfo));
		dinfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
		dinfo.queueCreateInfoCount = 1;
		dinfo.pQueueCreateInfos = &qinfo;

		res = vkCreateDevice(phys, &dinfo, NULL, &device);
		check(res == VK_SUCCESS, "vkCreateDevice (res=%d)", (int)res);
		if (res != VK_SUCCESS)
			goto out;
	}

	vkGetDeviceQueue(device, qfamily, 0, &queue);

	/* Create off-screen RGBA8 color attachment image. */
	{
		VkImageCreateInfo iinfo;
		VkMemoryRequirements req;
		VkMemoryAllocateInfo ainfo;

		memset(&iinfo, 0, sizeof(iinfo));
		iinfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		iinfo.imageType = VK_IMAGE_TYPE_2D;
		iinfo.format = VK_FORMAT_R8G8B8A8_UNORM;
		iinfo.extent.width = TEST_WIDTH;
		iinfo.extent.height = TEST_HEIGHT;
		iinfo.extent.depth = 1;
		iinfo.mipLevels = 1;
		iinfo.arrayLayers = 1;
		iinfo.samples = VK_SAMPLE_COUNT_1_BIT;
		iinfo.tiling = VK_IMAGE_TILING_OPTIMAL;
		iinfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
		    VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		iinfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		iinfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

		res = vkCreateImage(device, &iinfo, NULL, &image);
		check(res == VK_SUCCESS, "vkCreateImage %ux%u RGBA8 (res=%d)",
		    TEST_WIDTH, TEST_HEIGHT, (int)res);
		if (res != VK_SUCCESS)
			goto out;

		vkGetImageMemoryRequirements(device, image, &req);
		mem_type = find_memory_type(&mem_props, req.memoryTypeBits,
		    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, NULL);
		if (mem_type == UINT32_MAX) {
			mem_type = find_memory_type(&mem_props,
			    req.memoryTypeBits, 0, 0, NULL);
		}
		check(mem_type != UINT32_MAX,
		    "image memory type %u", mem_type);
		if (mem_type == UINT32_MAX)
			goto out;

		memset(&ainfo, 0, sizeof(ainfo));
		ainfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		ainfo.allocationSize = req.size;
		ainfo.memoryTypeIndex = mem_type;

		res = vkAllocateMemory(device, &ainfo, NULL, &image_mem);
		check(res == VK_SUCCESS, "vkAllocateMemory image (res=%d)",
		    (int)res);
		if (res != VK_SUCCESS)
			goto out;

		res = vkBindImageMemory(device, image, image_mem, 0);
		check(res == VK_SUCCESS, "vkBindImageMemory (res=%d)",
		    (int)res);
		if (res != VK_SUCCESS)
			goto out;
	}

	/* Create image view for framebuffer attachment. */
	{
		VkImageViewCreateInfo vinfo;

		memset(&vinfo, 0, sizeof(vinfo));
		vinfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		vinfo.image = image;
		vinfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vinfo.format = VK_FORMAT_R8G8B8A8_UNORM;
		vinfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		vinfo.subresourceRange.baseMipLevel = 0;
		vinfo.subresourceRange.levelCount = 1;
		vinfo.subresourceRange.baseArrayLayer = 0;
		vinfo.subresourceRange.layerCount = 1;

		res = vkCreateImageView(device, &vinfo, NULL, &image_view);
		check(res == VK_SUCCESS, "vkCreateImageView (res=%d)",
		    (int)res);
		if (res != VK_SUCCESS)
			goto out;
	}

	/* Create host-visible readback buffer. */
	{
		VkBufferCreateInfo binfo;
		VkMemoryRequirements req;
		VkMemoryAllocateInfo ainfo;

		memset(&binfo, 0, sizeof(binfo));
		binfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		binfo.size = buf_size;
		binfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		binfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

		res = vkCreateBuffer(device, &binfo, NULL, &readback_buf);
		check(res == VK_SUCCESS, "vkCreateBuffer readback (res=%d)",
		    (int)res);
		if (res != VK_SUCCESS)
			goto out;

		vkGetBufferMemoryRequirements(device, readback_buf, &req);
		mem_type = find_memory_type(&mem_props, req.memoryTypeBits,
		    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
		    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &buf_coherent);
		check(mem_type != UINT32_MAX,
		    "readback memory type %u (coherent=%d)",
		    mem_type, buf_coherent ? 1 : 0);
		if (mem_type == UINT32_MAX)
			goto out;

		memset(&ainfo, 0, sizeof(ainfo));
		ainfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		ainfo.allocationSize = req.size;
		ainfo.memoryTypeIndex = mem_type;

		res = vkAllocateMemory(device, &ainfo, NULL, &buf_mem);
		check(res == VK_SUCCESS, "vkAllocateMemory buffer (res=%d)",
		    (int)res);
		if (res != VK_SUCCESS)
			goto out;

		res = vkBindBufferMemory(device, readback_buf, buf_mem, 0);
		check(res == VK_SUCCESS, "vkBindBufferMemory (res=%d)",
		    (int)res);
		if (res != VK_SUCCESS)
			goto out;
	}

	/* Create minimal render pass: clear -> store -> TRANSFER_SRC. */
	{
		VkAttachmentDescription color_att;
		VkAttachmentReference color_ref;
		VkSubpassDescription subpass;
		VkSubpassDependency dep;
		VkRenderPassCreateInfo rpinfo;

		memset(&color_att, 0, sizeof(color_att));
		color_att.format = VK_FORMAT_R8G8B8A8_UNORM;
		color_att.samples = VK_SAMPLE_COUNT_1_BIT;
		color_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		color_att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		color_att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		color_att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		color_att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

		memset(&color_ref, 0, sizeof(color_ref));
		color_ref.attachment = 0;
		color_ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

		memset(&subpass, 0, sizeof(subpass));
		subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		subpass.colorAttachmentCount = 1;
		subpass.pColorAttachments = &color_ref;

		memset(&dep, 0, sizeof(dep));
		dep.srcSubpass = 0;
		dep.dstSubpass = VK_SUBPASS_EXTERNAL;
		dep.srcStageMask =
		    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		dep.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
		dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		dep.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

		memset(&rpinfo, 0, sizeof(rpinfo));
		rpinfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
		rpinfo.attachmentCount = 1;
		rpinfo.pAttachments = &color_att;
		rpinfo.subpassCount = 1;
		rpinfo.pSubpasses = &subpass;
		rpinfo.dependencyCount = 1;
		rpinfo.pDependencies = &dep;

		res = vkCreateRenderPass(device, &rpinfo, NULL, &render_pass);
		check(res == VK_SUCCESS, "vkCreateRenderPass (res=%d)",
		    (int)res);
		if (res != VK_SUCCESS)
			goto out;
	}

	/* Create framebuffer. */
	{
		VkFramebufferCreateInfo fbinfo;

		memset(&fbinfo, 0, sizeof(fbinfo));
		fbinfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
		fbinfo.renderPass = render_pass;
		fbinfo.attachmentCount = 1;
		fbinfo.pAttachments = &image_view;
		fbinfo.width = TEST_WIDTH;
		fbinfo.height = TEST_HEIGHT;
		fbinfo.layers = 1;

		res = vkCreateFramebuffer(device, &fbinfo, NULL, &framebuffer);
		check(res == VK_SUCCESS, "vkCreateFramebuffer (res=%d)",
		    (int)res);
		if (res != VK_SUCCESS)
			goto out;
	}

	/* Create command pool, command buffer, and fence. */
	{
		VkCommandPoolCreateInfo cpinfo;
		VkCommandBufferAllocateInfo cbinfo;
		VkFenceCreateInfo finfo;

		memset(&cpinfo, 0, sizeof(cpinfo));
		cpinfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		cpinfo.queueFamilyIndex = qfamily;

		res = vkCreateCommandPool(device, &cpinfo, NULL, &cmd_pool);
		check(res == VK_SUCCESS, "vkCreateCommandPool (res=%d)",
		    (int)res);
		if (res != VK_SUCCESS)
			goto out;

		memset(&cbinfo, 0, sizeof(cbinfo));
		cbinfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		cbinfo.commandPool = cmd_pool;
		cbinfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cbinfo.commandBufferCount = 1;

		res = vkAllocateCommandBuffers(device, &cbinfo, &cmd_buf);
		check(res == VK_SUCCESS, "vkAllocateCommandBuffers (res=%d)",
		    (int)res);
		if (res != VK_SUCCESS)
			goto out;

		memset(&finfo, 0, sizeof(finfo));
		finfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;

		res = vkCreateFence(device, &finfo, NULL, &fence);
		check(res == VK_SUCCESS, "vkCreateFence (res=%d)", (int)res);
		if (res != VK_SUCCESS)
			goto out;
	}

	/* Record render pass clear + copy image to buffer + host barrier. */
	{
		VkCommandBufferBeginInfo begin_info;
		VkClearValue clear_val;
		VkRenderPassBeginInfo rp_begin;
		VkBufferImageCopy region;
		VkBufferMemoryBarrier buf_barrier;

		memset(&begin_info, 0, sizeof(begin_info));
		begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

		res = vkBeginCommandBuffer(cmd_buf, &begin_info);
		check(res == VK_SUCCESS, "vkBeginCommandBuffer (res=%d)",
		    (int)res);
		if (res != VK_SUCCESS)
			goto out;

		memset(&clear_val, 0, sizeof(clear_val));
		clear_val.color.float32[0] = (float)CLEAR_R / 255.0f;
		clear_val.color.float32[1] = (float)CLEAR_G / 255.0f;
		clear_val.color.float32[2] = (float)CLEAR_B / 255.0f;
		clear_val.color.float32[3] = (float)CLEAR_A / 255.0f;

		memset(&rp_begin, 0, sizeof(rp_begin));
		rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
		rp_begin.renderPass = render_pass;
		rp_begin.framebuffer = framebuffer;
		rp_begin.renderArea.offset.x = 0;
		rp_begin.renderArea.offset.y = 0;
		rp_begin.renderArea.extent.width = TEST_WIDTH;
		rp_begin.renderArea.extent.height = TEST_HEIGHT;
		rp_begin.clearValueCount = 1;
		rp_begin.pClearValues = &clear_val;

		vkCmdBeginRenderPass(cmd_buf, &rp_begin,
		    VK_SUBPASS_CONTENTS_INLINE);
		vkCmdEndRenderPass(cmd_buf);

		memset(&region, 0, sizeof(region));
		region.bufferOffset = 0;
		region.bufferRowLength = 0;
		region.bufferImageHeight = 0;
		region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.imageSubresource.mipLevel = 0;
		region.imageSubresource.baseArrayLayer = 0;
		region.imageSubresource.layerCount = 1;
		region.imageOffset.x = 0;
		region.imageOffset.y = 0;
		region.imageOffset.z = 0;
		region.imageExtent.width = TEST_WIDTH;
		region.imageExtent.height = TEST_HEIGHT;
		region.imageExtent.depth = 1;

		vkCmdCopyImageToBuffer(cmd_buf, image,
		    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback_buf,
		    1, &region);

		memset(&buf_barrier, 0, sizeof(buf_barrier));
		buf_barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
		buf_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		buf_barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
		buf_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		buf_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		buf_barrier.buffer = readback_buf;
		buf_barrier.offset = 0;
		buf_barrier.size = buf_size;

		vkCmdPipelineBarrier(cmd_buf,
		    VK_PIPELINE_STAGE_TRANSFER_BIT,
		    VK_PIPELINE_STAGE_HOST_BIT,
		    0, 0, NULL, 1, &buf_barrier, 0, NULL);

		res = vkEndCommandBuffer(cmd_buf);
		check(res == VK_SUCCESS, "vkEndCommandBuffer (res=%d)",
		    (int)res);
		if (res != VK_SUCCESS)
			goto out;
	}

	/* Submit and wait with a finite 5-second timeout. */
	{
		VkSubmitInfo submit;

		memset(&submit, 0, sizeof(submit));
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit.commandBufferCount = 1;
		submit.pCommandBuffers = &cmd_buf;

		res = vkQueueSubmit(queue, 1, &submit, fence);
		check(res == VK_SUCCESS, "vkQueueSubmit (res=%d)", (int)res);
		if (res != VK_SUCCESS)
			goto out;

		res = vkWaitForFences(device, 1, &fence, VK_TRUE,
		    FENCE_TIMEOUT);
		fence_ok = (res == VK_SUCCESS);
		check(fence_ok, "vkWaitForFences 5s timeout (res=%d)",
		    (int)res);
		if (!fence_ok)
			goto out;
	}

	/* Map readback buffer and verify every pixel. */
	{
		void *mapped = NULL;
		const uint8_t *px;
		const uint8_t expected[4] = {
			CLEAR_R, CLEAR_G, CLEAR_B, CLEAR_A
		};
		uint32_t x, y, bad = 0;
		uint32_t first_x = 0, first_y = 0;
		uint8_t first_px[4] = { 0, 0, 0, 0 };

		res = vkMapMemory(device, buf_mem, 0, buf_size, 0, &mapped);
		check(res == VK_SUCCESS, "vkMapMemory (res=%d)", (int)res);
		if (res != VK_SUCCESS)
			goto out;

		if (!buf_coherent) {
			VkMappedMemoryRange range;

			memset(&range, 0, sizeof(range));
			range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
			range.memory = buf_mem;
			range.offset = 0;
			range.size = VK_WHOLE_SIZE;
			vkInvalidateMappedMemoryRanges(device, 1, &range);
		}

		px = (const uint8_t *)mapped;
		for (y = 0; y < TEST_HEIGHT; y++) {
			for (x = 0; x < TEST_WIDTH; x++) {
				const uint8_t *p =
				    px + ((size_t)y * TEST_WIDTH + x) * 4u;
				int dr = abs((int)p[0] - (int)expected[0]);
				int dg = abs((int)p[1] - (int)expected[1]);
				int db = abs((int)p[2] - (int)expected[2]);
				int da = abs((int)p[3] - (int)expected[3]);

				if (dr > 1 || dg > 1 || db > 1 || da > 1) {
					if (bad == 0) {
						first_x = x;
						first_y = y;
						memcpy(first_px, p, 4);
					}
					bad++;
				}
			}
		}

		vkUnmapMemory(device, buf_mem);

		if (bad == 0) {
			check(true, "readback %ux%u cleared to "
			    "RGBA(%u,%u,%u,%u)", TEST_WIDTH, TEST_HEIGHT,
			    CLEAR_R, CLEAR_G, CLEAR_B, CLEAR_A);
		} else {
			check(false, "readback %u/%u bad pixels; first at "
			    "(%u,%u) got RGBA(%u,%u,%u,%u) expected "
			    "RGBA(%u,%u,%u,%u)",
			    bad, TEST_WIDTH * TEST_HEIGHT, first_x, first_y,
			    first_px[0], first_px[1], first_px[2], first_px[3],
			    CLEAR_R, CLEAR_G, CLEAR_B, CLEAR_A);
		}
	}

out:
	if (device != VK_NULL_HANDLE && fence_ok)
		vkDeviceWaitIdle(device);
	if (fence != VK_NULL_HANDLE)
		vkDestroyFence(device, fence, NULL);
	if (cmd_pool != VK_NULL_HANDLE)
		vkDestroyCommandPool(device, cmd_pool, NULL);
	if (framebuffer != VK_NULL_HANDLE)
		vkDestroyFramebuffer(device, framebuffer, NULL);
	if (render_pass != VK_NULL_HANDLE)
		vkDestroyRenderPass(device, render_pass, NULL);
	if (readback_buf != VK_NULL_HANDLE)
		vkDestroyBuffer(device, readback_buf, NULL);
	if (buf_mem != VK_NULL_HANDLE)
		vkFreeMemory(device, buf_mem, NULL);
	if (image_view != VK_NULL_HANDLE)
		vkDestroyImageView(device, image_view, NULL);
	if (image != VK_NULL_HANDLE)
		vkDestroyImage(device, image, NULL);
	if (image_mem != VK_NULL_HANDLE)
		vkFreeMemory(device, image_mem, NULL);
	if (device != VK_NULL_HANDLE)
		vkDestroyDevice(device, NULL);
	if (instance != VK_NULL_HANDLE)
		vkDestroyInstance(instance, NULL);

	printf("failures: %d\n", failures);
	return (failures != 0);
}

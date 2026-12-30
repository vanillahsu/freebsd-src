/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Minimal Vulkan 1.3 Wayland WSI swapchain verification for Mesa v3dv on
 * Raspberry Pi 5.
 *
 * Build on macOS:
 *   WITH_VULKAN=1 sh src/tools/rpi/mesa-rpi5/build.sh <work-dir>
 *   (packages vulkan/bin/vkwsi into rpi5-vulkan-test.txz)
 *
 * Required kernel tunables (before loading v3d.ko):
 *   hw.v3d.enable=1 hw.v3d.render_node=1
 *   hw.v3d.csd=1 hw.v3d.multisync=1 hw.v3d.tfu=1 hw.v3d.cpu_queue=1
 *
 * Usage on Pi 5 (from the directory above the unpacked vulkan/ directory):
 *   VK_ICD_FILENAMES=$PWD/vulkan/share/vulkan/icd.d/broadcom_icd.aarch64.json \
 *       ./vulkan/bin/vkwsi [-n frames] [-r word]
 *
 *   -n frames   Number of frames to acquire, clear, and present (default: 60).
 *   -r word     Require word to appear in the selected physical device name
 *               (default: prefer an integrated GPU whose name contains "V3D").
 *
 * Test flow:
 *   1. Connect to the Wayland compositor and create a 320x240 xdg_toplevel
 *      window.
 *   2. Create a Vulkan 1.3 instance with VK_KHR_surface and
 *      VK_KHR_wayland_surface, and create a VkSurfaceKHR for the window.
 *   3. Select the integrated V3D GPU supporting both graphics and present.
 *   4. Create a swapchain (preferring FIFO present mode), clear each acquired
 *      image via a minimal render pass, and present for N frames using finite
 *      5-second timeouts.
 *   5. Clean up Vulkan and Wayland resources in reverse order.
 */

#include <sys/types.h>

#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"

#define	VK_USE_PLATFORM_WAYLAND_KHR
#include <vulkan/vulkan.h>

#define	DEFAULT_WIDTH	320
#define	DEFAULT_HEIGHT	240
#define	DEFAULT_FRAMES	60
#define	TIMEOUT_NS	(5ULL * 1000ULL * 1000ULL * 1000ULL)	/* 5 seconds */

static struct wl_compositor *compositor;
static struct xdg_wm_base *shell;
static int win_width = DEFAULT_WIDTH;
static int win_height = DEFAULT_HEIGHT;
static bool configured;
static bool closed;
static volatile sig_atomic_t stop;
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

static void
on_signal(int sig __unused)
{
	stop = 1;
}

static void
wm_ping(void *data __unused, struct xdg_wm_base *base, uint32_t serial)
{
	xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener shell_listener = {
	.ping = wm_ping
};

static void
registry_global(void *data __unused, struct wl_registry *reg, uint32_t name,
    const char *interface, uint32_t version __unused)
{
	if (strcmp(interface, "wl_compositor") == 0) {
		compositor = wl_registry_bind(reg, name,
		    &wl_compositor_interface, 1);
	} else if (strcmp(interface, "xdg_wm_base") == 0) {
		shell = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(shell, &shell_listener, NULL);
	}
}

static void
registry_global_remove(void *data __unused, struct wl_registry *reg __unused,
    uint32_t name __unused)
{
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove
};

static void
surface_configure(void *data __unused, struct xdg_surface *surface,
    uint32_t serial)
{
	xdg_surface_ack_configure(surface, serial);
	configured = true;
}

static const struct xdg_surface_listener surface_listener = {
	.configure = surface_configure
};

static void
toplevel_configure(void *data __unused, struct xdg_toplevel *top __unused,
    int32_t w, int32_t h, struct wl_array *states __unused)
{
	if (w > 0 && h > 0) {
		win_width = w;
		win_height = h;
	}
}

static void
toplevel_close(void *data __unused, struct xdg_toplevel *top __unused)
{
	closed = true;
}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = toplevel_configure,
	.close = toplevel_close
};

/* Handle pending Wayland events, waiting up to ms milliseconds for more. */
static bool
wl_events(struct wl_display *display, int ms)
{
	struct pollfd fd;

	fd.fd = wl_display_get_fd(display);
	fd.events = POLLIN;

	while (wl_display_prepare_read(display) != 0) {
		if (wl_display_dispatch_pending(display) == -1)
			return (false);
	}
	wl_display_flush(display);
	if (poll(&fd, 1, ms) > 0) {
		if (wl_display_read_events(display) == -1)
			return (false);
	} else {
		wl_display_cancel_read(display);
	}
	return (wl_display_dispatch_pending(display) != -1);
}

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

static bool
find_queue_families(VkPhysicalDevice phys, VkSurfaceKHR surface,
    uint32_t *gfx_out, uint32_t *present_out)
{
	VkQueueFamilyProperties *families;
	uint32_t count, i, gfx, present;

	count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(phys, &count, NULL);
	if (count == 0)
		return (false);

	families = calloc(count, sizeof(*families));
	if (families == NULL)
		return (false);
	vkGetPhysicalDeviceQueueFamilyProperties(phys, &count, families);

	gfx = UINT32_MAX;
	present = UINT32_MAX;
	for (i = 0; i < count; i++) {
		VkBool32 can_present = VK_FALSE;
		bool can_gfx;

		if (families[i].queueCount == 0)
			continue;
		can_gfx = (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
		if (vkGetPhysicalDeviceSurfaceSupportKHR(phys, i, surface,
		    &can_present) != VK_SUCCESS)
			can_present = VK_FALSE;

		if (can_gfx && can_present) {
			gfx = i;
			present = i;
			break;
		}
		if (can_gfx && gfx == UINT32_MAX)
			gfx = i;
		if (can_present && present == UINT32_MAX)
			present = i;
	}
	free(families);

	if (gfx == UINT32_MAX || present == UINT32_MAX)
		return (false);
	*gfx_out = gfx;
	*present_out = present;
	return (true);
}

static VkPhysicalDevice
select_physical_device(VkInstance instance, VkSurfaceKHR surface,
    const char *req_word, uint32_t *gfx_qfamily, uint32_t *present_qfamily)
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
		uint32_t gfx, present;
		bool is_igpu, has_queues, match;

		memset(&drv_props, 0, sizeof(drv_props));
		drv_props.sType =
		    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;

		memset(&props2, 0, sizeof(props2));
		props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
		props2.pNext = &drv_props;

		vkGetPhysicalDeviceProperties2(devs[i], &props2);
		p = &props2.properties;

		has_queues = find_queue_families(devs[i], surface,
		    &gfx, &present);

		printf("  [%u] %s (%s), API %u.%u.%u, driver %s (%s), "
		    "gfx+present=%s\n",
		    i, p->deviceName, device_type_name(p->deviceType),
		    VK_API_VERSION_MAJOR(p->apiVersion),
		    VK_API_VERSION_MINOR(p->apiVersion),
		    VK_API_VERSION_PATCH(p->apiVersion),
		    drv_props.driverName[0] != '\0' ?
			drv_props.driverName : "unknown",
		    drv_props.driverInfo[0] != '\0' ?
			drv_props.driverInfo : "unknown",
		    has_queues ? "yes" : "no");

		if (!has_queues || selected != VK_NULL_HANDLE)
			continue;

		is_igpu = (p->deviceType ==
		    VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
		if (req_word != NULL)
			match = strstr(p->deviceName, req_word) != NULL;
		else
			match = is_igpu && strstr(p->deviceName, "V3D") != NULL;

		if (match) {
			selected = devs[i];
			*gfx_qfamily = gfx;
			*present_qfamily = present;
		}
	}
	free(devs);

	if (req_word != NULL) {
		check(selected != VK_NULL_HANDLE,
		    "selected device matching '%s' with graphics+present",
		    req_word);
	} else {
		check(selected != VK_NULL_HANDLE,
		    "selected integrated V3D GPU with graphics+present");
	}
	return (selected);
}

static VkSurfaceFormatKHR
choose_surface_format(const VkSurfaceFormatKHR *formats, uint32_t count)
{
	uint32_t i;

	for (i = 0; i < count; i++) {
		if (formats[i].colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
			continue;
		if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM ||
		    formats[i].format == VK_FORMAT_B8G8R8A8_SRGB ||
		    formats[i].format == VK_FORMAT_R8G8B8A8_UNORM ||
		    formats[i].format == VK_FORMAT_R8G8B8A8_SRGB)
			return (formats[i]);
	}
	return (formats[0]);
}

static VkPresentModeKHR
choose_present_mode(const VkPresentModeKHR *modes, uint32_t count)
{
	uint32_t i;

	for (i = 0; i < count; i++) {
		if (modes[i] == VK_PRESENT_MODE_FIFO_KHR)
			return (modes[i]);
	}
	return (modes[0]);
}

static VkCompositeAlphaFlagBitsKHR
choose_composite_alpha(VkCompositeAlphaFlagsKHR supported)
{
	static const VkCompositeAlphaFlagBitsKHR order[] = {
		VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
		VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
		VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
		VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
	};
	size_t i;

	for (i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
		if ((supported & order[i]) != 0)
			return (order[i]);
	}
	return (VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR);
}

static uint32_t
clamp_u32(uint32_t val, uint32_t minv, uint32_t maxv)
{
	if (val < minv)
		return (minv);
	if (val > maxv)
		return (maxv);
	return (val);
}

static void
usage(void)
{
	fprintf(stderr, "usage: vkwsi [-n frames] [-r word]\n");
	exit(2);
}

int
main(int argc, char *argv[])
{
	static const char *const inst_exts[] = {
		VK_KHR_SURFACE_EXTENSION_NAME,
		VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME,
	};
	static const char *const dev_exts[] = {
		VK_KHR_SWAPCHAIN_EXTENSION_NAME,
	};
	struct wl_display *display = NULL;
	struct wl_registry *registry = NULL;
	struct wl_surface *wl_surf = NULL;
	struct xdg_surface *xdg_surf = NULL;
	struct xdg_toplevel *toplevel = NULL;
	VkInstance instance = VK_NULL_HANDLE;
	VkSurfaceKHR surface = VK_NULL_HANDLE;
	VkPhysicalDevice phys = VK_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	VkQueue gfx_queue = VK_NULL_HANDLE;
	VkQueue present_queue = VK_NULL_HANDLE;
	VkSwapchainKHR swapchain = VK_NULL_HANDLE;
	VkImage *sc_images = NULL;
	VkImageView *sc_views = NULL;
	VkFramebuffer *sc_fbs = NULL;
	VkRenderPass render_pass = VK_NULL_HANDLE;
	VkCommandPool cmd_pool = VK_NULL_HANDLE;
	VkCommandBuffer cmd_buf = VK_NULL_HANDLE;
	VkSemaphore img_avail_sem = VK_NULL_HANDLE;
	VkSemaphore render_done_sem = VK_NULL_HANDLE;
	VkFence in_flight_fence = VK_NULL_HANDLE;
	VkSurfaceFormatKHR surf_fmt;
	VkPresentModeKHR present_mode;
	VkExtent2D extent;
	VkResult res;
	const char *req_word = NULL;
	uint32_t gfx_qfamily = UINT32_MAX;
	uint32_t present_qfamily = UINT32_MAX;
	uint32_t sc_count = 0;
	uint32_t i;
	int target_frames = DEFAULT_FRAMES;
	int presented = 0;
	int ch;
	bool gpu_idle_safe = true;

	while ((ch = getopt(argc, argv, "n:r:")) != -1) {
		switch (ch) {
		case 'n':
			target_frames = atoi(optarg);
			if (target_frames <= 0)
				usage();
			break;
		case 'r':
			req_word = optarg;
			break;
		default:
			usage();
		}
	}
	if (optind != argc)
		usage();

	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	/* 1. Connect to Wayland and create an xdg_toplevel window. */
	display = wl_display_connect(NULL);
	check(display != NULL, "wl_display_connect");
	if (display == NULL)
		goto out;

	registry = wl_display_get_registry(display);
	if (registry == NULL) {
		check(false, "wl_display_get_registry");
		goto out;
	}
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);
	check(compositor != NULL && shell != NULL,
	    "Wayland globals wl_compositor and xdg_wm_base");
	if (compositor == NULL || shell == NULL)
		goto out;

	wl_surf = wl_compositor_create_surface(compositor);
	xdg_surf = xdg_wm_base_get_xdg_surface(shell, wl_surf);
	if (wl_surf == NULL || xdg_surf == NULL) {
		check(false, "create wl_surface / xdg_surface");
		goto out;
	}
	xdg_surface_add_listener(xdg_surf, &surface_listener, NULL);

	toplevel = xdg_surface_get_toplevel(xdg_surf);
	if (toplevel == NULL) {
		check(false, "xdg_surface_get_toplevel");
		goto out;
	}
	xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
	xdg_toplevel_set_title(toplevel, "vkwsi");
	xdg_toplevel_set_app_id(toplevel, "vkwsi");
	wl_surface_commit(wl_surf);

	{
		struct timespec ts;
		uint64_t deadline_ms, now_ms;

		clock_gettime(CLOCK_MONOTONIC, &ts);
		deadline_ms = (uint64_t)ts.tv_sec * 1000ULL +
		    (uint64_t)(ts.tv_nsec / 1000000L) + 5000ULL;
		while (!configured && !stop && !closed) {
			clock_gettime(CLOCK_MONOTONIC, &ts);
			now_ms = (uint64_t)ts.tv_sec * 1000ULL +
			    (uint64_t)(ts.tv_nsec / 1000000L);
			if (now_ms >= deadline_ms)
				break;
			if (!wl_events(display, (int)(deadline_ms - now_ms))) {
				check(false, "Wayland compositor error");
				goto out;
			}
		}
	}
	check(configured, "xdg_surface configured (%dx%d)",
	    win_width, win_height);
	if (!configured)
		goto out;

	/* 2. Create Vulkan 1.3 instance and VkWaylandSurfaceKHR. */
	{
		VkApplicationInfo app_info;
		VkInstanceCreateInfo inst_info;

		memset(&app_info, 0, sizeof(app_info));
		app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
		app_info.pApplicationName = "vkwsi";
		app_info.applicationVersion = VK_MAKE_API_VERSION(0, 1, 0, 0);
		app_info.pEngineName = "vkwsi";
		app_info.engineVersion = VK_MAKE_API_VERSION(0, 1, 0, 0);
		app_info.apiVersion = VK_API_VERSION_1_3;

		memset(&inst_info, 0, sizeof(inst_info));
		inst_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
		inst_info.pApplicationInfo = &app_info;
		inst_info.enabledExtensionCount =
		    sizeof(inst_exts) / sizeof(inst_exts[0]);
		inst_info.ppEnabledExtensionNames = inst_exts;

		res = vkCreateInstance(&inst_info, NULL, &instance);
		check(res == VK_SUCCESS, "vkCreateInstance (res=%d)", (int)res);
		if (res != VK_SUCCESS)
			goto out;
	}

	{
		VkWaylandSurfaceCreateInfoKHR sinfo;

		memset(&sinfo, 0, sizeof(sinfo));
		sinfo.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
		sinfo.display = display;
		sinfo.surface = wl_surf;

		res = vkCreateWaylandSurfaceKHR(instance, &sinfo, NULL,
		    &surface);
		check(res == VK_SUCCESS, "vkCreateWaylandSurfaceKHR (res=%d)",
		    (int)res);
		if (res != VK_SUCCESS)
			goto out;
	}

	/* 3. Select integrated V3D GPU supporting graphics + present. */
	phys = select_physical_device(instance, surface, req_word,
	    &gfx_qfamily, &present_qfamily);
	if (phys == VK_NULL_HANDLE)
		goto out;
	printf("queues: graphics=%u present=%u\n", gfx_qfamily, present_qfamily);

	{
		float prio = 1.0f;
		VkDeviceQueueCreateInfo qinfos[2];
		VkDeviceCreateInfo dinfo;
		uint32_t qcount = 1;

		memset(qinfos, 0, sizeof(qinfos));
		qinfos[0].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
		qinfos[0].queueFamilyIndex = gfx_qfamily;
		qinfos[0].queueCount = 1;
		qinfos[0].pQueuePriorities = &prio;

		if (present_qfamily != gfx_qfamily) {
			qinfos[1].sType =
			    VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
			qinfos[1].queueFamilyIndex = present_qfamily;
			qinfos[1].queueCount = 1;
			qinfos[1].pQueuePriorities = &prio;
			qcount = 2;
		}

		memset(&dinfo, 0, sizeof(dinfo));
		dinfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
		dinfo.queueCreateInfoCount = qcount;
		dinfo.pQueueCreateInfos = qinfos;
		dinfo.enabledExtensionCount =
		    sizeof(dev_exts) / sizeof(dev_exts[0]);
		dinfo.ppEnabledExtensionNames = dev_exts;

		res = vkCreateDevice(phys, &dinfo, NULL, &device);
		check(res == VK_SUCCESS, "vkCreateDevice (res=%d)", (int)res);
		if (res != VK_SUCCESS)
			goto out;
	}

	vkGetDeviceQueue(device, gfx_qfamily, 0, &gfx_queue);
	vkGetDeviceQueue(device, present_qfamily, 0, &present_queue);

	/* 4. Query surface properties and create swapchain. */
	{
		VkSurfaceCapabilitiesKHR caps;
		VkSurfaceFormatKHR *formats = NULL;
		VkPresentModeKHR *modes = NULL;
		VkSwapchainCreateInfoKHR swinfo;
		uint32_t fmt_count = 0, mode_count = 0, img_count;
		uint32_t qfamilies[2];

		res = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface,
		    &caps);
		check(res == VK_SUCCESS,
		    "vkGetPhysicalDeviceSurfaceCapabilitiesKHR (res=%d)",
		    (int)res);
		if (res != VK_SUCCESS)
			goto out;

		res = vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface,
		    &fmt_count, NULL);
		if (res != VK_SUCCESS || fmt_count == 0) {
			check(false, "surface formats (none found)");
			goto out;
		}
		formats = calloc(fmt_count, sizeof(*formats));
		if (formats == NULL) {
			check(false, "allocate surface formats");
			goto out;
		}
		res = vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface,
		    &fmt_count, formats);
		if (res != VK_SUCCESS) {
			free(formats);
			check(false, "vkGetPhysicalDeviceSurfaceFormatsKHR");
			goto out;
		}
		surf_fmt = choose_surface_format(formats, fmt_count);
		free(formats);

		res = vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface,
		    &mode_count, NULL);
		if (res != VK_SUCCESS || mode_count == 0) {
			check(false, "surface present modes (none found)");
			goto out;
		}
		modes = calloc(mode_count, sizeof(*modes));
		if (modes == NULL) {
			check(false, "allocate surface present modes");
			goto out;
		}
		res = vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface,
		    &mode_count, modes);
		if (res != VK_SUCCESS) {
			free(modes);
			check(false,
			    "vkGetPhysicalDeviceSurfacePresentModesKHR");
			goto out;
		}
		present_mode = choose_present_mode(modes, mode_count);
		free(modes);

		if (caps.currentExtent.width != UINT32_MAX) {
			extent = caps.currentExtent;
		} else {
			extent.width = clamp_u32((uint32_t)win_width,
			    caps.minImageExtent.width,
			    caps.maxImageExtent.width);
			extent.height = clamp_u32((uint32_t)win_height,
			    caps.minImageExtent.height,
			    caps.maxImageExtent.height);
		}

		img_count = caps.minImageCount + 1;
		if (caps.maxImageCount > 0 && img_count > caps.maxImageCount)
			img_count = caps.maxImageCount;

		memset(&swinfo, 0, sizeof(swinfo));
		swinfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
		swinfo.surface = surface;
		swinfo.minImageCount = img_count;
		swinfo.imageFormat = surf_fmt.format;
		swinfo.imageColorSpace = surf_fmt.colorSpace;
		swinfo.imageExtent = extent;
		swinfo.imageArrayLayers = 1;
		swinfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
		if (gfx_qfamily != present_qfamily) {
			qfamilies[0] = gfx_qfamily;
			qfamilies[1] = present_qfamily;
			swinfo.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
			swinfo.queueFamilyIndexCount = 2;
			swinfo.pQueueFamilyIndices = qfamilies;
		} else {
			swinfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
		}
		swinfo.preTransform = caps.currentTransform;
		swinfo.compositeAlpha =
		    choose_composite_alpha(caps.supportedCompositeAlpha);
		swinfo.presentMode = present_mode;
		swinfo.clipped = VK_TRUE;

		res = vkCreateSwapchainKHR(device, &swinfo, NULL, &swapchain);
		check(res == VK_SUCCESS,
		    "vkCreateSwapchainKHR %ux%u fmt=%d mode=%d (res=%d)",
		    extent.width, extent.height, (int)surf_fmt.format,
		    (int)present_mode, (int)res);
		if (res != VK_SUCCESS)
			goto out;
	}

	res = vkGetSwapchainImagesKHR(device, swapchain, &sc_count, NULL);
	if (res != VK_SUCCESS || sc_count == 0) {
		check(false, "vkGetSwapchainImagesKHR (none found)");
		goto out;
	}
	sc_images = calloc(sc_count, sizeof(*sc_images));
	sc_views = calloc(sc_count, sizeof(*sc_views));
	sc_fbs = calloc(sc_count, sizeof(*sc_fbs));
	if (sc_images == NULL || sc_views == NULL || sc_fbs == NULL) {
		check(false, "allocate swapchain arrays");
		goto out;
	}
	res = vkGetSwapchainImagesKHR(device, swapchain, &sc_count, sc_images);
	check(res == VK_SUCCESS, "vkGetSwapchainImagesKHR count=%u (res=%d)",
	    sc_count, (int)res);
	if (res != VK_SUCCESS)
		goto out;

	/* Create render pass: clear -> store -> PRESENT_SRC_KHR. */
	{
		VkAttachmentDescription color_att;
		VkAttachmentReference color_ref;
		VkSubpassDescription subpass;
		VkSubpassDependency dep;
		VkRenderPassCreateInfo rpinfo;

		memset(&color_att, 0, sizeof(color_att));
		color_att.format = surf_fmt.format;
		color_att.samples = VK_SAMPLE_COUNT_1_BIT;
		color_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		color_att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		color_att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		color_att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		color_att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

		memset(&color_ref, 0, sizeof(color_ref));
		color_ref.attachment = 0;
		color_ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

		memset(&subpass, 0, sizeof(subpass));
		subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		subpass.colorAttachmentCount = 1;
		subpass.pColorAttachments = &color_ref;

		memset(&dep, 0, sizeof(dep));
		dep.srcSubpass = VK_SUBPASS_EXTERNAL;
		dep.dstSubpass = 0;
		dep.srcStageMask =
		    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		dep.srcAccessMask = 0;
		dep.dstStageMask =
		    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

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

	/* Create image views and framebuffers for swapchain images. */
	for (i = 0; i < sc_count; i++) {
		VkImageViewCreateInfo vinfo;
		VkFramebufferCreateInfo fbinfo;

		memset(&vinfo, 0, sizeof(vinfo));
		vinfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		vinfo.image = sc_images[i];
		vinfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vinfo.format = surf_fmt.format;
		vinfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		vinfo.subresourceRange.baseMipLevel = 0;
		vinfo.subresourceRange.levelCount = 1;
		vinfo.subresourceRange.baseArrayLayer = 0;
		vinfo.subresourceRange.layerCount = 1;

		res = vkCreateImageView(device, &vinfo, NULL, &sc_views[i]);
		if (res != VK_SUCCESS) {
			check(false, "vkCreateImageView[%u] (res=%d)",
			    i, (int)res);
			goto out;
		}

		memset(&fbinfo, 0, sizeof(fbinfo));
		fbinfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
		fbinfo.renderPass = render_pass;
		fbinfo.attachmentCount = 1;
		fbinfo.pAttachments = &sc_views[i];
		fbinfo.width = extent.width;
		fbinfo.height = extent.height;
		fbinfo.layers = 1;

		res = vkCreateFramebuffer(device, &fbinfo, NULL, &sc_fbs[i]);
		if (res != VK_SUCCESS) {
			check(false, "vkCreateFramebuffer[%u] (res=%d)",
			    i, (int)res);
			goto out;
		}
	}

	/* Create command pool, command buffer, and synchronization objects. */
	{
		VkCommandPoolCreateInfo cpinfo;
		VkCommandBufferAllocateInfo cbinfo;
		VkSemaphoreCreateInfo sinfo;
		VkFenceCreateInfo finfo;

		memset(&cpinfo, 0, sizeof(cpinfo));
		cpinfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		cpinfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		cpinfo.queueFamilyIndex = gfx_qfamily;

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

		memset(&sinfo, 0, sizeof(sinfo));
		sinfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

		res = vkCreateSemaphore(device, &sinfo, NULL, &img_avail_sem);
		if (res == VK_SUCCESS)
			res = vkCreateSemaphore(device, &sinfo, NULL,
			    &render_done_sem);
		check(res == VK_SUCCESS, "vkCreateSemaphore (res=%d)",
		    (int)res);
		if (res != VK_SUCCESS)
			goto out;

		memset(&finfo, 0, sizeof(finfo));
		finfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
		finfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

		res = vkCreateFence(device, &finfo, NULL, &in_flight_fence);
		check(res == VK_SUCCESS, "vkCreateFence (res=%d)", (int)res);
		if (res != VK_SUCCESS)
			goto out;
	}

	/* Acquire, clear, submit, and present N frames. */
	for (int f = 0; f < target_frames && !stop && !closed; f++) {
		VkCommandBufferBeginInfo begin_info;
		VkClearValue clear_val;
		VkRenderPassBeginInfo rp_begin;
		VkSubmitInfo submit;
		VkPresentInfoKHR present_info;
		VkPipelineStageFlags wait_stage =
		    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		uint32_t img_idx = 0;
		float t;

		res = vkWaitForFences(device, 1, &in_flight_fence, VK_TRUE,
		    TIMEOUT_NS);
		if (res != VK_SUCCESS) {
			gpu_idle_safe = false;
			check(false, "frame %d vkWaitForFences 5s timeout "
			    "(res=%d)", f, (int)res);
			goto out;
		}

		res = vkAcquireNextImageKHR(device, swapchain, TIMEOUT_NS,
		    img_avail_sem, VK_NULL_HANDLE, &img_idx);
		if (res == VK_ERROR_OUT_OF_DATE_KHR) {
			printf("swapchain out of date at frame %d, stopping\n",
			    f);
			break;
		}
		if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
			check(false, "frame %d vkAcquireNextImageKHR (res=%d)",
			    f, (int)res);
			goto out;
		}

		res = vkResetFences(device, 1, &in_flight_fence);
		if (res != VK_SUCCESS) {
			check(false, "frame %d vkResetFences (res=%d)",
			    f, (int)res);
			goto out;
		}

		res = vkResetCommandBuffer(cmd_buf, 0);
		if (res != VK_SUCCESS) {
			check(false, "frame %d vkResetCommandBuffer (res=%d)",
			    f, (int)res);
			goto out;
		}

		memset(&begin_info, 0, sizeof(begin_info));
		begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

		res = vkBeginCommandBuffer(cmd_buf, &begin_info);
		if (res != VK_SUCCESS) {
			check(false, "frame %d vkBeginCommandBuffer (res=%d)",
			    f, (int)res);
			goto out;
		}

		t = (float)f / (float)target_frames;
		memset(&clear_val, 0, sizeof(clear_val));
		clear_val.color.float32[0] = t;
		clear_val.color.float32[1] = 0.25f;
		clear_val.color.float32[2] = 1.0f - t;
		clear_val.color.float32[3] = 1.0f;

		memset(&rp_begin, 0, sizeof(rp_begin));
		rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
		rp_begin.renderPass = render_pass;
		rp_begin.framebuffer = sc_fbs[img_idx];
		rp_begin.renderArea.offset.x = 0;
		rp_begin.renderArea.offset.y = 0;
		rp_begin.renderArea.extent = extent;
		rp_begin.clearValueCount = 1;
		rp_begin.pClearValues = &clear_val;

		vkCmdBeginRenderPass(cmd_buf, &rp_begin,
		    VK_SUBPASS_CONTENTS_INLINE);
		vkCmdEndRenderPass(cmd_buf);

		res = vkEndCommandBuffer(cmd_buf);
		if (res != VK_SUCCESS) {
			check(false, "frame %d vkEndCommandBuffer (res=%d)",
			    f, (int)res);
			goto out;
		}

		memset(&submit, 0, sizeof(submit));
		submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submit.waitSemaphoreCount = 1;
		submit.pWaitSemaphores = &img_avail_sem;
		submit.pWaitDstStageMask = &wait_stage;
		submit.commandBufferCount = 1;
		submit.pCommandBuffers = &cmd_buf;
		submit.signalSemaphoreCount = 1;
		submit.pSignalSemaphores = &render_done_sem;

		res = vkQueueSubmit(gfx_queue, 1, &submit, in_flight_fence);
		if (res != VK_SUCCESS) {
			gpu_idle_safe = false;
			check(false, "frame %d vkQueueSubmit (res=%d)",
			    f, (int)res);
			goto out;
		}

		memset(&present_info, 0, sizeof(present_info));
		present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
		present_info.waitSemaphoreCount = 1;
		present_info.pWaitSemaphores = &render_done_sem;
		present_info.swapchainCount = 1;
		present_info.pSwapchains = &swapchain;
		present_info.pImageIndices = &img_idx;

		res = vkQueuePresentKHR(present_queue, &present_info);
		if (res == VK_ERROR_OUT_OF_DATE_KHR) {
			printf("swapchain out of date on present at frame %d\n",
			    f);
			break;
		}
		if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
			check(false, "frame %d vkQueuePresentKHR (res=%d)",
			    f, (int)res);
			goto out;
		}

		presented++;
		if (!wl_events(display, 0)) {
			check(false, "Wayland compositor error at frame %d", f);
			goto out;
		}
	}

	check(presented == target_frames || stop || closed,
	    "presented %d/%d frames", presented, target_frames);

out:
	/* 5. Clean up Vulkan and Wayland resources in reverse order. */
	if (device != VK_NULL_HANDLE && gpu_idle_safe)
		vkDeviceWaitIdle(device);
	if (in_flight_fence != VK_NULL_HANDLE)
		vkDestroyFence(device, in_flight_fence, NULL);
	if (render_done_sem != VK_NULL_HANDLE)
		vkDestroySemaphore(device, render_done_sem, NULL);
	if (img_avail_sem != VK_NULL_HANDLE)
		vkDestroySemaphore(device, img_avail_sem, NULL);
	if (cmd_pool != VK_NULL_HANDLE)
		vkDestroyCommandPool(device, cmd_pool, NULL);
	if (sc_fbs != NULL) {
		for (i = 0; i < sc_count; i++) {
			if (sc_fbs[i] != VK_NULL_HANDLE)
				vkDestroyFramebuffer(device, sc_fbs[i], NULL);
		}
		free(sc_fbs);
	}
	if (sc_views != NULL) {
		for (i = 0; i < sc_count; i++) {
			if (sc_views[i] != VK_NULL_HANDLE)
				vkDestroyImageView(device, sc_views[i], NULL);
		}
		free(sc_views);
	}
	free(sc_images);
	if (render_pass != VK_NULL_HANDLE)
		vkDestroyRenderPass(device, render_pass, NULL);
	if (swapchain != VK_NULL_HANDLE)
		vkDestroySwapchainKHR(device, swapchain, NULL);
	if (device != VK_NULL_HANDLE)
		vkDestroyDevice(device, NULL);
	if (surface != VK_NULL_HANDLE)
		vkDestroySurfaceKHR(instance, surface, NULL);
	if (instance != VK_NULL_HANDLE)
		vkDestroyInstance(instance, NULL);

	if (toplevel != NULL)
		xdg_toplevel_destroy(toplevel);
	if (xdg_surf != NULL)
		xdg_surface_destroy(xdg_surf);
	if (wl_surf != NULL)
		wl_surface_destroy(wl_surf);
	if (shell != NULL)
		xdg_wm_base_destroy(shell);
	if (compositor != NULL)
		wl_compositor_destroy(compositor);
	if (registry != NULL)
		wl_registry_destroy(registry);
	if (display != NULL)
		wl_display_disconnect(display);

	printf("failures: %d\n", failures);
	return (failures != 0);
}

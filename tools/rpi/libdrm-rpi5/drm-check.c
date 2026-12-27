/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Shows how libdrm sees the DRM devices, and checks what Mesa needs to find the
 * GPU of a Raspberry Pi 5.  usage: drm-check
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "xf86drm.h"

static int failures;

static void
check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

/* Creates a fence, and passes it around like Mesa does. */
static void
fences(int fd)
{
	struct pollfd p = { .events = POLLIN };
	uint32_t a, b, first = 9;
	uint64_t cap = 0;

	check(drmGetCap(fd, DRM_CAP_SYNCOBJ, &cap) == 0 && cap == 1,
	    "syncobj");
	check(drmSyncobjCreate(fd, DRM_SYNCOBJ_CREATE_SIGNALED, &a) == 0 &&
	    drmSyncobjCreate(fd, 0, &b) == 0, "two syncobjs");
	check(drmSyncobjWait(fd, &b, 1, 0,
	    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, NULL) == -ETIMEDOUT,
	    "wait for a fence that does not come");
	check(drmSyncobjExportSyncFile(fd, a, &p.fd) == 0, "export");
	check(poll(&p, 1, 0) == 1 && p.revents == POLLIN, "poll");
	check(drmSyncobjImportSyncFile(fd, b, p.fd) == 0, "import");
	close(p.fd);
	check(drmSyncobjWait(fd, &b, 1, INT64_MAX,
	    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &first) == 0 && first == 0,
	    "wait");
	check(drmSyncobjDestroy(fd, a) == 0 && drmSyncobjDestroy(fd, b) == 0,
	    "destroy");
}

int
main(void)
{
	drmDevicePtr devs[16], dev, same;
	drmVersionPtr v;
	char *name;
	int fd, found = 0, i, j, n;

	n = drmGetDevices2(0, devs, 16);
	printf("drmGetDevices2: %d\n", n);
	for (i = 0; i < n; i++) {
		dev = devs[i];
		printf("device %d: bus %d, nodes %#x\n", i, dev->bustype,
		    dev->available_nodes);
		if (dev->bustype != DRM_BUS_PLATFORM ||
		    !(dev->available_nodes & 1 << DRM_NODE_RENDER))
			continue;
		printf("  %s, %s\n", dev->nodes[DRM_NODE_RENDER],
		    dev->businfo.platform->fullname);
		for (j = 0; dev->deviceinfo.platform->compatible[j]; j++)
			printf("  compatible %s\n",
			    dev->deviceinfo.platform->compatible[j]);
		fd = open(dev->nodes[DRM_NODE_RENDER], O_RDWR | O_CLOEXEC);
		if (fd == -1) {
			perror("  open");
			continue;
		}
		v = drmGetVersion(fd);
		if (v != NULL && strcmp(v->name, "v3d") == 0) {
			found++;
			check(j > 0, "compatible strings");
			check(drmGetDevice2(fd, 0, &same) == 0 &&
			    drmDevicesEqual(dev, same), "device of the file");
			check(drmGetNodeTypeFromFd(fd) == DRM_NODE_RENDER,
			    "type of the node");
			name = drmGetRenderDeviceNameFromFd(fd);
			check(name != NULL &&
			    strcmp(name, dev->nodes[DRM_NODE_RENDER]) == 0,
			    "name of the render node");
			name = drmGetDeviceNameFromFd2(fd);
			check(name != NULL &&
			    strcmp(name, dev->nodes[DRM_NODE_RENDER]) == 0,
			    "name of the device");
			name = drmGetPrimaryDeviceNameFromFd(fd);
			check(name == NULL || access(name, F_OK) == 0,
			    "no name for a node that does not exist");
			fences(fd);
		}
		drmFreeVersion(v);
		close(fd);
	}
	check(found == 1, "libdrm finds the V3D");
	printf("failures: %d\n", failures);
	return (failures != 0);
}

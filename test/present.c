/* A presenter for the first output: acknowledges every frame at once and prints
 * the host texture, format, colour space and frame rate once per second.
 * usage: present <render node> [width height refresh_mhz] */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xf86drm.h>
#include <drm/drm.h>
#include "dxgdrm_drm.h"

#define WK(nr) ((nr) + DRM_DXGDRM_WULKAN_OFFSET)

int main(int argc, char **argv)
{
	struct drm_dxgdrm_get_frame frame = {};
	int fd = open(argc > 1 ? argv[1] : "", O_RDWR | O_CLOEXEC), frames = 0;
	time_t last = time(NULL);

	if (fd < 0)
		return perror("open"), 1;
	if (argc > 4) {
		struct drm_dxgdrm_set_mode mode = {
			.flags = DXGDRM_MODE_CONNECTED,
			.width = atoi(argv[2]), .height = atoi(argv[3]),
			.refresh_mhz = atoi(argv[4]),
		};
		if (drmIoctl(fd, WK(DRM_IOCTL_DXGDRM_SET_MODE), &mode))
			return perror("SET_MODE"), 1;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (;;) {
		uint64_t primary = frame.primary_seq;

		frame.output = 0;
		frame.timeout_ms = 1000;
		frame.flags = 0;
		if (drmIoctl(fd, WK(DRM_IOCTL_DXGDRM_GET_FRAME), &frame)) {
			if (errno != ETIME)
				return perror("GET_FRAME"), 1;
		} else if (frame.primary_seq != primary) {
			struct drm_dxgdrm_ack_frame ack = { .primary_seq = frame.primary_seq };

			frames++;
			if (drmIoctl(fd, WK(DRM_IOCTL_DXGDRM_ACK_FRAME), &ack))
				return perror("ACK_FRAME"), 1;
		}
		if (time(NULL) == last)
			continue;
		last = time(NULL);
		printf("%d fps, res %u, %ux%u %.4s, flags 0x%x, colorspace %u, eotf %u, cursor %ux%u at %d,%d\n",
		       frames, frame.host_res, frame.width, frame.height, (char *)&frame.format,
		       frame.flags, frame.colorspace, frame.eotf, frame.cursor_width,
		       frame.cursor_height, frame.cursor_x, frame.cursor_y);
		frames = 0;
	}
}

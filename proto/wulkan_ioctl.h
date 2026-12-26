/* /dev/wulkan: the daemon hands its connection to the kernel module. */
#ifndef WULKAN_IOCTL_H
#define WULKAN_IOCTL_H

#include <linux/ioctl.h>
#include <linux/types.h>

struct wk_start {
	__s32 sock_fd;	/* connected vsock stream, after the WK_CAPSET message */
	__s32 pool_fd;	/* pool file on the virtiofs DAX mount, opened read-write */
	__u64 pool_size;
	__u64 capset;	/* pointer to struct virgl_renderer_capset_venus */
	__u32 capset_size;
	__u32 pad;
};

/* Registers the DRM device. It lives until the file is closed. poll() reports POLLHUP
 * once the connection to the host is gone.
 */
#define WK_IOCTL_START _IOW('W', 1, struct wk_start)

#endif

/*
 * wulkand [pool size in MiB]
 *
 * Creates the pool file on the WSLg shared memory mount, waits for wulkan-host.exe on
 * vsock and hands both to the kernel module. Starts over when the host goes away.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

#include <linux/vm_sockets.h>

#include "../proto/wulkan_ioctl.h"
#include "../proto/wulkan_proto.h"

/*
 * When a terminal with other rights is opened (elevated or not), WSL unmounts
 * every virtiofs share but those below this directory of its own.
 */
#define WSL_MOUNTS "/run/wsl/virtiofs-mounts"
#define SHARE WSL_MOUNTS "/wulkan"
#define FUSE_MAGIC 0x65735546

static void die(const char *what)
{
	perror(what);
	exit(1);
}

static void mount_share(void)
{
	struct statfs fs;

	if (!statfs(SHARE, &fs) && fs.f_type == FUSE_MAGIC)
		return;
	mkdir("/run/wsl", 0755);
	mkdir(WSL_MOUNTS, 0755);
	if (mkdir(SHARE, 0700) && errno != EEXIST)
		die("mkdir " SHARE);
	if (mount("wslg", SHARE, "virtiofs", 0, "dax=always"))
		die("mount " SHARE);
	/* or WSL's unmount in another mount namespace takes this one with it */
	if (mount(NULL, SHARE, NULL, MS_PRIVATE, NULL))
		die("make " SHARE " private");
}

static void read_vm_id(char *id, size_t size)
{
	FILE *p = popen("wslinfo --vm-id", "r");

	if (!p || !fgets(id, size, p) || pclose(p))
		die("wslinfo --vm-id");
	id[strcspn(id, "\r\n")] = 0;
	for (char *c = id; *c; c++)
		if (*c >= 'A' && *c <= 'Z')
			*c += 'a' - 'A';
}

static int listen_vsock(void)
{
	struct sockaddr_vm addr = {
		.svm_family = AF_VSOCK, .svm_cid = VMADDR_CID_ANY, .svm_port = WK_VSOCK_PORT,
	};
	int fd = socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC, 0);

	if (fd < 0 || bind(fd, (struct sockaddr *)&addr, sizeof(addr)) || listen(fd, 1))
		die("vsock listen");
	return fd;
}

/* The Windows section behind the file exists as long as the file is open. */
static int create_pool(const char *name, uint64_t size)
{
	char path[300];
	int fd, err;

	snprintf(path, sizeof(path), SHARE "/%s", name);
	fd = open(path, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
	if (fd < 0)
		die(path);
	err = posix_fallocate(fd, 0, size);
	if (err) {
		errno = err;
		die("allocate the pool");
	}
	return fd;
}

static int read_all(int fd, void *buf, size_t len)
{
	for (ssize_t n; len; buf = (char *)buf + n, len -= n) {
		n = read(fd, buf, len);
		if (n <= 0)
			return -1;
	}
	return 0;
}

/* Serves one connection, returns when it ends. */
static void serve(int sock, int pool, const char *section, uint64_t pool_size)
{
	struct {
		struct wk_msg msg;
		struct wk_hello hello;
	} hi = {
		.msg = { .type = WK_HELLO, .len = sizeof(hi.hello) },
		.hello = { .version = WK_PROTO_VERSION, .pool_size = pool_size },
	};
	struct wk_msg msg;
	char capset[4096];

	snprintf(hi.hello.section, sizeof(hi.hello.section), "%s", section);
	if (write(sock, &hi, sizeof(hi)) != sizeof(hi) || read_all(sock, &msg, sizeof(msg)) ||
	    msg.type != WK_CAPSET || msg.len > sizeof(capset) ||
	    read_all(sock, capset, msg.len)) {
		fprintf(stderr, "wulkand: handshake with the host failed\n");
		return;
	}

	struct wk_start start = {
		.sock_fd = sock, .pool_fd = pool, .pool_size = pool_size,
		.capset = (uintptr_t)capset, .capset_size = msg.len,
	};
	int ctl = open("/dev/wulkan", O_RDWR | O_CLOEXEC);

	if (ctl < 0)
		die("/dev/wulkan");
	if (ioctl(ctl, WK_IOCTL_START, &start))
		die("start the DRM device");
	fprintf(stderr, "wulkand: DRM device is up\n");

	struct pollfd pfd = { .fd = ctl };

	while (poll(&pfd, 1, -1) < 0 && errno == EINTR)
		;
	fprintf(stderr, "wulkand: the host is gone\n");
	close(ctl);
}

int main(int argc, char **argv)
{
	uint64_t size = (argc > 1 ? strtoull(argv[1], NULL, 10) : 2048) << 20;
	char id[64], name[64], section[256];

	if (!size) {
		fprintf(stderr, "usage: wulkand [pool size in MiB]\n");
		return 1;
	}
	mount_share();
	read_vm_id(id, sizeof(id));

	int listener = listen_vsock();

	for (unsigned int n = 0;; n++) {
		int sock = accept4(listener, NULL, NULL, SOCK_CLOEXEC);

		if (sock < 0)
			die("accept");
		/* a new pool each time: buffers of the last one may still be mapped */
		snprintf(name, sizeof(name), "wulkan-%d-%u", getpid(), n);
		snprintf(section, sizeof(section), "WSL\\%s\\wslg\\%s", id, name);

		int pool = create_pool(name, size);

		serve(sock, pool, section, size);
		close(pool);
		close(sock);
	}
}

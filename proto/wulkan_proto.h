/* Messages between the guest kernel module and wulkan-host.exe over a vsock stream.
 * Both sides are little-endian x86_64 or arm64.
 */
#ifndef WULKAN_PROTO_H
#define WULKAN_PROTO_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint32_t __u32;
typedef int32_t __s32;
typedef uint64_t __u64;
#endif

#define WK_PROTO_VERSION 1
#define WK_VSOCK_PORT 6432

struct wk_msg {
	__u32 type;
	__u32 len;	/* bytes after this header */
	__u32 ctx;
	__u32 ring;
	__u64 seq;	/* request number or fence id */
};

enum wk_msg_type {
	/* daemon to host, once: struct wk_hello */
	WK_HELLO = 1,

	/* guest to host */
	WK_CTX_CREATE,	/* debug name */
	WK_CTX_DESTROY,
	WK_SUBMIT,	/* Venus commands; seq is a fence id for `ring`, or 0 */
	WK_BLOB_CREATE,	/* struct wk_blob_create, Venus commands to run first; answered */
	WK_CTX_ATTACH,	/* __u32 resource */
	WK_CTX_DETACH,	/* __u32 resource */
	WK_RES_UNREF,	/* __u32 resource */

	/* host to guest */
	WK_CAPSET = 100,/* answer to WK_HELLO: struct virgl_renderer_capset_venus */
	WK_BLOB_CREATED,/* struct wk_blob_created, seq of the request */
	WK_FENCE,	/* all fences of (ctx, ring) up to seq are signaled */
};

struct wk_hello {
	__u32 version;
	__u32 pad;
	__u64 pool_size;
	char section[256];	/* name of the Windows section object */
};

struct wk_blob_create {
	__u32 res;
	__u32 flags;	/* VIRTGPU_BLOB_FLAG_* */
	__u64 blob_id;
	__u64 size;
};

struct wk_blob_created {
	__s32 err;	/* 0 or a negative Linux errno */
	__u32 pad;
	__u64 pool_offset;	/* WK_NO_OFFSET if the guest cannot map the memory */
};
#define WK_NO_OFFSET (~(__u64)0)

#endif

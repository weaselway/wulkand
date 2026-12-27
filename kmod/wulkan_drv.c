// SPDX-License-Identifier: GPL-2.0
/*
 * wulkan - a DRM render node for Mesa's Venus driver under WSL2.
 *
 * It speaks the user space interface of the virtio_gpu driver (the part that Venus
 * uses), but there is no virtio device. Commands go to wulkan-host.exe over a vsock
 * stream. Mappable memory is part of one file on a virtiofs DAX mount ("the pool") which
 * wulkan-host.exe maps as well.
 *
 * The device is also a virtual display, with the code of dxgdrm (dxgdrm_kms.c). Its
 * planes show D3D12 textures that wulkan-host.exe made, so the presenter only passes a
 * resource id on to the viewer.
 */
#include <linux/dma-fence-chain.h>
#include <linux/dma-resv.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/net.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include <net/sock.h>

#include <drm/drm_atomic.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>
#include <drm/drm_syncobj.h>
#include <drm/virtgpu_drm.h>

#include "dxgdrm/dxgdrm_drv.h"
#include "../proto/wulkan_ioctl.h"
#include "../proto/wulkan_proto.h"

/* A D3D12 texture. The same as DRM_FORMAT_MOD_WK_SCANOUT in the host. */
#define WK_FORMAT_MOD_SCANOUT (0x70ull << 56 | 2)

#define WK_MAX_RINGS 64
#define WK_MAX_CMD_SIZE (64 << 20)
#define WK_MAX_SYNCOBJS 4096

struct wk_dev {
	struct dxgdrm_device dxg;	/* the DRM device and its virtual display */
	struct file *pool;
	u64 pool_size;
	void *capset;
	u32 capset_size;

	struct socket *sock;
	void (*sk_data_ready)(struct sock *sk);
	void (*sk_state_change)(struct sock *sk);
	struct work_struct rx_work, tx_work;
	wait_queue_head_t wait;	/* woken when the connection is gone */

	/* the message that rx_work is reading */
	struct {
		struct wk_msg msg;
		struct wk_blob_created reply;
	} rx;
	u32 rx_len;

	/*
	 * Protects everything below and the fence lists of the files. Fence ids are
	 * allocated together with queueing the message, so the host sees them in order.
	 */
	spinlock_t lock;
	bool dead;
	struct list_head tx_queue;
	bool sending;	/* somebody takes messages from the queue and sends them */
	struct xarray files;	/* context id to struct wk_file */
	struct xarray requests;	/* resource id to struct wk_request */
	u32 last_ctx, last_res;
	u64 last_fence;
};

struct wk_file {
	struct dxgdrm_file presenter;	/* must be first, see there */
	u32 ctx;	/* 0 before CONTEXT_INIT */
	u32 num_rings;
	u64 fence_context;
	struct mutex init_lock;
	struct list_head fences[WK_MAX_RINGS];
};

struct wk_fence {
	struct dma_fence base;
	spinlock_t lock;
	struct list_head node;
};

struct wk_bo {
	struct dxgdrm_gem gem;	/* host_res is the resource id */
	u64 pool_offset;
};

struct wk_tx {
	struct list_head node;
	size_t sent;
	struct wk_msg msg;	/* payload follows */
};

struct wk_request {
	struct completion done;
	struct wk_blob_created reply;
};

#define to_wk_dev(d) container_of(d, struct wk_dev, dxg.base)
#define to_wk_bo(o) container_of(o, struct wk_bo, gem.base)

/* messages */

static struct wk_tx *wk_tx_alloc(u32 type, u32 ctx, size_t len)
{
	struct wk_tx *tx = kvzalloc(sizeof(*tx) + len, GFP_KERNEL);

	if (tx) {
		tx->msg.type = type;
		tx->msg.ctx = ctx;
		tx->msg.len = len;
	}
	return tx;
}

static void *wk_tx_payload(struct wk_tx *tx)
{
	return tx + 1;
}

static void wk_tx_queue_locked(struct wk_dev *wk, struct wk_tx *tx)
{
	lockdep_assert_held(&wk->lock);
	list_add_tail(&tx->node, &wk->tx_queue);
}

/* Returns false if the socket is full, which cannot happen without MSG_DONTWAIT. */
static bool wk_tx_send(struct wk_dev *wk, struct wk_tx *tx, int flags)
{
	size_t len = sizeof(tx->msg) + tx->msg.len;

	while (tx->sent < len) {
		struct kvec vec = { (u8 *)&tx->msg + tx->sent, len - tx->sent };
		struct msghdr msg = { .msg_flags = MSG_NOSIGNAL | flags };
		int n = kernel_sendmsg(wk->sock, &msg, &vec, 1, vec.iov_len);

		if (n == -EAGAIN)
			return false;
		if (n <= 0)
			break; /* rx_work notices that the connection is gone */
		tx->sent += n;
	}
	return true;
}

/* Sends the queued messages. The caller has set wk->sending. */
static void wk_tx_drain(struct wk_dev *wk, int flags)
{
	struct wk_tx *tx;
	bool sent;

	spin_lock(&wk->lock);
	while ((tx = list_first_entry_or_null(&wk->tx_queue, struct wk_tx, node))) {
		list_del(&tx->node);
		spin_unlock(&wk->lock);
		sent = wk_tx_send(wk, tx, flags);
		if (sent)
			kvfree(tx);
		spin_lock(&wk->lock);
		if (!sent) {
			list_add(&tx->node, &wk->tx_queue);
			if (wk->dead)
				break;
			/* it waits for space and keeps wk->sending until then */
			queue_work(system_highpri_wq, &wk->tx_work);
			spin_unlock(&wk->lock);
			return;
		}
	}
	wk->sending = false;
	spin_unlock(&wk->lock);
}

static void wk_tx_work(struct work_struct *work)
{
	wk_tx_drain(container_of(work, struct wk_dev, tx_work), 0);
}

/* Sends the queued messages without waiting, unless another thread does that already. */
static void wk_tx_flush(struct wk_dev *wk)
{
	bool busy;

	spin_lock(&wk->lock);
	busy = wk->sending;
	wk->sending = true;
	spin_unlock(&wk->lock);
	if (!busy)
		wk_tx_drain(wk, MSG_DONTWAIT);
}

static int wk_send(struct wk_dev *wk, struct wk_tx *tx)
{
	bool dead;

	if (!tx)
		return -ENOMEM;
	spin_lock(&wk->lock);
	dead = wk->dead;
	if (!dead)
		wk_tx_queue_locked(wk, tx);
	spin_unlock(&wk->lock);
	if (dead) {
		kvfree(tx);
		return -ENODEV;
	}
	wk_tx_flush(wk);
	return 0;
}

static int wk_send_res(struct wk_dev *wk, u32 type, u32 ctx, u32 res)
{
	struct wk_tx *tx = wk_tx_alloc(type, ctx, sizeof(res));

	if (tx)
		memcpy(wk_tx_payload(tx), &res, sizeof(res));
	return wk_send(wk, tx);
}

/* fences */

static const char *wk_fence_driver_name(struct dma_fence *fence)
{
	return "wulkan";
}

static const char *wk_fence_timeline_name(struct dma_fence *fence)
{
	return "ring";
}

static const struct dma_fence_ops wk_fence_ops = {
	.get_driver_name = wk_fence_driver_name,
	.get_timeline_name = wk_fence_timeline_name,
};

/* Moves the fences of a ring up to id to the list. */
static void wk_take_fences_locked(struct wk_file *file, u32 ring, u64 id,
				  struct list_head *out)
{
	struct wk_fence *fence, *tmp;

	list_for_each_entry_safe(fence, tmp, &file->fences[ring], node) {
		if (fence->base.seqno > id)
			break;
		list_move_tail(&fence->node, out);
	}
}

static void wk_signal_fences(struct list_head *list, int err)
{
	struct wk_fence *fence, *tmp;

	list_for_each_entry_safe(fence, tmp, list, node) {
		list_del(&fence->node);
		if (err)
			dma_fence_set_error(&fence->base, err);
		dma_fence_signal(&fence->base);
		dma_fence_put(&fence->base);
	}
}

/* connection */

static void wk_set_dead(struct wk_dev *wk)
{
	struct wk_request *req;
	struct wk_file *file;
	unsigned long i;
	LIST_HEAD(fences);

	spin_lock(&wk->lock);
	wk->dead = true;
	xa_for_each(&wk->files, i, file)
		for (int ring = 0; ring < WK_MAX_RINGS; ring++)
			wk_take_fences_locked(file, ring, U64_MAX, &fences);
	xa_for_each(&wk->requests, i, req) {
		xa_erase(&wk->requests, i);
		req->reply.err = -ENODEV;
		complete(&req->done);
	}
	spin_unlock(&wk->lock);

	wk_signal_fences(&fences, -ENODEV);
	wake_up_all(&wk->wait);
}

static void wk_handle_blob_created(struct wk_dev *wk, u32 res,
				   const struct wk_blob_created *reply)
{
	struct wk_request *req;

	spin_lock(&wk->lock);
	req = xa_erase(&wk->requests, res);
	if (req) {
		req->reply = *reply;
		complete(&req->done);
	}
	spin_unlock(&wk->lock);

	/* the process was killed while it waited */
	if (!req && !reply->err)
		wk_send_res(wk, WK_RES_UNREF, 0, res);
}

static bool wk_handle_msg(struct wk_dev *wk)
{
	const struct wk_msg *msg = &wk->rx.msg;
	struct wk_file *file;
	LIST_HEAD(fences);

	if (msg->type == WK_BLOB_CREATED) {
		wk_handle_blob_created(wk, msg->seq, &wk->rx.reply);
	} else if (msg->type == WK_FENCE && msg->ring < WK_MAX_RINGS) {
		spin_lock(&wk->lock);
		file = xa_load(&wk->files, msg->ctx);
		if (file)
			wk_take_fences_locked(file, msg->ring, msg->seq, &fences);
		spin_unlock(&wk->lock);
		wk_signal_fences(&fences, 0);
	} else {
		return false;
	}
	return true;
}

/*
 * Runs on the CPU that got the interrupt: waking a thread on another CPU, which is
 * usually halted, takes over 20 us.
 */
static void wk_rx_work(struct work_struct *work)
{
	struct wk_dev *wk = container_of(work, struct wk_dev, rx_work);
	const struct wk_msg *msg = &wk->rx.msg;

	if (READ_ONCE(wk->dead))
		return;
	for (;;) {
		size_t len = sizeof(*msg);
		struct msghdr hdr = {};
		struct kvec vec;
		int n;

		if (wk->rx_len >= sizeof(*msg)) {
			if (msg->len != (msg->type == WK_BLOB_CREATED ? sizeof(wk->rx.reply) : 0))
				break;
			len += msg->len;
		}
		if (wk->rx_len == len) {
			if (!wk_handle_msg(wk))
				break;
			wk->rx_len = 0;
			continue;
		}
		vec.iov_base = (u8 *)&wk->rx + wk->rx_len;
		vec.iov_len = len - wk->rx_len;
		n = kernel_recvmsg(wk->sock, &hdr, &vec, 1, vec.iov_len, MSG_DONTWAIT);
		if (n == -EAGAIN)
			return;
		if (n <= 0) {
			drm_info(&wk->dxg.base, "connection to the host is gone\n");
			wk_set_dead(wk);
			return;
		}
		wk->rx_len += n;
	}
	drm_err(&wk->dxg.base, "bad message %u from the host\n", msg->type);
	wk_set_dead(wk);
}

static void wk_sk_data_ready(struct sock *sk)
{
	struct wk_dev *wk;

	read_lock_bh(&sk->sk_callback_lock);
	wk = sk->sk_user_data;
	if (wk)
		queue_work(system_highpri_wq, &wk->rx_work);
	read_unlock_bh(&sk->sk_callback_lock);
}

static void wk_sk_state_change(struct sock *sk)
{
	struct wk_dev *wk;

	read_lock_bh(&sk->sk_callback_lock);
	wk = sk->sk_user_data;
	if (wk) {
		wk->sk_state_change(sk); /* tx_work may sleep in sendmsg */
		queue_work(system_highpri_wq, &wk->rx_work);
	}
	read_unlock_bh(&sk->sk_callback_lock);
}

static int wk_connect(struct wk_dev *wk)
{
	struct sock *sk = wk->sock->sk;

	write_lock_bh(&sk->sk_callback_lock);
	if (sk->sk_user_data) {
		write_unlock_bh(&sk->sk_callback_lock);
		return -EBUSY;
	}
	sk->sk_user_data = wk;
	wk->sk_data_ready = sk->sk_data_ready;
	wk->sk_state_change = sk->sk_state_change;
	sk->sk_data_ready = wk_sk_data_ready;
	sk->sk_state_change = wk_sk_state_change;
	write_unlock_bh(&sk->sk_callback_lock);

	/* for what arrived before */
	queue_work(system_highpri_wq, &wk->rx_work);
	return 0;
}

static void wk_disconnect(struct wk_dev *wk)
{
	struct sock *sk = wk->sock->sk;

	write_lock_bh(&sk->sk_callback_lock);
	sk->sk_data_ready = wk->sk_data_ready;
	sk->sk_state_change = wk->sk_state_change;
	sk->sk_user_data = NULL;
	write_unlock_bh(&sk->sk_callback_lock);

	wk_set_dead(wk); /* nobody queues tx_work after this */
	kernel_sock_shutdown(wk->sock, SHUT_RDWR);
	cancel_work_sync(&wk->rx_work);
	cancel_work_sync(&wk->tx_work);
}

/* buffers */

/* All pool mappings come from the same file, so they have the same operations. */
static const struct vm_operations_struct *pool_vm_ops;

static void wk_vm_open(struct vm_area_struct *vma)
{
	drm_gem_object_get(vma->vm_private_data);
	if (pool_vm_ops->open)
		pool_vm_ops->open(vma);
}

static void wk_vm_close(struct vm_area_struct *vma)
{
	if (pool_vm_ops->close)
		pool_vm_ops->close(vma);
	drm_gem_object_put(vma->vm_private_data);
}

static vm_fault_t wk_vm_fault(struct vm_fault *vmf)
{
	return pool_vm_ops->fault(vmf);
}

static vm_fault_t wk_vm_huge_fault(struct vm_fault *vmf, unsigned int order)
{
	return pool_vm_ops->huge_fault ? pool_vm_ops->huge_fault(vmf, order)
				       : VM_FAULT_FALLBACK;
}

static vm_fault_t wk_vm_page_mkwrite(struct vm_fault *vmf)
{
	return pool_vm_ops->page_mkwrite ? pool_vm_ops->page_mkwrite(vmf) : 0;
}

static vm_fault_t wk_vm_pfn_mkwrite(struct vm_fault *vmf)
{
	return pool_vm_ops->pfn_mkwrite ? pool_vm_ops->pfn_mkwrite(vmf) : 0;
}

static const struct vm_operations_struct wk_vm_ops = {
	.open = wk_vm_open,
	.close = wk_vm_close,
	.fault = wk_vm_fault,
	.huge_fault = wk_vm_huge_fault,
	.page_mkwrite = wk_vm_page_mkwrite,
	.pfn_mkwrite = wk_vm_pfn_mkwrite,
};

/* The caller took a reference to the object for the mapping. */
static int wk_bo_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
	struct wk_dev *wk = to_wk_dev(obj->dev);
	struct wk_bo *bo = to_wk_bo(obj);
	unsigned long pgoff = vma->vm_pgoff - drm_vma_node_start(&obj->vma_node);
	unsigned long pages = obj->size >> PAGE_SHIFT;
	int err;

	if (bo->pool_offset == WK_NO_OFFSET || !(vma->vm_flags & VM_SHARED))
		return -EINVAL;
	if (pgoff >= pages || vma_pages(vma) > pages - pgoff)
		return -EINVAL;

	vma->vm_pgoff = (bo->pool_offset >> PAGE_SHIFT) + pgoff;
	vma_set_file(vma, wk->pool);
	vma->vm_ops = NULL;
	err = vfs_mmap(wk->pool, vma);
	if (err)
		return err;
	if (!vma->vm_ops || !vma->vm_ops->fault)
		return -EINVAL;

	WRITE_ONCE(pool_vm_ops, vma->vm_ops);
	vma->vm_ops = &wk_vm_ops;
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
	return 0;
}

static int wk_bo_open(struct drm_gem_object *obj, struct drm_file *drm_file)
{
	struct wk_file *file = drm_file->driver_priv;

	if (!READ_ONCE(file->ctx))
		return 0; /* a process that only passes buffers around */
	return wk_send_res(to_wk_dev(obj->dev), WK_CTX_ATTACH, file->ctx,
			   to_wk_bo(obj)->gem.host_res);
}

static void wk_bo_close(struct drm_gem_object *obj, struct drm_file *drm_file)
{
	struct wk_file *file = drm_file->driver_priv;

	if (READ_ONCE(file->ctx))
		wk_send_res(to_wk_dev(obj->dev), WK_CTX_DETACH, file->ctx,
			    to_wk_bo(obj)->gem.host_res);
}

static void wk_bo_free(struct drm_gem_object *obj)
{
	struct drm_device *drm = obj->dev;

	wk_send_res(to_wk_dev(drm), WK_RES_UNREF, 0, to_wk_bo(obj)->gem.host_res);
	drm_gem_object_release(obj);
	kfree(to_wk_bo(obj));
	drm_dev_put(drm);
	module_put(THIS_MODULE);
}

static const struct drm_gem_object_funcs wk_bo_funcs = {
	.open = wk_bo_open,
	.close = wk_bo_close,
	.free = wk_bo_free,
	.mmap = wk_bo_mmap,
	.vm_ops = &wk_vm_ops,
};

/* Returns NULL for dumb buffers too: the host does not know them. */
static struct wk_bo *wk_bo_lookup(struct drm_file *drm_file, u32 handle)
{
	struct drm_gem_object *obj = drm_gem_object_lookup(drm_file, handle);

	if (obj && obj->funcs != &wk_bo_funcs) {
		drm_gem_object_put(obj);
		return NULL;
	}
	return obj ? to_wk_bo(obj) : NULL;
}

/* display */

static const u64 wk_primary_modifiers[] = {
	WK_FORMAT_MOD_SCANOUT,
	DRM_FORMAT_MOD_LINEAR,	/* dumb buffers */
	DRM_FORMAT_MOD_INVALID,
};

/* The viewer can only open textures, and the presenter can only read dumb buffers. */
static struct drm_framebuffer *wk_fb_create(struct drm_device *drm, struct drm_file *drm_file,
					    const struct drm_format_info *info,
					    const struct drm_mode_fb_cmd2 *cmd)
{
	struct wk_bo *bo = wk_bo_lookup(drm_file, cmd->handles[0]);

	if (bo)
		drm_gem_object_put(&bo->gem.base);
	if (!!bo != (cmd->modifier[0] == WK_FORMAT_MOD_SCANOUT))
		return ERR_PTR(-EINVAL);
	return drm_gem_fb_create(drm, drm_file, info, cmd);
}

/* dxgdrm_gem.c calls this when it imports D3D12 handles, which this driver does not do. */
void dxgdrm_shared_luid(struct file *shared, u32 *low, s32 *high)
{
}

/* ioctls */

static int wk_ioctl_getparam(struct drm_device *drm, void *data, struct drm_file *drm_file)
{
	struct drm_virtgpu_getparam *param = data;
	int value;

	switch (param->param) {
	case VIRTGPU_PARAM_3D_FEATURES:
	case VIRTGPU_PARAM_CAPSET_QUERY_FIX:
	case VIRTGPU_PARAM_RESOURCE_BLOB:
	case VIRTGPU_PARAM_HOST_VISIBLE:
	case VIRTGPU_PARAM_CONTEXT_INIT:
	case VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME:
		value = 1;
		break;
	case VIRTGPU_PARAM_CROSS_DEVICE:
		value = 0;
		break;
	case VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs:
		value = 1 << VIRTGPU_DRM_CAPSET_VENUS;
		break;
	default:
		return -EINVAL;
	}
	return copy_to_user(u64_to_user_ptr(param->value), &value, sizeof(value)) ? -EFAULT : 0;
}

static int wk_ioctl_get_caps(struct drm_device *drm, void *data, struct drm_file *drm_file)
{
	struct drm_virtgpu_get_caps *args = data;
	struct wk_dev *wk = to_wk_dev(drm);

	if (args->cap_set_id != VIRTGPU_DRM_CAPSET_VENUS || !args->size)
		return -EINVAL;
	return copy_to_user(u64_to_user_ptr(args->addr), wk->capset,
			    min(args->size, wk->capset_size)) ? -EFAULT : 0;
}

static int wk_ioctl_context_init(struct drm_device *drm, void *data,
				 struct drm_file *drm_file)
{
	struct drm_virtgpu_context_init *args = data;
	struct drm_virtgpu_context_set_param param;
	struct wk_file *file = drm_file->driver_priv;
	struct wk_dev *wk = to_wk_dev(drm);
	char name[TASK_COMM_LEN + 16] = {};
	u32 num_rings = 1, ctx;
	bool venus = false;
	struct wk_tx *tx;
	int err = 0;

	if (args->num_params > 4)
		return -EINVAL;
	for (u32 i = 0; i < args->num_params; i++) {
		if (copy_from_user(&param, u64_to_user_ptr(args->ctx_set_params) +
				   i * sizeof(param), sizeof(param)))
			return -EFAULT;
		switch (param.param) {
		case VIRTGPU_CONTEXT_PARAM_CAPSET_ID:
			venus = param.value == VIRTGPU_DRM_CAPSET_VENUS;
			break;
		case VIRTGPU_CONTEXT_PARAM_NUM_RINGS:
			if (param.value > WK_MAX_RINGS)
				return -EINVAL;
			num_rings = param.value;
			break;
		case VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK:
			if (param.value)
				return -EINVAL;
			break;
		case VIRTGPU_CONTEXT_PARAM_DEBUG_NAME:
			break;
		default:
			return -EINVAL;
		}
	}
	if (!venus)
		return -EINVAL;

	snprintf(name, sizeof(name), "%s:%d", current->comm, task_tgid_nr(current));
	tx = wk_tx_alloc(WK_CTX_CREATE, 0, strlen(name));
	if (!tx)
		return -ENOMEM;
	memcpy(wk_tx_payload(tx), name, strlen(name));

	mutex_lock(&file->init_lock);
	if (file->ctx) {
		err = -EEXIST;
		goto out;
	}
	spin_lock(&wk->lock);
	ctx = wk->dead ? 0 : ++wk->last_ctx;
	spin_unlock(&wk->lock);
	if (!ctx) {
		err = -ENODEV;
		goto out;
	}
	err = xa_err(xa_store(&wk->files, ctx, file, GFP_KERNEL));
	if (err)
		goto out;
	file->num_rings = num_rings;
	tx->msg.ctx = ctx;
	err = wk_send(wk, tx);
	tx = NULL;
	WRITE_ONCE(file->ctx, ctx);
out:
	mutex_unlock(&file->init_lock);
	kvfree(tx);
	return err;
}

static int wk_ioctl_create_blob(struct drm_device *drm, void *data,
				struct drm_file *drm_file)
{
	struct drm_virtgpu_resource_create_blob *args = data;
	struct wk_file *file = drm_file->driver_priv;
	struct wk_dev *wk = to_wk_dev(drm);
	struct wk_blob_create *create;
	struct wk_request req = {};
	struct wk_tx *tx;
	struct wk_bo *bo;
	u32 res;
	int err;

	if (args->blob_mem != VIRTGPU_BLOB_MEM_HOST3D || !args->size ||
	    args->size > U32_MAX - PAGE_SIZE || args->cmd_size > WK_MAX_CMD_SIZE ||
	    args->blob_flags & ~(VIRTGPU_BLOB_FLAG_USE_MAPPABLE |
				 VIRTGPU_BLOB_FLAG_USE_SHAREABLE) || !READ_ONCE(file->ctx))
		return -EINVAL;

	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	tx = wk_tx_alloc(WK_BLOB_CREATE, file->ctx, sizeof(*create) + args->cmd_size);
	if (!bo || !tx) {
		err = -ENOMEM;
		goto err_free;
	}
	create = wk_tx_payload(tx);
	if (copy_from_user(create + 1, u64_to_user_ptr(args->cmd), args->cmd_size)) {
		err = -EFAULT;
		goto err_free;
	}

	spin_lock(&wk->lock);
	res = ++wk->last_res;
	spin_unlock(&wk->lock);
	create->res = res;
	create->flags = args->blob_flags;
	create->blob_id = args->blob_id;
	create->size = PAGE_ALIGN(args->size);
	tx->msg.seq = res;

	init_completion(&req.done);
	err = xa_err(xa_store(&wk->requests, res, &req, GFP_KERNEL));
	if (err)
		goto err_free;
	err = wk_send(wk, tx);
	tx = NULL;
	if (err) {
		xa_erase(&wk->requests, res);
		goto err_free;
	}
	if (wait_for_completion_killable(&req.done)) {
		bool pending;

		spin_lock(&wk->lock);
		pending = xa_erase(&wk->requests, res);
		spin_unlock(&wk->lock);
		if (pending) {
			err = -EINTR;
			goto err_free;
		}
		/* the answer arrived meanwhile */
	}
	err = req.reply.err;
	if (err)
		goto err_free;

	bo->gem.host_res = res;
	/* the ids of dumb buffers count up from 1 */
	bo->gem.id = 1ull << 32 | res;
	bo->pool_offset = req.reply.pool_offset;
	bo->gem.base.funcs = &wk_bo_funcs;
	drm_gem_private_object_init(drm, &bo->gem.base, PAGE_ALIGN(args->size));
	/* a mapping holds the pool file instead of the DRM file, so the buffer must do this */
	drm_dev_get(drm);
	__module_get(THIS_MODULE);
	if (bo->pool_offset != WK_NO_OFFSET &&
	    (bo->pool_offset > wk->pool_size ||
	     bo->gem.base.size > wk->pool_size - bo->pool_offset))
		err = -EPROTO;
	else
		err = drm_gem_handle_create(drm_file, &bo->gem.base, &args->bo_handle);
	args->res_handle = res;
	drm_gem_object_put(&bo->gem.base);
	return err;

err_free:
	kvfree(tx);
	kfree(bo);
	return err;
}

static int wk_ioctl_resource_info(struct drm_device *drm, void *data,
				  struct drm_file *drm_file)
{
	struct drm_virtgpu_resource_info *args = data;
	struct wk_bo *bo = wk_bo_lookup(drm_file, args->bo_handle);

	if (!bo)
		return -ENOENT;
	args->res_handle = bo->gem.host_res;
	args->size = bo->gem.base.size;
	args->blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
	drm_gem_object_put(&bo->gem.base);
	return 0;
}

static int wk_ioctl_map(struct drm_device *drm, void *data, struct drm_file *drm_file)
{
	struct drm_virtgpu_map *args = data;
	struct wk_bo *bo = wk_bo_lookup(drm_file, args->handle);
	int err = -EINVAL;

	if (!bo)
		return -ENOENT;
	if (bo->pool_offset != WK_NO_OFFSET)
		err = drm_gem_create_mmap_offset(&bo->gem.base);
	if (!err)
		args->offset = drm_vma_node_offset_addr(&bo->gem.base.vma_node);
	drm_gem_object_put(&bo->gem.base);
	return err;
}

static int wk_ioctl_wait(struct drm_device *drm, void *data, struct drm_file *drm_file)
{
	struct drm_virtgpu_3d_wait *args = data;
	bool nowait = args->flags & VIRTGPU_WAIT_NOWAIT;
	long ret = drm_gem_dma_resv_wait(drm_file, args->handle, true,
					 nowait ? 0 : 15 * HZ);

	return ret == -ETIME ? -EBUSY : ret < 0 ? ret : 0;
}

struct wk_out_sync {
	struct drm_syncobj *syncobj;
	struct dma_fence_chain *chain;
	u64 point;
};

/* Everything an execbuffer call holds, released by wk_submit_free. */
struct wk_submit {
	struct wk_tx *tx;
	struct wk_fence *fence;
	struct sync_file *sync_file;
	int fence_fd;
	struct wk_out_sync *out;
	u32 num_out;
	struct drm_gem_object **objs;
	u32 num_objs;
	struct ww_acquire_ctx ticket;
	bool locked;
};

static void wk_submit_free(struct wk_submit *s)
{
	if (s->locked)
		drm_gem_unlock_reservations(s->objs, s->num_objs, &s->ticket);
	for (u32 i = 0; s->objs && i < s->num_objs; i++)
		drm_gem_object_put(s->objs[i]);
	kvfree(s->objs);
	for (u32 i = 0; i < s->num_out; i++) {
		dma_fence_chain_free(s->out[i].chain);
		drm_syncobj_put(s->out[i].syncobj);
	}
	kvfree(s->out);
	if (s->sync_file)
		fput(s->sync_file->file);
	if (s->fence_fd >= 0)
		put_unused_fd(s->fence_fd);
	if (s->fence)
		dma_fence_put(&s->fence->base);
	kvfree(s->tx);
}

static int wk_copy_syncobj(struct drm_virtgpu_execbuffer_syncobj *out, u64 array, u32 i,
			   u32 stride)
{
	memset(out, 0, sizeof(*out));
	if (copy_from_user(out, u64_to_user_ptr(array + (u64)i * stride),
			   min_t(size_t, stride, sizeof(*out))))
		return -EFAULT;
	return out->flags & ~VIRTGPU_EXECBUF_SYNCOBJ_FLAGS ? -EINVAL : 0;
}

/* The host cannot wait for guest fences, so wait here. */
static int wk_wait_in_fences(struct drm_file *drm_file,
			     const struct drm_virtgpu_execbuffer *args)
{
	struct drm_virtgpu_execbuffer_syncobj desc;
	struct dma_fence *fence;
	int err;

	if (args->flags & VIRTGPU_EXECBUF_FENCE_FD_IN) {
		fence = sync_file_get_fence(args->fence_fd);
		if (!fence)
			return -EINVAL;
		err = dma_fence_wait(fence, true);
		dma_fence_put(fence);
		if (err)
			return err;
	}

	for (u32 i = 0; i < args->num_in_syncobjs; i++) {
		err = wk_copy_syncobj(&desc, args->in_syncobjs, i, args->syncobj_stride);
		if (err)
			return err;
		err = drm_syncobj_find_fence(drm_file, desc.handle, desc.point, 0, &fence);
		if (err)
			return err;
		err = dma_fence_wait(fence, true);
		dma_fence_put(fence);
		if (err)
			return err;
		if (desc.flags & VIRTGPU_EXECBUF_SYNCOBJ_RESET) {
			struct drm_syncobj *obj = drm_syncobj_find(drm_file, desc.handle);

			if (!obj)
				return -EINVAL;
			drm_syncobj_replace_fence(obj, NULL);
			drm_syncobj_put(obj);
		}
	}
	return 0;
}

static int wk_submit_prepare(struct wk_submit *s, struct drm_file *drm_file,
			     const struct drm_virtgpu_execbuffer *args)
{
	struct wk_file *file = drm_file->driver_priv;
	int err;

	s->tx = wk_tx_alloc(WK_SUBMIT, file->ctx, args->size);
	if (!s->tx)
		return -ENOMEM;
	if (copy_from_user(wk_tx_payload(s->tx), u64_to_user_ptr(args->command), args->size))
		return -EFAULT;
	if (args->flags & VIRTGPU_EXECBUF_RING_IDX)
		s->tx->msg.ring = args->ring_idx;

	if (args->flags & VIRTGPU_EXECBUF_FENCE_FD_OUT || args->num_out_syncobjs ||
	    args->num_bo_handles) {
		s->fence = kzalloc(sizeof(*s->fence), GFP_KERNEL);
		if (!s->fence)
			return -ENOMEM;
		spin_lock_init(&s->fence->lock);
		INIT_LIST_HEAD(&s->fence->node);
		/* the sequence number is set when the message is queued */
		dma_fence_init64(&s->fence->base, &wk_fence_ops, &s->fence->lock,
				 file->fence_context + s->tx->msg.ring, 0);
	}

	if (args->num_out_syncobjs) {
		s->out = kvcalloc(args->num_out_syncobjs, sizeof(*s->out), GFP_KERNEL);
		if (!s->out)
			return -ENOMEM;
	}
	for (u32 i = 0; i < args->num_out_syncobjs; i++) {
		struct drm_virtgpu_execbuffer_syncobj desc;
		struct wk_out_sync *out = &s->out[i];

		err = wk_copy_syncobj(&desc, args->out_syncobjs, i, args->syncobj_stride);
		if (err)
			return err;
		out->syncobj = drm_syncobj_find(drm_file, desc.handle);
		if (!out->syncobj)
			return -EINVAL;
		s->num_out++;
		out->point = desc.point;
		if (desc.point) {
			out->chain = dma_fence_chain_alloc();
			if (!out->chain)
				return -ENOMEM;
		}
	}

	if (args->flags & VIRTGPU_EXECBUF_FENCE_FD_OUT) {
		s->fence_fd = get_unused_fd_flags(O_CLOEXEC);
		if (s->fence_fd < 0)
			return s->fence_fd;
		s->sync_file = sync_file_create(&s->fence->base);
		if (!s->sync_file)
			return -ENOMEM;
	}

	if (args->num_bo_handles) {
		err = drm_gem_objects_lookup(drm_file, u64_to_user_ptr(args->bo_handles),
					     args->num_bo_handles, &s->objs);
		if (err)
			return err;
		s->num_objs = args->num_bo_handles;
		err = drm_gem_lock_reservations(s->objs, s->num_objs, &s->ticket);
		if (err)
			return err;
		s->locked = true;
		for (u32 i = 0; i < s->num_objs; i++) {
			err = dma_resv_reserve_fences(s->objs[i]->resv, 1);
			if (err)
				return err;
		}
	}
	return 0;
}

static int wk_ioctl_execbuffer(struct drm_device *drm, void *data, struct drm_file *drm_file)
{
	struct drm_virtgpu_execbuffer *args = data;
	struct wk_file *file = drm_file->driver_priv;
	struct wk_dev *wk = to_wk_dev(drm);
	struct wk_submit s = { .fence_fd = -1 };
	int err;

	if (args->flags & ~VIRTGPU_EXECBUF_FLAGS || args->size > WK_MAX_CMD_SIZE ||
	    args->num_in_syncobjs > WK_MAX_SYNCOBJS ||
	    args->num_out_syncobjs > WK_MAX_SYNCOBJS || !READ_ONCE(file->ctx))
		return -EINVAL;
	if (args->flags & VIRTGPU_EXECBUF_RING_IDX && args->ring_idx >= file->num_rings)
		return -EINVAL;

	err = wk_wait_in_fences(drm_file, args);
	if (!err)
		err = wk_submit_prepare(&s, drm_file, args);
	if (err)
		goto out;

	spin_lock(&wk->lock);
	if (wk->dead) {
		spin_unlock(&wk->lock);
		err = -ENODEV;
		goto out;
	}
	if (s.fence) {
		s.fence->base.seqno = ++wk->last_fence;
		s.tx->msg.seq = s.fence->base.seqno;
		dma_fence_get(&s.fence->base);
		list_add_tail(&s.fence->node, &file->fences[s.tx->msg.ring]);
	}
	wk_tx_queue_locked(wk, s.tx);
	s.tx = NULL;
	spin_unlock(&wk->lock);
	wk_tx_flush(wk);

	for (u32 i = 0; i < s.num_out; i++) {
		struct wk_out_sync *out = &s.out[i];

		if (out->chain) {
			drm_syncobj_add_point(out->syncobj, out->chain, &s.fence->base,
					      out->point);
			out->chain = NULL;
		} else {
			drm_syncobj_replace_fence(out->syncobj, &s.fence->base);
		}
	}
	for (u32 i = 0; i < s.num_objs; i++)
		dma_resv_add_fence(s.objs[i]->resv, &s.fence->base, DMA_RESV_USAGE_WRITE);
	if (s.sync_file) {
		args->fence_fd = s.fence_fd;
		fd_install(s.fence_fd, s.sync_file->file);
		s.sync_file = NULL;
		s.fence_fd = -1;
	}
out:
	wk_submit_free(&s);
	return err;
}

#define WK_PRESENTER_IOCTL(ioctl, function)                                    \
	[DRM_DXGDRM_WULKAN_OFFSET + DRM_DXGDRM_##ioctl] = {                    \
		.cmd = DRM_IOCTL_DXGDRM_##ioctl + DRM_DXGDRM_WULKAN_OFFSET,    \
		.func = function,                                              \
		.flags = DRM_RENDER_ALLOW,                                     \
		.name = "DXGDRM_" #ioctl,                                      \
	}

static const struct drm_ioctl_desc wk_ioctls[] = {
	DRM_IOCTL_DEF_DRV(VIRTGPU_MAP, wk_ioctl_map, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VIRTGPU_EXECBUFFER, wk_ioctl_execbuffer, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VIRTGPU_GETPARAM, wk_ioctl_getparam, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VIRTGPU_RESOURCE_INFO, wk_ioctl_resource_info, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VIRTGPU_WAIT, wk_ioctl_wait, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VIRTGPU_GET_CAPS, wk_ioctl_get_caps, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VIRTGPU_RESOURCE_CREATE_BLOB, wk_ioctl_create_blob, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VIRTGPU_CONTEXT_INIT, wk_ioctl_context_init, DRM_RENDER_ALLOW),
	WK_PRESENTER_IOCTL(GET_FRAME, dxgdrm_get_frame_ioctl),
	WK_PRESENTER_IOCTL(READ_PIXELS, dxgdrm_read_pixels_ioctl),
	WK_PRESENTER_IOCTL(ACK_FRAME, dxgdrm_ack_frame_ioctl),
	WK_PRESENTER_IOCTL(SET_MODE, dxgdrm_set_mode_ioctl),
	WK_PRESENTER_IOCTL(SHIFT_VBLANK, dxgdrm_shift_vblank_ioctl),
};

/* DRM device */

static int wk_open(struct drm_device *drm, struct drm_file *drm_file)
{
	struct wk_file *file = kzalloc(sizeof(*file), GFP_KERNEL);

	if (!file)
		return -ENOMEM;
	file->fence_context = dma_fence_context_alloc(WK_MAX_RINGS);
	mutex_init(&file->init_lock);
	for (int i = 0; i < WK_MAX_RINGS; i++)
		INIT_LIST_HEAD(&file->fences[i]);
	drm_file->driver_priv = file;
	/* DRIVER_CURSOR_HOTSPOT hides the cursor plane from clients that do not
	 * ask for it. Show it to all: the hotspot is a hint here. */
	drm_file->supports_virtualized_cursor_plane = true;
	return 0;
}

static void wk_postclose(struct drm_device *drm, struct drm_file *drm_file)
{
	struct wk_file *file = drm_file->driver_priv;
	struct wk_dev *wk = to_wk_dev(drm);
	LIST_HEAD(fences);

	dxgdrm_stop_presenting(drm, &file->presenter);
	if (file->ctx) {
		wk_send(wk, wk_tx_alloc(WK_CTX_DESTROY, file->ctx, 0));
		spin_lock(&wk->lock);
		xa_erase(&wk->files, file->ctx);
		for (int ring = 0; ring < WK_MAX_RINGS; ring++)
			wk_take_fences_locked(file, ring, U64_MAX, &fences);
		spin_unlock(&wk->lock);
		/*
		 * shortcut: the last frame of an exiting process counts as finished at
		 * once, wait for the host when that is visible
		 */
		wk_signal_fences(&fences, 0);
	}
	mutex_destroy(&file->init_lock);
	kfree(file);
}

static const struct file_operations wk_drm_fops = {
	.owner = THIS_MODULE,
	.open = drm_open,
	.release = drm_release,
	.unlocked_ioctl = drm_ioctl,
	.compat_ioctl = drm_compat_ioctl,
	.poll = dxgdrm_poll,
	.read = drm_read,
	.llseek = noop_llseek,
	.mmap = drm_gem_mmap,
	.fop_flags = FOP_UNSIGNED_OFFSET,
};

static const struct drm_driver wk_driver = {
	.driver_features = DRIVER_GEM | DRIVER_RENDER | DRIVER_SYNCOBJ |
			   DRIVER_SYNCOBJ_TIMELINE | DRIVER_MODESET | DRIVER_ATOMIC |
			   /* mutter uses atomic mode setting on a "virtio_gpu"
			    * only with this */
			   DRIVER_CURSOR_HOTSPOT,
	.open = wk_open,
	.postclose = wk_postclose,
	.master_set = dxgdrm_master_set,
	.master_drop = dxgdrm_master_drop,
	.dumb_create = dxgdrm_dumb_create,
	.ioctls = wk_ioctls,
	.num_ioctls = ARRAY_SIZE(wk_ioctls),
	.fops = &wk_drm_fops,
	/* Mesa selects Venus by this name and version */
	.name = "virtio_gpu",
	.desc = "Venus for WSL2",
	.major = 0,
	.minor = 1,
};

/* /dev/wulkan */

struct wk_ctl {
	struct mutex lock;
	struct platform_device *pdev;
	struct wk_dev *wk;
};

static struct drm_mode_config_funcs wk_mode_config_funcs;

static void wk_dev_release(struct drm_device *drm, void *unused)
{
	struct wk_dev *wk = to_wk_dev(drm);
	struct wk_tx *tx, *tmp;

	list_for_each_entry_safe(tx, tmp, &wk->tx_queue, node)
		kvfree(tx);
	xa_destroy(&wk->files);
	xa_destroy(&wk->requests);
	if (wk->sock)
		sockfd_put(wk->sock);
	if (wk->pool)
		fput(wk->pool);
	kvfree(wk->capset);
}

static int wk_ctl_start(struct wk_ctl *ctl, const struct wk_start *args)
{
	struct platform_device *pdev;
	struct wk_dev *wk;
	int err;

	if (!args->pool_size || !PAGE_ALIGNED(args->pool_size) || !args->capset_size ||
	    args->capset_size > PAGE_SIZE)
		return -EINVAL;

	pdev = platform_device_register_simple("wulkan", PLATFORM_DEVID_AUTO, NULL, 0);
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);
	wk = __drm_dev_alloc(&pdev->dev, &wk_driver, sizeof(*wk), offsetof(struct wk_dev, dxg.base));
	if (IS_ERR(wk)) {
		platform_device_unregister(pdev);
		return PTR_ERR(wk);
	}
	spin_lock_init(&wk->lock);
	init_waitqueue_head(&wk->wait);
	INIT_LIST_HEAD(&wk->tx_queue);
	INIT_WORK(&wk->rx_work, wk_rx_work);
	INIT_WORK(&wk->tx_work, wk_tx_work);
	xa_init(&wk->files);
	xa_init(&wk->requests);
	err = drmm_add_action_or_reset(&wk->dxg.base, wk_dev_release, NULL);
	if (err)
		goto err_put;

	wk->pool_size = args->pool_size;
	wk->pool = fget(args->pool_fd);
	wk->sock = sockfd_lookup(args->sock_fd, &err);
	if (!wk->pool || !wk->sock) {
		err = -EBADF;
		goto err_put;
	}
	if (!IS_DAX(file_inode(wk->pool)) ||
	    (wk->pool->f_mode & (FMODE_READ | FMODE_WRITE)) != (FMODE_READ | FMODE_WRITE)) {
		drm_err(&wk->dxg.base, "the pool must be a DAX file, opened read-write\n");
		err = -EINVAL;
		goto err_put;
	}
	wk->capset_size = args->capset_size;
	wk->capset = vmemdup_user(u64_to_user_ptr(args->capset), args->capset_size);
	if (IS_ERR(wk->capset)) {
		err = PTR_ERR(wk->capset);
		wk->capset = NULL;
		goto err_put;
	}

	wk->dxg.direct = true;
	err = dxgdrm_display_init(&wk->dxg, wk_primary_modifiers);
	if (err)
		goto err_put;
	wk_mode_config_funcs = *wk->dxg.base.mode_config.funcs;
	wk_mode_config_funcs.fb_create = wk_fb_create;
	wk->dxg.base.mode_config.funcs = &wk_mode_config_funcs;

	err = wk_connect(wk);
	if (err)
		goto err_put;
	err = drm_dev_register(&wk->dxg.base, 0);
	if (err) {
		wk_disconnect(wk);
		goto err_put;
	}

	ctl->pdev = pdev;
	ctl->wk = wk;
	return 0;

err_put:
	drm_dev_put(&wk->dxg.base);
	platform_device_unregister(pdev);
	return err;
}

static long wk_ctl_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct wk_ctl *ctl = filp->private_data;
	struct wk_start args;
	int err;

	if (cmd != WK_IOCTL_START)
		return -ENOTTY;
	if (copy_from_user(&args, (void __user *)arg, sizeof(args)))
		return -EFAULT;
	mutex_lock(&ctl->lock);
	err = ctl->wk ? -EBUSY : wk_ctl_start(ctl, &args);
	mutex_unlock(&ctl->lock);
	return err;
}

static __poll_t wk_ctl_poll(struct file *filp, poll_table *wait)
{
	struct wk_ctl *ctl = filp->private_data;
	struct wk_dev *wk;

	mutex_lock(&ctl->lock);
	wk = ctl->wk;
	mutex_unlock(&ctl->lock);
	if (!wk)
		return EPOLLERR;
	poll_wait(filp, &wk->wait, wait);
	return READ_ONCE(wk->dead) ? EPOLLHUP : 0;
}

static int wk_ctl_open(struct inode *inode, struct file *filp)
{
	struct wk_ctl *ctl = kzalloc(sizeof(*ctl), GFP_KERNEL);

	if (!ctl)
		return -ENOMEM;
	mutex_init(&ctl->lock);
	filp->private_data = ctl;
	return 0;
}

/* Processes may still have the DRM device open or its buffers mapped, that is fine. */
static int wk_ctl_release(struct inode *inode, struct file *filp)
{
	struct wk_ctl *ctl = filp->private_data;
	struct wk_dev *wk = ctl->wk;

	if (wk) {
		drm_dev_unplug(&wk->dxg.base);
		wake_up_all(&wk->dxg.frame_wq); /* tell the presenter */
		/* first: a commit may wait for a fence of the host */
		wk_disconnect(wk);
		dxgdrm_display_fini(&wk->dxg);
		drm_dev_put(&wk->dxg.base);
		platform_device_unregister(ctl->pdev);
	}
	mutex_destroy(&ctl->lock);
	kfree(ctl);
	return 0;
}

static const struct file_operations wk_ctl_fops = {
	.owner = THIS_MODULE,
	.open = wk_ctl_open,
	.release = wk_ctl_release,
	.unlocked_ioctl = wk_ctl_ioctl,
	.poll = wk_ctl_poll,
};

static struct miscdevice wk_ctl_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "wulkan",
	.fops = &wk_ctl_fops,
	.mode = 0600,
};

module_misc_device(wk_ctl_misc);

MODULE_DESCRIPTION("DRM render node and virtual display for Venus under WSL2");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");

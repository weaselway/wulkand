// SPDX-License-Identifier: GPL-2.0
/*
 * wulkan - a DRM render node for Mesa's Venus driver under WSL2.
 *
 * It speaks the user space interface of the virtio_gpu driver (the part that Venus
 * uses), but there is no virtio device. Commands go to wulkan-host.exe over a vsock
 * stream. Mappable memory is part of one file on a virtiofs DAX mount ("the pool") which
 * wulkan-host.exe maps as well.
 */
#include <linux/dma-fence-chain.h>
#include <linux/dma-resv.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/kthread.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/net.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>
#include <linux/xarray.h>
#include <net/sock.h>

#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>
#include <drm/drm_syncobj.h>
#include <drm/virtgpu_drm.h>

#include "../proto/wulkan_ioctl.h"
#include "../proto/wulkan_proto.h"

#define WK_MAX_RINGS 64
#define WK_MAX_CMD_SIZE (64 << 20)
#define WK_MAX_SYNCOBJS 4096

struct wk_dev {
	struct drm_device drm;
	struct file *pool;
	u64 pool_size;
	void *capset;
	u32 capset_size;

	struct socket *sock;
	struct task_struct *rx, *tx;
	wait_queue_head_t wait;	/* tx thread and poll() */

	/*
	 * Protects everything below and the fence lists of the files. Fence ids are
	 * allocated together with queueing the message, so the host sees them in order.
	 */
	spinlock_t lock;
	bool dead;
	struct list_head tx_queue;
	struct xarray files;	/* context id to struct wk_file */
	struct xarray requests;	/* resource id to struct wk_request */
	u32 last_ctx, last_res;
	u64 last_fence;
};

struct wk_file {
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
	struct drm_gem_object base;
	u32 res;
	u64 pool_offset;
};

struct wk_tx {
	struct list_head node;
	struct wk_msg msg;	/* payload follows */
};

struct wk_request {
	struct completion done;
	struct wk_blob_created reply;
};

#define to_wk_dev(d) container_of(d, struct wk_dev, drm)
#define to_wk_bo(o) container_of(o, struct wk_bo, base)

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
	wake_up(&wk->wait);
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
	if (dead)
		kvfree(tx);
	return dead ? -ENODEV : 0;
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

static int wk_recv(struct wk_dev *wk, void *buf, size_t len)
{
	while (len) {
		struct kvec vec = { buf, len };
		struct msghdr msg = {};
		int n = kernel_recvmsg(wk->sock, &msg, &vec, 1, len, 0);

		if (n <= 0)
			return n ? n : -ECONNRESET;
		buf += n;
		len -= n;
	}
	return 0;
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

static void wk_wait_for_stop(void)
{
	set_current_state(TASK_INTERRUPTIBLE);
	while (!kthread_should_stop()) {
		schedule();
		set_current_state(TASK_INTERRUPTIBLE);
	}
	__set_current_state(TASK_RUNNING);
}

static int wk_rx_thread(void *data)
{
	struct wk_dev *wk = data;

	for (;;) {
		struct wk_blob_created reply;
		struct wk_file *file;
		struct wk_msg msg;
		LIST_HEAD(fences);

		if (wk_recv(wk, &msg, sizeof(msg)))
			break;
		if (msg.type == WK_BLOB_CREATED && msg.len == sizeof(reply)) {
			if (wk_recv(wk, &reply, sizeof(reply)))
				break;
			wk_handle_blob_created(wk, msg.seq, &reply);
		} else if (msg.type == WK_FENCE && !msg.len && msg.ring < WK_MAX_RINGS) {
			spin_lock(&wk->lock);
			file = xa_load(&wk->files, msg.ctx);
			if (file)
				wk_take_fences_locked(file, msg.ring, msg.seq, &fences);
			spin_unlock(&wk->lock);
			wk_signal_fences(&fences, 0);
		} else {
			drm_err(&wk->drm, "bad message %u from the host\n", msg.type);
			break;
		}
	}

	drm_info(&wk->drm, "connection to the host is gone\n");
	wk_set_dead(wk);
	wk_wait_for_stop();
	return 0;
}

static struct wk_tx *wk_tx_next(struct wk_dev *wk)
{
	struct wk_tx *tx;

	spin_lock(&wk->lock);
	tx = list_first_entry_or_null(&wk->tx_queue, struct wk_tx, node);
	if (tx)
		list_del(&tx->node);
	spin_unlock(&wk->lock);
	return tx;
}

static int wk_tx_thread(void *data)
{
	struct wk_dev *wk = data;
	struct wk_tx *tx;

	while (!kthread_should_stop()) {
		wait_event_interruptible(wk->wait, !list_empty(&wk->tx_queue) ||
						   kthread_should_stop());
		while ((tx = wk_tx_next(wk))) {
			u8 *buf = (u8 *)&tx->msg;
			size_t len = sizeof(tx->msg) + tx->msg.len;

			/* errors: the rx thread notices that the connection is gone */
			while (len) {
				struct kvec vec = { buf, len };
				struct msghdr msg = { .msg_flags = MSG_NOSIGNAL };
				int n = kernel_sendmsg(wk->sock, &msg, &vec, 1, len);

				if (n <= 0)
					break;
				buf += n;
				len -= n;
			}
			kvfree(tx);
		}
	}
	return 0;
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
			   to_wk_bo(obj)->res);
}

static void wk_bo_close(struct drm_gem_object *obj, struct drm_file *drm_file)
{
	struct wk_file *file = drm_file->driver_priv;

	if (READ_ONCE(file->ctx))
		wk_send_res(to_wk_dev(obj->dev), WK_CTX_DETACH, file->ctx,
			    to_wk_bo(obj)->res);
}

static void wk_bo_free(struct drm_gem_object *obj)
{
	struct drm_device *drm = obj->dev;

	wk_send_res(to_wk_dev(drm), WK_RES_UNREF, 0, to_wk_bo(obj)->res);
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

	bo->res = res;
	bo->pool_offset = req.reply.pool_offset;
	bo->base.funcs = &wk_bo_funcs;
	drm_gem_private_object_init(drm, &bo->base, PAGE_ALIGN(args->size));
	/* a mapping holds the pool file instead of the DRM file, so the buffer must do this */
	drm_dev_get(drm);
	__module_get(THIS_MODULE);
	if (bo->pool_offset != WK_NO_OFFSET &&
	    (bo->pool_offset > wk->pool_size ||
	     bo->base.size > wk->pool_size - bo->pool_offset))
		err = -EPROTO;
	else
		err = drm_gem_handle_create(drm_file, &bo->base, &args->bo_handle);
	args->res_handle = res;
	drm_gem_object_put(&bo->base);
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
	struct drm_gem_object *obj = drm_gem_object_lookup(drm_file, args->bo_handle);

	if (!obj)
		return -ENOENT;
	args->res_handle = to_wk_bo(obj)->res;
	args->size = obj->size;
	args->blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
	drm_gem_object_put(obj);
	return 0;
}

static int wk_ioctl_map(struct drm_device *drm, void *data, struct drm_file *drm_file)
{
	struct drm_virtgpu_map *args = data;
	struct drm_gem_object *obj = drm_gem_object_lookup(drm_file, args->handle);
	int err = -EINVAL;

	if (!obj)
		return -ENOENT;
	if (to_wk_bo(obj)->pool_offset != WK_NO_OFFSET)
		err = drm_gem_create_mmap_offset(obj);
	if (!err)
		args->offset = drm_vma_node_offset_addr(&obj->vma_node);
	drm_gem_object_put(obj);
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

static const struct drm_ioctl_desc wk_ioctls[] = {
	DRM_IOCTL_DEF_DRV(VIRTGPU_MAP, wk_ioctl_map, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VIRTGPU_EXECBUFFER, wk_ioctl_execbuffer, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VIRTGPU_GETPARAM, wk_ioctl_getparam, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VIRTGPU_RESOURCE_INFO, wk_ioctl_resource_info, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VIRTGPU_WAIT, wk_ioctl_wait, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VIRTGPU_GET_CAPS, wk_ioctl_get_caps, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VIRTGPU_RESOURCE_CREATE_BLOB, wk_ioctl_create_blob, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VIRTGPU_CONTEXT_INIT, wk_ioctl_context_init, DRM_RENDER_ALLOW),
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
	return 0;
}

static void wk_postclose(struct drm_device *drm, struct drm_file *drm_file)
{
	struct wk_file *file = drm_file->driver_priv;
	struct wk_dev *wk = to_wk_dev(drm);
	LIST_HEAD(fences);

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

DEFINE_DRM_GEM_FOPS(wk_drm_fops);

static const struct drm_driver wk_driver = {
	.driver_features = DRIVER_GEM | DRIVER_RENDER | DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE,
	.open = wk_open,
	.postclose = wk_postclose,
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

static void wk_dev_release(struct drm_device *drm, void *unused)
{
	struct wk_dev *wk = to_wk_dev(drm);
	struct wk_tx *tx;

	while ((tx = wk_tx_next(wk)))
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
	wk = __drm_dev_alloc(&pdev->dev, &wk_driver, sizeof(*wk), offsetof(struct wk_dev, drm));
	if (IS_ERR(wk)) {
		platform_device_unregister(pdev);
		return PTR_ERR(wk);
	}
	spin_lock_init(&wk->lock);
	init_waitqueue_head(&wk->wait);
	INIT_LIST_HEAD(&wk->tx_queue);
	xa_init(&wk->files);
	xa_init(&wk->requests);
	err = drmm_add_action_or_reset(&wk->drm, wk_dev_release, NULL);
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
		drm_err(&wk->drm, "the pool must be a DAX file, opened read-write\n");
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

	wk->tx = kthread_run(wk_tx_thread, wk, "wulkan-tx");
	if (IS_ERR(wk->tx)) {
		err = PTR_ERR(wk->tx);
		goto err_put;
	}
	wk->rx = kthread_run(wk_rx_thread, wk, "wulkan-rx");
	if (IS_ERR(wk->rx)) {
		err = PTR_ERR(wk->rx);
		goto err_tx;
	}
	err = drm_dev_register(&wk->drm, 0);
	if (err)
		goto err_rx;

	ctl->pdev = pdev;
	ctl->wk = wk;
	return 0;

err_rx:
	kernel_sock_shutdown(wk->sock, SHUT_RDWR);
	kthread_stop(wk->rx);
err_tx:
	kthread_stop(wk->tx);
err_put:
	drm_dev_put(&wk->drm);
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
		drm_dev_unplug(&wk->drm);
		kernel_sock_shutdown(wk->sock, SHUT_RDWR);
		kthread_stop(wk->rx); /* it sets wk->dead */
		kthread_stop(wk->tx);
		drm_dev_put(&wk->drm);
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

MODULE_DESCRIPTION("DRM render node for Venus under WSL2");
MODULE_LICENSE("GPL");

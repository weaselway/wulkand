// SPDX-License-Identifier: GPL-2.0
#include <linux/file.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <drm/drm_drv.h>
#include <drm/drm_edid.h>
#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_probe_helper.h>

#include "wulkan_kms.h"

/*
 * The presenter's side.
 *
 * The presenter's ioctls are allowed on the render node, so anything that can
 * render can also read the screen, see docs/adr/0014. Closing that needs a
 * node or a capability of its own.
 */

static struct wk_output *wk_get_output(struct drm_device *dev, u32 index)
{
	if (index >= WK_MAX_OUTPUTS)
		return NULL;
	return &to_wk_display(dev)->outputs[index];
}

static_assert(WK_MAX_OUTPUTS <= BITS_PER_LONG);

int wk_presenter_open(struct drm_device *dev, struct drm_file *file)
{
	struct wk_presenter *priv = kzalloc(sizeof(*priv), GFP_KERNEL);

	if (!priv)
		return -ENOMEM;
	file->driver_priv = priv;
	return 0;
}

void wk_stop_presenting(struct drm_device *dev, struct wk_presenter *priv)
{
	struct wk_display *disp = to_wk_display(dev);
	unsigned int i;

	/* Nobody is left to acknowledge the frame a flip is waiting for. */
	for (i = 0; i < WK_MAX_OUTPUTS; i++) {
		struct wk_output *out = &disp->outputs[i];

		if (!test_bit(i, &priv->presenting) ||
		    !atomic_dec_and_test(&out->presenters))
			continue;
		spin_lock_irq(&dev->event_lock);
		wk_release_flip_locked(out, U64_MAX);
		spin_unlock_irq(&dev->event_lock);
	}
}

void wk_presenter_postclose(struct drm_device *dev, struct drm_file *file)
{
	wk_stop_presenting(dev, file->driver_priv);
	kfree(file->driver_priv);
	file->driver_priv = NULL;
}

int wk_get_frame_ioctl(struct drm_device *dev, void *data,
			   struct drm_file *file)
{
	struct wk_display *disp = to_wk_display(dev);
	struct wk_presenter *priv = file->driver_priv;
	struct wk_get_frame *args = data;
	struct wk_output *out = wk_get_output(dev, args->output);
	struct drm_framebuffer *fb;
	u64 seen = args->seq;
	long timeout = MAX_SCHEDULE_TIMEOUT;
	long ret;
	int fd = -1, cursor_fd = -1;
	u32 index;

	if (!out || (args->flags & ~WK_GET_FRAME_NOWAIT) || args->pad0)
		return -EINVAL;
	index = out->index;

	if (args->timeout_ms)
		timeout = msecs_to_jiffies(args->timeout_ms);

	/* From here on the file polls readable whenever there is something
	 * this call has not returned yet. */
	WRITE_ONCE(priv->seen_seq[index], seen);
	if (!test_and_set_bit(index, &priv->presenting))
		atomic_inc(&out->presenters);

	if (args->flags & WK_GET_FRAME_NOWAIT) {
		if (READ_ONCE(out->seq) == seen)
			return -EAGAIN;
	} else {
		ret = wait_event_interruptible_timeout(disp->frame_wq,
						       READ_ONCE(out->seq) != seen,
						       timeout);
		if (ret < 0)
			return ret;
		if (!ret)
			return -ETIME;
	}

	memset(args, 0, sizeof(*args));
	args->output = index;
	args->fd = -1;
	args->cursor_fd = -1;

	mutex_lock(&disp->frame_lock);

	/* Reserve the fds before the damage is consumed, so running out of
	 * fds leaves it for the next call. */
	if (out->primary_fb && to_wk_gem(out->primary_fb->obj[0])->shared) {
		fd = get_unused_fd_flags(O_CLOEXEC);
		if (fd < 0) {
			ret = fd;
			goto err_unlock;
		}
	}
	if (out->cursor_fb && to_wk_gem(out->cursor_fb->obj[0])->shared) {
		cursor_fd = get_unused_fd_flags(O_CLOEXEC);
		if (cursor_fd < 0) {
			ret = cursor_fd;
			goto err_put_fd;
		}
	}

	fb = out->primary_fb;
	if (fb) {
		struct wk_gem *gem = to_wk_gem(fb->obj[0]);

		if (gem->shared) {
			fd_install(fd, get_file(gem->shared));
			args->fd = fd;
			args->flags |= WK_FRAME_SHARED;
			args->luid_low = gem->luid_low;
			args->luid_high = gem->luid_high;
		} else if (gem->host_res) {
			args->flags |= WK_FRAME_HOST;
			args->host_res = gem->host_res;
		} else {
			args->flags |= WK_FRAME_DUMB;
		}

		args->flags |= WK_FRAME_PRIMARY;
		args->buffer_id = gem->id;
		args->width = fb->width;
		args->height = fb->height;
		args->format = fb->format->format;
		args->pitch = fb->pitches[0];
	}

	if (disp->owned)
		args->flags |= WK_FRAME_OWNED;
	if (out->damage_full)
		args->flags |= WK_FRAME_DAMAGE_FULL;
	args->colorspace = out->colorspace;
	args->eotf = out->eotf;
	args->num_damage = out->num_damage;
	memcpy(args->damage, out->damage,
	       out->num_damage * sizeof(out->damage[0]));
	out->num_damage = 0;
	out->damage_full = false;

	fb = out->cursor_fb;
	if (fb) {
		struct wk_gem *gem = to_wk_gem(fb->obj[0]);

		/* KWin renders the cursor on the GPU like any other layer. */
		if (gem->shared) {
			fd_install(cursor_fd, get_file(gem->shared));
			args->cursor_fd = cursor_fd;
			args->flags |= WK_FRAME_CURSOR_SHARED;
		}

		args->flags |= WK_FRAME_CURSOR;
		args->cursor_buffer_id = gem->id;
		args->cursor_x = out->cursor_x;
		args->cursor_y = out->cursor_y;
		args->cursor_hot_x = out->cursor_hot_x;
		args->cursor_hot_y = out->cursor_hot_y;
		args->cursor_width = fb->width;
		args->cursor_height = fb->height;
		args->cursor_format = fb->format->format;
		args->cursor_pitch = fb->pitches[0];
	}

	args->seq = out->seq;
	WRITE_ONCE(priv->seen_seq[index], out->seq);
	args->primary_seq = out->primary_seq;
	args->cursor_seq = out->cursor_seq;

	mutex_unlock(&disp->frame_lock);
	return 0;

err_put_fd:
	if (fd >= 0)
		put_unused_fd(fd);
err_unlock:
	mutex_unlock(&disp->frame_lock);
	return ret;
}

int wk_read_pixels_ioctl(struct drm_device *dev, void *data,
			     struct drm_file *file)
{
	struct wk_display *disp = to_wk_display(dev);
	struct wk_read_pixels *args = data;
	struct wk_output *out = wk_get_output(dev, args->output);
	struct drm_framebuffer *fb;
	struct wk_gem *gem;
	u64 size;
	int ret = 0;

	if (!out || args->pad)
		return -EINVAL;

	mutex_lock(&disp->frame_lock);
	switch (args->plane) {
	case WK_PLANE_PRIMARY:
		fb = out->primary_fb;
		break;
	case WK_PLANE_CURSOR:
		fb = out->cursor_fb;
		break;
	default:
		fb = NULL;
		ret = -EINVAL;
		break;
	}
	if (fb)
		drm_framebuffer_get(fb);
	mutex_unlock(&disp->frame_lock);

	if (!fb)
		return ret ?: -ENOENT;

	gem = to_wk_gem(fb->obj[0]);
	size = (u64)fb->pitches[0] * fb->height;
	if (!gem->vaddr || fb->offsets[0] || size > gem->base.size) {
		ret = -EINVAL;
	} else if (size > args->size) {
		ret = -ENOSPC;
	} else if (copy_to_user(u64_to_user_ptr(args->data), gem->vaddr, size)) {
		ret = -EFAULT;
	}

	args->width = fb->width;
	args->height = fb->height;
	args->format = fb->format->format;
	args->pitch = fb->pitches[0];

	drm_framebuffer_put(fb);
	return ret;
}

int wk_ack_frame_ioctl(struct drm_device *dev, void *data,
			   struct drm_file *file)
{
	struct wk_ack_frame *args = data;
	struct wk_output *out = wk_get_output(dev, args->output);

	if (!out || args->pad)
		return -EINVAL;

	spin_lock_irq(&dev->event_lock);
	if (args->primary_seq > out->acked_seq)
		out->acked_seq = args->primary_seq;
	wk_release_flip_locked(out, out->acked_seq);
	spin_unlock_irq(&dev->event_lock);
	return 0;
}

int wk_set_mode_ioctl(struct drm_device *dev, void *data,
			  struct drm_file *file)
{
	struct wk_display *disp = to_wk_display(dev);
	struct wk_set_mode *args = data;
	struct wk_output *out = wk_get_output(dev, args->output);
	bool connected = args->flags & WK_MODE_CONNECTED;
	unsigned int mhz = args->refresh_mhz;
	void *edid = NULL, *old_edid = NULL;
	bool changed;

	if (!out || (args->flags & ~WK_MODE_CONNECTED))
		return -EINVAL;
	if (connected &&
	    (args->width < 64 || args->width > WK_MAX_DIMENSION ||
	     args->height < 64 || args->height > WK_MAX_DIMENSION ||
	     args->x > WK_MAX_POSITION || args->y > WK_MAX_POSITION ||
	     (mhz && (mhz < 1000 || mhz > WK_MAX_REFRESH_MHZ))))
		return -EINVAL;
	if (!mhz)
		mhz = wk_default_refresh_mhz();

	if (connected && args->edid_size) {
		const struct drm_edid *drm_edid;
		bool valid;

		if (args->edid_size % EDID_LENGTH ||
		    args->edid_size > 4 * EDID_LENGTH)
			return -EINVAL;
		edid = memdup_user(u64_to_user_ptr(args->edid), args->edid_size);
		if (IS_ERR(edid))
			return PTR_ERR(edid);
		drm_edid = drm_edid_alloc(edid, args->edid_size);
		if (!drm_edid) {
			kfree(edid);
			return -ENOMEM;
		}
		valid = drm_edid_valid(drm_edid);
		drm_edid_free(drm_edid);
		if (!valid) {
			kfree(edid);
			return -EINVAL;
		}
	}

	mutex_lock(&disp->frame_lock);
	if (!connected) {
		changed = out->connected;
		out->connected = false;
	} else {
		changed = !out->connected ||
			  out->mode_width != args->width ||
			  out->mode_height != args->height ||
			  out->mode_refresh_mhz != mhz ||
			  out->x != args->x || out->y != args->y ||
			  out->width_mm != args->width_mm ||
			  out->height_mm != args->height_mm ||
			  out->edid_size != args->edid_size ||
			  (edid && memcmp(out->edid, edid, args->edid_size));
		out->connected = true;
		out->mode_width = args->width;
		out->mode_height = args->height;
		out->mode_refresh_mhz = mhz;
		out->x = args->x;
		out->y = args->y;
		out->width_mm = args->width_mm;
		out->height_mm = args->height_mm;
		old_edid = out->edid;
		out->edid = edid;
		out->edid_size = args->edid_size;
	}
	mutex_unlock(&disp->frame_lock);
	kfree(old_edid);

	/* The compositor probes the connectors again and finds the change. */
	if (changed)
		drm_kms_helper_hotplug_event(dev);
	return 0;
}

int wk_shift_vblank_ioctl(struct drm_device *dev, void *data,
			      struct drm_file *file)
{
	struct wk_shift_vblank *args = data;
	struct wk_output *out = wk_get_output(dev, args->output);
	u64 mode_ns;

	if (!out || args->shift_ns < -NSEC_PER_SEC || args->shift_ns > NSEC_PER_SEC)
		return -EINVAL;
	if (args->period_ns) {
		mode_ns = div_u64(1000000000000ull, READ_ONCE(out->mode_refresh_mhz));
		if (abs_diff((u64)args->period_ns, mode_ns) > mode_ns / 100)
			return -EINVAL;
	}

	WRITE_ONCE(out->vblank_period_ns, args->period_ns);
	atomic64_set(&out->vblank_shift_ns, args->shift_ns);
	return 0;
}


/* A presenter waits for the next commit in poll(), next to its sockets, and
 * then fetches it with WK_GET_FRAME. Everyone else gets drm_poll() as it
 * is: the compositor's page-flip events arrive through it. */
__poll_t wk_poll(struct file *filp, struct poll_table_struct *wait)
{
	struct drm_file *file = filp->private_data;
	struct wk_display *disp = to_wk_display(file->minor->dev);
	struct wk_presenter *priv = file->driver_priv;
	__poll_t mask = drm_poll(filp, wait);
	unsigned int i;

	if (!READ_ONCE(priv->presenting))
		return mask;

	poll_wait(filp, &disp->frame_wq, wait);
	for (i = 0; i < WK_MAX_OUTPUTS; i++) {
		if (test_bit(i, &priv->presenting) &&
		    READ_ONCE(disp->outputs[i].seq) !=
		    READ_ONCE(priv->seen_seq[i]))
			mask |= EPOLLIN | EPOLLRDNORM;
	}
	/* wulkan's device goes when its host does; the presenter starts over */
	if (drm_dev_is_unplugged(&disp->base))
		mask |= EPOLLERR | EPOLLHUP;
	return mask;
}

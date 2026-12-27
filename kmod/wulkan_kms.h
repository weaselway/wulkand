/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What wulkan_drv.c shares with the virtual display (wulkan_kms.c) and the ioctls of
 * its presenter (wulkan_presenter.c). Both started as copies of dxgdrm's.
 */
#ifndef WULKAN_KMS_H
#define WULKAN_KMS_H

#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/timer.h>
#include <linux/wait.h>

#include <drm/drm_crtc.h>
#include <drm/drm_device.h>
#include <drm/drm_encoder.h>
#include <drm/drm_gem.h>
#include <drm/drm_plane.h>
#include <drm/drm_vblank.h>

#include "../proto/wulkan_display.h"

/*
 * One output of the virtual display: a CRTC with its planes, encoder and
 * connector, and what the presenter is told about it.
 */
struct wk_output {
	unsigned int index;

	struct drm_plane primary;
	struct drm_plane cursor;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;

	/* What the presenter is told, see wk_get_frame_ioctl(). Under the
	 * device's frame_lock. */
	u64 seq;
	u64 primary_seq;
	u64 cursor_seq;
	struct drm_framebuffer *primary_fb;
	struct drm_framebuffer *cursor_fb;
	int cursor_x, cursor_y;
	int cursor_hot_x, cursor_hot_y;
	struct wk_rect damage[WK_MAX_DAMAGE_RECTS];
	unsigned int num_damage;
	bool damage_full;
	/* The connector's Colorspace and EOTF of the frame, see
	 * wk_crtc_atomic_begin(). */
	u32 colorspace, eotf;

	/* Whether the connector is connected, and the one mode it offers and
	 * where it sits, see wk_set_mode_ioctl(). Under frame_lock. */
	bool connected;
	unsigned int mode_width, mode_height, mode_refresh_mhz;
	unsigned int x, y, width_mm, height_mm;
	/* From the presenter, NULL for none. */
	void *edid;
	size_t edid_size;

	/* A Colorspace or EOTF the commit in progress brings, not yet told to
	 * the presenter. Only the commit touches these. */
	bool tag_pending;
	u32 pending_colorspace, pending_eotf;

	/*
	 * Flip throttling, see wk_crtc_atomic_flush(). @flip_seq is the
	 * primary_seq of the commit in progress if it brought a new frame, 0
	 * otherwise; only the commit itself touches it. The rest is under
	 * the device's event_lock.
	 */
	u64 flip_seq;
	u64 acked_seq;
	u64 held_seq;
	struct drm_pending_vblank_event *held_event;
	/* A vblank reference held with it, and the count it was held at. */
	bool held_vblank;
	u64 held_count;
	struct timer_list flip_timer;
	/* Open files that have called WK_GET_FRAME for this output. */
	atomic_t presenters;

	/* See wk_crtc_handle_vblank_timeout(). */
	atomic64_t vblank_shift_ns;
	u32 vblank_period_ns;
	ktime_t vblank_anchor;
};

struct wk_display {
	struct drm_device base;

	struct wk_output outputs[WK_MAX_OUTPUTS];

	/* Guards what the presenter is told about every output. */
	struct mutex frame_lock;
	wait_queue_head_t frame_wq;
	/* A client holds DRM master, and @owned once it has committed to a
	 * primary plane, see WK_FRAME_OWNED. Under frame_lock. */
	bool master;
	bool owned;

	struct drm_property *hotplug_mode_update;
};

#define to_wk_display(dev) container_of(dev, struct wk_display, base)

/* A dumb buffer (@vaddr) or a resource of wulkan-host.exe. */
struct wk_bo {
	struct drm_gem_object base;
	u32 res;	/* the resource id; dumb buffers have one of their own too */
	void *vaddr;
	u64 pool_offset;
};

#define to_wk_bo(obj) container_of(obj, struct wk_bo, base)

/* A D3D12 texture. The same as DRM_FORMAT_MOD_WK_SCANOUT in the host. */
#define WK_FORMAT_MOD_SCANOUT (0x70ull << 56 | 2)

/* What poll() needs to know about an open file: the outputs it has called
 * WK_GET_FRAME for, and the sequence number that call last left it with
 * for each. The start of drm_file.driver_priv. */
struct wk_presenter {
	unsigned long presenting;	/* bit i: output i */
	u64 seen_seq[WK_MAX_OUTPUTS];
};

#define WK_MAX_DIMENSION	8192
#define WK_MAX_REFRESH_MHZ	1000000
#define WK_DEFAULT_REFRESH_MHZ	60000
/* Where an output may sit in the layout: far enough for every output side by side. */
#define WK_MAX_POSITION	(WK_MAX_DIMENSION * WK_MAX_OUTPUTS)

/* wulkan_kms.c */
int wk_display_init(struct wk_display *disp);
void wk_display_fini(struct wk_display *disp);
void wk_release_flip_locked(struct wk_output *out, u64 seq);
void wk_master_set(struct drm_device *dev, struct drm_file *file,
		   bool from_open);
void wk_master_drop(struct drm_device *dev, struct drm_file *file);

/* wulkan_presenter.c */
void wk_stop_presenting(struct drm_device *dev, struct wk_presenter *priv);
int wk_get_frame_ioctl(struct drm_device *dev, void *data,
		       struct drm_file *file);
int wk_read_pixels_ioctl(struct drm_device *dev, void *data,
			 struct drm_file *file);
int wk_ack_frame_ioctl(struct drm_device *dev, void *data,
		       struct drm_file *file);
int wk_set_mode_ioctl(struct drm_device *dev, void *data,
		      struct drm_file *file);
int wk_shift_vblank_ioctl(struct drm_device *dev, void *data,
			  struct drm_file *file);
__poll_t wk_poll(struct file *filp, struct poll_table_struct *wait);

#endif /* WULKAN_KMS_H */

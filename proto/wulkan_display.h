/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * The presenter's side of the virtual display.
 *
 * The DRM device has WK_MAX_OUTPUTS outputs, each a CRTC with a primary and a cursor
 * plane, an encoder and a connector, and nothing behind them. Output 0 is connected
 * from the start; the others are disconnected until a presenter connects them with
 * WK_SET_MODE. What the compositor commits is handed to a presenter through the ioctls
 * below, which gets it to Windows. Each of them takes the output it is about; an output
 * out of range is -EINVAL.
 *
 * A framebuffer is one of two things: a D3D12 texture of wulkan-host.exe, of which the
 * presenter gets the resource id, or a dumb buffer, which it reads with WK_READ_PIXELS.
 * A cursor is always a dumb buffer.
 *
 * weaselwayd is the one presenter and uses the same code for dxgdrm. So the structs, the
 * flags and the order of the ioctls have to stay the same as in dxgdrm_drm.h; what only
 * dxgdrm uses is reserved here. What dxgdrm lacks (WK_FRAME_HOST, @host_res and the
 * higher ioctl numbers), weaselwayd defines itself.
 */
#ifndef WULKAN_DISPLAY_H
#define WULKAN_DISPLAY_H

#ifdef __KERNEL__
#include <uapi/drm/drm.h>
#else
#include "drm.h"
#endif

#define WK_MAX_OUTPUTS		4
#define WK_MAX_DAMAGE_RECTS	16

/* In: return -EAGAIN at once if there is nothing new. */
#define WK_GET_FRAME_NOWAIT	(1 << 0)

/* Out: the primary plane has a framebuffer. */
#define WK_FRAME_PRIMARY	(1 << 0)
/* 1 << 1 is reserved. */
/* It is a dumb buffer, to be read with WK_READ_PIXELS. */
#define WK_FRAME_DUMB		(1 << 2)
/* Too many rects, or a new buffer layout: treat the whole frame as damaged. */
#define WK_FRAME_DAMAGE_FULL	(1 << 3)
/* The cursor plane has a framebuffer. */
#define WK_FRAME_CURSOR		(1 << 4)
/* 1 << 5 is reserved. */
/*
 * A compositor controls the display: it holds DRM master and has committed to
 * a primary plane since it took it. Holding master alone is not enough, since
 * whatever opens the card node first gets it, a probe too. Without this flag
 * the planes may still have framebuffers: a compositor leaves its last frame
 * up when it exits, as on real hardware, so that the next one can take over
 * without a black frame in between. It is then nobody's frame, and stays until
 * someone commits again. The flag is the same on every output; it changing
 * bumps @seq of every output like a commit does.
 */
#define WK_FRAME_OWNED		(1 << 6)
/* It is a texture of wulkan-host.exe, and @host_res is its resource id. */
#define WK_FRAME_HOST		(1 << 7)

struct wk_rect {
	__s32 x1, y1, x2, y2;
};

struct wk_get_frame {
	/**
	 * @seq: in, the sequence number of @output the caller has already
	 * seen (0 at first); out, the current one. The call blocks until
	 * they differ. Every commit that touches either plane of the output
	 * bumps it.
	 *
	 * After the first call for an output the file also polls readable
	 * (POLLIN) while that output's number differs from the one this call
	 * last returned for it, so a presenter can wait in poll() and then
	 * fetch each output with WK_GET_FRAME_NOWAIT.
	 */
	__u64 seq;
	/** @output: in, 0 to WK_MAX_OUTPUTS - 1. */
	__u32 output;
	/** @timeout_ms: in, give up with -ETIME after this long; 0 waits forever. */
	__u32 timeout_ms;
	/** @flags: in, WK_GET_FRAME_*; out, WK_FRAME_*. */
	__u32 flags;
	__u32 pad0;

	/**
	 * @buffer_id: out, identifies the buffer behind the primary plane for
	 * as long as it exists, so the presenter can cache its import. Unique
	 * across outputs.
	 */
	__u64 buffer_id;
	/** @primary_seq: out, bumped when the primary plane's content changes. */
	__u64 primary_seq;
	/** @cursor_seq: out, bumped when the cursor image changes (not on moves). */
	__u64 cursor_seq;

	__u32 width;
	__u32 height;
	__u32 format;	/* DRM_FORMAT_* */
	__u32 pitch;

	/** @reserved_fd: out, -1. */
	__s32 reserved_fd;
	/** @num_damage: out, rects in @damage, accumulated since the last call. */
	__u32 num_damage;
	struct wk_rect damage[WK_MAX_DAMAGE_RECTS];

	/* Cursor plane: top-left position on the CRTC and image size. */
	__s32 cursor_x;
	__s32 cursor_y;
	__u32 cursor_width;
	__u32 cursor_height;
	/**
	 * @cursor_hot_x: the point inside the image that is the pointer
	 * position, as the compositor set it through HOTSPOT_X/HOTSPOT_Y. Zero
	 * if it sets none.
	 */
	__s32 cursor_hot_x;
	__s32 cursor_hot_y;
	__u32 cursor_format;
	__u32 cursor_pitch;
	/** @cursor_buffer_id: like @buffer_id, for the cursor plane. */
	__u64 cursor_buffer_id;
	/** @reserved_cursor_fd: out, -1. */
	__s32 reserved_cursor_fd;
	/** @reserved: out, 0. */
	__u32 reserved[3];

	/**
	 * @colorspace: out, the connector's "Colorspace" property for this
	 * frame, a DRM_MODE_COLORIMETRY_* value: 0 default, 9 BT2020_RGB.
	 * A change counts as a new frame with WK_FRAME_DAMAGE_FULL.
	 */
	__u32 colorspace;
	/**
	 * @eotf: out, the transfer curve from the connector's
	 * "HDR_OUTPUT_METADATA" property, as in CTA-861: 0 SDR, 2 PQ; 0
	 * without a metadata blob. Like @colorspace.
	 */
	__u32 eotf;
	/** @host_res: out, valid if WK_FRAME_HOST. */
	__u32 host_res;
	__u32 pad1;
};

#define WK_PLANE_PRIMARY	0
#define WK_PLANE_CURSOR	1

struct wk_read_pixels {
	/** @output: in, 0 to WK_MAX_OUTPUTS - 1. */
	__u32 output;
	/** @plane: WK_PLANE_*. Its framebuffer must be a dumb buffer. */
	__u32 plane;
	/** @size: bytes available at @data. */
	__u32 size;
	__u32 pad;
	/** @data: user pointer the pixels are copied to, pitch * height bytes. */
	__u64 data;
	/* out */
	__u32 width;
	__u32 height;
	__u32 format;
	__u32 pitch;
};

/**
 * struct wk_ack_frame - the presenter has taken a frame
 *
 * While a presenter is attached to an output (a file that has called
 * WK_GET_FRAME for it is open), the page flip that brought a new frame to
 * that output completes only when this is called with that frame's
 * primary_seq or a later one, or after 100 ms. The compositor does not start its
 * next frame for that output before that, which is how it is held to the
 * presenter's pace.
 *
 * "Taken" means that the presenter no longer reads the frame before: the compositor
 * renders to that buffer next.
 */
struct wk_ack_frame {
	/** @primary_seq: in, as WK_GET_FRAME returned it for @output. */
	__u64 primary_seq;
	/** @output: in, 0 to WK_MAX_OUTPUTS - 1. */
	__u32 output;
	__u32 pad;
};

/* The output is connected. Without it, the other fields are ignored. */
#define WK_MODE_CONNECTED	(1 << 0)

/**
 * struct wk_set_mode - connect, disconnect or resize an output
 *
 * A connected output's connector offers exactly one mode, of this size, and a
 * hotplug event tells the compositor to look. It is the compositor that
 * switches; the presenter sees the new size in the frames that follow.
 */
struct wk_set_mode {
	/** @output: in, 0 to WK_MAX_OUTPUTS - 1. */
	__u32 output;
	/** @flags: in, WK_MODE_*. */
	__u32 flags;
	__u32 width;
	__u32 height;
	/**
	 * @refresh_mhz: the mode's refresh rate in millihertz, 1 to 1000 Hz;
	 * 0 for 60 Hz. The compositor's frame clock runs at this rate; frames
	 * are still held to the presenter's pace by WK_ACK_FRAME.
	 */
	__u32 refresh_mhz;
	/**
	 * @x: the connector's "suggested X" and "suggested Y" properties,
	 * where the output sits in the client's layout. Compositors that
	 * follow hotplug_mode_update (mutter) place it there.
	 */
	__u32 x;
	__u32 y;
	/** @width_mm: the physical size, 0 if unknown. */
	__u32 width_mm;
	__u32 height_mm;
	/**
	 * @edid_size: bytes at @edid: 0 for no EDID, or 128 to 512 in steps
	 * of 128. The connector's EDID property and display info come from
	 * it; the modes do not. Ignored when disconnecting. Different bytes
	 * count as a change.
	 */
	__u32 edid_size;
	/** @edid: user pointer to the EDID. */
	__u64 edid;
};

/**
 * struct wk_shift_vblank - move an output's virtual vblank in time
 *
 * Moves the vblank by @shift_ns, later if positive. A presenter uses it to
 * line the compositor's frames up with the client's monitor. The vblank moves
 * by at most a 32nd of a frame per vblank until the whole shift is applied;
 * a later call replaces what is not applied yet.
 */
struct wk_shift_vblank {
	/** @shift_ns: in, -1 s to 1 s. */
	__s64 shift_ns;
	/** @output: in, 0 to WK_MAX_OUTPUTS - 1. */
	__u32 output;
	/**
	 * @period_ns: in, the time from one vblank to the next from now on,
	 * to run at the client's monitor's real rate rather than the mode's;
	 * within 1% of the mode's period. 0 for the mode's period.
	 */
	__u32 period_ns;
};

/* virtio_gpu's ioctls have the numbers below. */
#define DRM_WK_GET_FRAME	0x21
#define DRM_WK_READ_PIXELS	0x22
#define DRM_WK_ACK_FRAME	0x23
#define DRM_WK_SET_MODE		0x24
#define DRM_WK_SHIFT_VBLANK	0x25

#define DRM_IOCTL_WK_GET_FRAME \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WK_GET_FRAME, struct wk_get_frame)
#define DRM_IOCTL_WK_READ_PIXELS \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WK_READ_PIXELS, struct wk_read_pixels)
#define DRM_IOCTL_WK_ACK_FRAME \
	DRM_IOW(DRM_COMMAND_BASE + DRM_WK_ACK_FRAME, struct wk_ack_frame)
#define DRM_IOCTL_WK_SET_MODE \
	DRM_IOW(DRM_COMMAND_BASE + DRM_WK_SET_MODE, struct wk_set_mode)
#define DRM_IOCTL_WK_SHIFT_VBLANK \
	DRM_IOW(DRM_COMMAND_BASE + DRM_WK_SHIFT_VBLANK, struct wk_shift_vblank)

#endif /* WULKAN_DISPLAY_H */

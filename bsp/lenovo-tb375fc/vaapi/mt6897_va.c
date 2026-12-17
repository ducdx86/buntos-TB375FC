// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 buntOS contributors
/*
 * VA-API on top of the stateful V4L2 decoder of the MT6897 (mt6897-vdec).
 *
 * The decoder reads the stream itself, so a picture is just the bytes of its
 * slices, queued as one buffer. Frames come back as plain NV12 in capture
 * buffers, in the order of display. A surface is whichever capture buffer its
 * picture arrived in, and it is handed to the application as a dma-buf: no
 * pixel is copied here.
 *
 * VA-API works in the order of decoding and wants every picture in the surface
 * the application named. Pictures are matched to frames by a number carried in
 * the timestamp of the buffers.
 *
 * VP9 has frames that are decoded and not shown, which an application may show
 * later without telling the driver (show_existing_frame). The decoder never
 * puts such a frame out by itself, so right after it the driver sends the
 * one-byte frame that shows it. That frame changes nothing in the state of a
 * VP9 decoder.
 *
 * H.264 comes from the application as parsed parameters and bare slice NAL
 * units, while the decoder wants the whole stream. The sequence and picture
 * parameter sets are therefore written again from the picture parameters and
 * sent ahead of the slices of every picture, each with a start code. Frames of
 * H.264 come out in display order, so a frame with a later number does not mean
 * that an earlier picture was lost. Field pictures, pic_order_cnt_type 1, other
 * than 8 bit 4:2:0 and scaling lists that are not flat are refused: the
 * application then decodes in software.
 *
 * The structure follows vaapi-mtk-vcp of the MT6895-Mainline project (MIT),
 * which does the same for the sibling SoC and its own kernel driver. The
 * writing of the parameter sets follows its va_mtkvcp_ps.c.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <drm/drm_fourcc.h>
#include <linux/videodev2.h>
#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_drmcommon.h>
#include <va/va_dec_hevc.h>

#define DECODER_NAME	"mt6897-vdec"
#define MAX_W		4096
#define MAX_H		2176
#define MIN_W		64
#define MIN_H		64

#define N_CONFIG	16
#define N_CONTEXT	4
#define N_SURFACE	128
#define N_BUFFER	1024
#define N_IMAGE		16
#define N_OUT		6	/* buffers for the stream */
#define N_CAP		32	/* buffers for frames, at most */
#define N_CAP_FIRST	4	/* more are made when pictures wait for one */
#define N_SLICE		128	/* H.264 slices in one picture, at most */
#define N_PPS		8	/* picture parameter sets one picture refers to, at most */

#define ID_CONFIG	0x01000000u
#define ID_CONTEXT	0x02000000u
#define ID_SURFACE	0x04000000u
#define ID_BUFFER	0x08000000u
#define ID_IMAGE	0x10000000u

#define HEADER_WAIT_MS	5000
#define SUBMIT_WAIT_MS	4000
#define EXPORT_WAIT_MS	2000
#define CLOSE_WAIT_MS	100

enum { S_EMPTY, S_PENDING, S_READY, S_FAILED };

struct config {
	bool used;
	VAProfile profile;
};

static bool is_h264(VAProfile p)
{
	return p == VAProfileH264ConstrainedBaseline || p == VAProfileH264Main || p == VAProfileH264High;
}

static bool is_hevc(VAProfile p)
{
	return p == VAProfileHEVCMain;
}

static bool profile_ok(VAProfile p)
{
	return p == VAProfileVP9Profile0 || is_h264(p) || is_hevc(p);
}

struct surface {
	bool used;
	int width, height;
	int state;
	int ctx;		/* the context that decodes into it, or -1 */
	unsigned int ctx_gen;
	int cap;		/* its capture buffer in that context, or -1 */
	int fd;			/* the frame as a dma-buf, or -1 */
	uint32_t stride, lines, size;
	uint64_t cookie;
};

struct buffer {
	bool used;
	VABufferType type;
	unsigned int size, count;
	void *data;
};

struct image {
	bool used;
	VAImage va;
};

struct context {
	bool used;
	unsigned int gen;
	int fd;
	int width, height;
	int nout;
	void *out_map[N_OUT];
	size_t out_len;
	bool out_busy[N_OUT];
	bool capturing;
	struct v4l2_format cap_fmt;
	int ncap, queued;
	int cap_fd[N_CAP];
	uint32_t stride, lines, size;
	uint64_t seq;
	int target;		/* the surface of the picture being put together, or -1 */
	uint8_t *au;
	size_t au_len, au_cap;
	bool failed;
	VAProfile profile;
	/* H.264 & HEVC: what the picture being put together brought along */
	VAPictureParameterBufferH264 h264_pic;
	bool h264_pic_ok, h264_slice_ok, h264_ref_set, h264_refused;
	unsigned int h264_ref_l0, h264_ref_l1;
	VAPictureParameterBufferHEVC hevc_pic;
	bool hevc_pic_ok, hevc_slice_ok, hevc_refused;
	uint32_t hevc_sp_off[N_SLICE], hevc_sp_sz[N_SLICE];
	int n_hevc_sp;
	size_t slice_off[N_SLICE];
	int nslices;
};

struct driver {
	pthread_mutex_t lock;
	char node[32];
	unsigned int gen;
	struct config configs[N_CONFIG];
	struct context contexts[N_CONTEXT];
	struct surface surfaces[N_SURFACE];
	struct buffer buffers[N_BUFFER];
	struct image images[N_IMAGE];
};

static bool debug_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("MT6897_VA_DEBUG");

		on = e && *e && *e != '0';
	}
	return on;
}

__attribute__((format(printf, 1, 2)))
static void dbg(const char *fmt, ...)
{
	va_list ap;

	if (!debug_on())
		return;
	fputs("mt6897-va: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do {
		r = ioctl(fd, req, arg);
	} while (r < 0 && errno == EINTR);
	return r;
}

static struct driver *drv(VADriverContextP ctx)
{
	return ctx->pDriverData;
}

/* The decoder among the video devices: the number of the node is not fixed */
static int find_node(char *node, size_t len)
{
	const char *env = getenv("MT6897_VA_NODE");
	int i;

	if (env && *env) {
		snprintf(node, len, "%s", env);
		return 0;
	}
	for (i = 0; i < 64; i++) {
		struct v4l2_capability cap;
		int fd, r;

		snprintf(node, len, "/dev/video%d", i);
		fd = open(node, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		r = xioctl(fd, VIDIOC_QUERYCAP, &cap);
		close(fd);
		if (!r && !strcmp((const char *)cap.driver, DECODER_NAME))
			return 0;
	}
	return -1;
}

/* Handles */

static struct config *get_config(struct driver *d, VAConfigID id)
{
	unsigned int i = id - ID_CONFIG;

	return i < N_CONFIG && d->configs[i].used ? &d->configs[i] : NULL;
}

static struct context *get_context(struct driver *d, VAContextID id)
{
	unsigned int i = id - ID_CONTEXT;

	return i < N_CONTEXT && d->contexts[i].used ? &d->contexts[i] : NULL;
}

static struct surface *get_surface(struct driver *d, VASurfaceID id)
{
	unsigned int i = id - ID_SURFACE;

	return i < N_SURFACE && d->surfaces[i].used ? &d->surfaces[i] : NULL;
}

static struct buffer *get_buffer(struct driver *d, VABufferID id)
{
	unsigned int i = id - ID_BUFFER;

	return i < N_BUFFER && d->buffers[i].used ? &d->buffers[i] : NULL;
}

static struct image *get_image(struct driver *d, VAImageID id)
{
	unsigned int i = id - ID_IMAGE;

	return i < N_IMAGE && d->images[i].used ? &d->images[i] : NULL;
}

/* The context a surface still decodes into, if that context is alive */
static struct context *surface_context(struct driver *d, struct surface *s)
{
	struct context *c;

	if (s->ctx < 0)
		return NULL;
	c = &d->contexts[s->ctx];
	return c->used && c->gen == s->ctx_gen ? c : NULL;
}

/* The decoder */

static int queue_cap(struct context *c, int i)
{
	struct v4l2_plane pl = { 0 };
	struct v4l2_buffer b = {
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_MMAP,
		.index = i, .length = 1, .m.planes = &pl,
	};

	if (xioctl(c->fd, VIDIOC_QBUF, &b) < 0) {
		dbg("queue frame buffer %d: %s", i, strerror(errno));
		return -1;
	}
	c->queued++;
	return 0;
}

static int export_cap(struct context *c, int i)
{
	struct v4l2_exportbuffer e = {
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .index = i, .flags = O_RDONLY | O_CLOEXEC,
	};

	if (xioctl(c->fd, VIDIOC_EXPBUF, &e) < 0) {
		dbg("export frame buffer %d: %s", i, strerror(errno));
		return -1;
	}
	c->cap_fd[i] = e.fd;
	return 0;
}

/* One more frame buffer, for when every one is held by a surface */
static int add_cap(struct context *c)
{
	struct v4l2_create_buffers cb = {
		.count = 1, .memory = V4L2_MEMORY_MMAP, .format = c->cap_fmt,
	};

	if (c->ncap >= N_CAP)
		return -1;
	if (xioctl(c->fd, VIDIOC_CREATE_BUFS, &cb) < 0 || cb.count < 1 || (int)cb.index != c->ncap) {
		dbg("one more frame buffer: %s", strerror(errno));
		return -1;
	}
	if (export_cap(c, c->ncap) < 0)
		return -1;
	c->ncap++;
	return queue_cap(c, c->ncap - 1);
}

/* The decoder has read the headers: it now says what its frames look like */
static int start_capture(struct context *c)
{
	struct v4l2_format *f = &c->cap_fmt;
	struct v4l2_requestbuffers rb = {
		.count = N_CAP_FIRST, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_MMAP,
	};
	int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	unsigned int i;

	memset(f, 0, sizeof(*f));
	f->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	if (xioctl(c->fd, VIDIOC_G_FMT, f) < 0)
		return -1;
	if (f->fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12 || f->fmt.pix_mp.num_planes != 1) {
		dbg("frames are not plain NV12");
		return -1;
	}
	c->stride = f->fmt.pix_mp.plane_fmt[0].bytesperline;
	c->lines = f->fmt.pix_mp.height;
	c->size = f->fmt.pix_mp.plane_fmt[0].sizeimage;
	if (c->stride < (uint32_t)c->width || c->lines < (uint32_t)c->height ||
	    (uint64_t)c->stride * c->lines * 3 / 2 > c->size) {
		dbg("frames of %ux%u in %u bytes do not hold %dx%d", c->stride, c->lines, c->size,
		    c->width, c->height);
		return -1;
	}
	if (xioctl(c->fd, VIDIOC_REQBUFS, &rb) < 0 || rb.count < 1)
		return -1;
	for (i = 0; i < rb.count && i < N_CAP; i++) {
		if (export_cap(c, i) < 0)
			return -1;
		c->ncap = i + 1;
		if (queue_cap(c, i) < 0)
			return -1;
	}
	if (xioctl(c->fd, VIDIOC_STREAMON, &type) < 0) {
		dbg("start of frames: %s", strerror(errno));
		return -1;
	}
	c->capturing = true;
	dbg("frames %ux%u, %u bytes, %d buffers", c->stride, c->lines, c->size, c->ncap);
	return 0;
}

static uint64_t tv_to_cookie(const struct timeval *tv)
{
	return (uint64_t)tv->tv_sec * 1000000 + tv->tv_usec;
}

/* A frame came out: it belongs to the surface whose picture carried its number */
static void frame_done(struct driver *d, struct context *c, int ci, int i, uint64_t cookie, bool bad)
{
	struct surface *s, *hit = NULL;
	int k;

	for (k = 0; k < N_SURFACE; k++) {
		s = &d->surfaces[k];
		if (!s->used || s->state != S_PENDING || s->ctx != ci || s->ctx_gen != c->gen)
			continue;
		if (s->cookie == cookie)
			hit = s;
		else if (s->cookie < cookie && !is_h264(c->profile) && !is_hevc(c->profile))
			s->state = S_FAILED;	/* VP9 frames come in order: this one was skipped */
	}
	if (!hit || bad) {
		if (hit)
			hit->state = S_FAILED;
		queue_cap(c, i);
		return;
	}
	hit->fd = fcntl(c->cap_fd[i], F_DUPFD_CLOEXEC, 0);
	if (hit->fd < 0) {
		hit->state = S_FAILED;
		queue_cap(c, i);
		return;
	}
	hit->cap = i;
	hit->stride = c->stride;
	hit->lines = c->lines;
	hit->size = c->size;
	hit->state = S_READY;
}

static void take_frames(struct driver *d, struct context *c, int ci)
{
	while (c->capturing) {
		struct v4l2_plane pl = { 0 };
		struct v4l2_buffer b = {
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_MMAP,
			.length = 1, .m.planes = &pl,
		};

		if (xioctl(c->fd, VIDIOC_DQBUF, &b) < 0)
			return;
		c->queued--;
		if ((int)b.index >= c->ncap)
			continue;
		if (!pl.bytesused) {	/* the empty buffer at the end of a stream */
			queue_cap(c, b.index);
			continue;
		}
		frame_done(d, c, ci, b.index, tv_to_cookie(&b.timestamp), b.flags & V4L2_BUF_FLAG_ERROR);
	}
}

/* Stream buffers the decoder has read are free again */
static void take_stream_buffers(struct driver *d, struct context *c, int ci)
{
	for (;;) {
		struct v4l2_plane pl = { 0 };
		struct v4l2_buffer b = {
			.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP,
			.length = 1, .m.planes = &pl,
		};
		int k;

		if (xioctl(c->fd, VIDIOC_DQBUF, &b) < 0)
			return;
		if ((int)b.index < c->nout)
			c->out_busy[b.index] = false;
		if (!(b.flags & V4L2_BUF_FLAG_ERROR))
			continue;
		/* The decoder could not read it: no frame will come for it */
		for (k = 0; k < N_SURFACE; k++) {
			struct surface *s = &d->surfaces[k];

			if (s->used && s->state == S_PENDING && s->ctx == ci && s->ctx_gen == c->gen &&
			    s->cookie == tv_to_cookie(&b.timestamp))
				s->state = S_FAILED;
		}
	}
}

static void take_events(struct context *c)
{
	struct v4l2_event ev;

	while (!xioctl(c->fd, VIDIOC_DQEVENT, &ev)) {
		if (ev.type != V4L2_EVENT_SOURCE_CHANGE)
			continue;
		if (c->capturing) {
			/* The application makes a new context for a new size */
			dbg("the picture changed in the middle of the stream");
			c->failed = true;
		} else if (start_capture(c) < 0) {
			c->failed = true;
		}
	}
}

/*
 * Wait for the decoder for at most @timeout_ms and take what it has.
 * Returns 0 after a timeout, -1 when there is nothing to wait for.
 */
static int pump(struct driver *d, struct context *c, int timeout_ms, bool want_out)
{
	int ci = c - d->contexts;
	struct pollfd p = {
		.fd = c->fd,
		.events = POLLPRI | (c->capturing ? POLLIN : 0) | (want_out ? POLLOUT : 0),
	};
	int r = poll(&p, 1, timeout_ms);

	if (r < 0)
		return errno == EINTR ? 1 : -1;
	if (!r)
		return 0;
	take_events(c);
	take_frames(d, c, ci);
	take_stream_buffers(d, c, ci);
	if (!(p.revents & (POLLPRI | POLLIN | POLLOUT)))
		return -1;	/* nothing is queued on either side */
	return 1;
}

/* Queue @len bytes of the stream with the number @cookie */
static int submit(struct driver *d, struct context *c, const uint8_t *data, size_t len, uint64_t cookie)
{
	int ci = c - d->contexts;
	uint64_t end = now_ms() + SUBMIT_WAIT_MS;
	struct v4l2_plane pl = { 0 };
	struct v4l2_buffer b = {
		.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP,
		.length = 1, .m.planes = &pl,
	};
	int slot;

	if (!len || len > c->out_len) {
		dbg("a picture of %zu bytes does not fit in %zu", len, c->out_len);
		return -1;
	}
	for (;;) {
		take_stream_buffers(d, c, ci);
		for (slot = 0; slot < c->nout && c->out_busy[slot]; slot++)
			;
		if (slot < c->nout)
			break;
		if (c->failed || now_ms() >= end) {
			dbg("no free stream buffer");
			return -1;
		}
		if (pump(d, c, 20, true) < 0)
			usleep(1000);
	}
	memcpy(c->out_map[slot], data, len);
	b.index = slot;
	pl.bytesused = len;
	b.timestamp.tv_sec = cookie / 1000000;
	b.timestamp.tv_usec = cookie % 1000000;
	if (xioctl(c->fd, VIDIOC_QBUF, &b) < 0) {
		dbg("queue stream buffer: %s", strerror(errno));
		return -1;
	}
	c->out_busy[slot] = true;
	return 0;
}

static void context_close(struct driver *d, struct context *c)
{
	int ci = c - d->contexts, type, i;
	uint64_t end = now_ms() + CLOSE_WAIT_MS;
	bool pending;

	/* Pictures already sent may be shown after the context is gone */
	do {
		pending = false;
		for (i = 0; i < N_SURFACE; i++) {
			struct surface *s = &d->surfaces[i];

			if (s->used && s->state == S_PENDING && s->ctx == ci && s->ctx_gen == c->gen)
				pending = true;
		}
	} while (pending && c->capturing && !c->failed && now_ms() < end && pump(d, c, 10, false) >= 0);

	for (i = 0; i < N_SURFACE; i++) {
		struct surface *s = &d->surfaces[i];

		if (!s->used || s->ctx != ci || s->ctx_gen != c->gen)
			continue;
		if (s->state == S_PENDING)
			s->state = S_FAILED;
		s->cap = -1;	/* the frame lives on in its dma-buf */
		s->ctx = -1;
	}
	if (c->fd >= 0) {
		type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		xioctl(c->fd, VIDIOC_STREAMOFF, &type);
		type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		xioctl(c->fd, VIDIOC_STREAMOFF, &type);
		for (i = 0; i < c->nout; i++)
			if (c->out_map[i])
				munmap(c->out_map[i], c->out_len);
		for (i = 0; i < c->ncap; i++)
			close(c->cap_fd[i]);
		close(c->fd);
	}
	free(c->au);
	memset(c, 0, sizeof(*c));
}

static VAStatus context_open(struct driver *d, struct context *c)
{
	struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE };
	struct v4l2_requestbuffers rb = {
		.count = N_OUT, .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP,
	};
	struct v4l2_event_subscription sub = { .type = V4L2_EVENT_SOURCE_CHANGE };
	int type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	uint32_t fourcc = is_h264(c->profile) ? V4L2_PIX_FMT_H264 :
			  is_hevc(c->profile) ? V4L2_PIX_FMT_HEVC : V4L2_PIX_FMT_VP9;
	unsigned int i;

	c->fd = open(d->node, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (c->fd < 0) {
		dbg("%s: %s", d->node, strerror(errno));
		return errno == EBUSY ? VA_STATUS_ERROR_HW_BUSY : VA_STATUS_ERROR_OPERATION_FAILED;
	}
	f.fmt.pix_mp.pixelformat = fourcc;
	f.fmt.pix_mp.width = c->width;
	f.fmt.pix_mp.height = c->height;
	f.fmt.pix_mp.num_planes = 1;
	/* A key frame has to fit: the decoder keeps this between one and eight megabytes */
	f.fmt.pix_mp.plane_fmt[0].sizeimage = (uint32_t)c->width * c->height;
	if (xioctl(c->fd, VIDIOC_S_FMT, &f) < 0 || f.fmt.pix_mp.pixelformat != fourcc ||
	    xioctl(c->fd, VIDIOC_REQBUFS, &rb) < 0 || rb.count < 2 ||
	    xioctl(c->fd, VIDIOC_SUBSCRIBE_EVENT, &sub) < 0)
		goto fail;
	c->out_len = f.fmt.pix_mp.plane_fmt[0].sizeimage;
	for (i = 0; i < rb.count && i < N_OUT; i++) {
		struct v4l2_plane pl = { 0 };
		struct v4l2_buffer b = {
			.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP,
			.index = i, .length = 1, .m.planes = &pl,
		};
		void *map;

		if (xioctl(c->fd, VIDIOC_QUERYBUF, &b) < 0 || pl.length < c->out_len)
			goto fail;
		map = mmap(NULL, c->out_len, PROT_READ | PROT_WRITE, MAP_SHARED, c->fd, pl.m.mem_offset);
		if (map == MAP_FAILED)
			goto fail;
		c->out_map[i] = map;
		c->nout = i + 1;
	}
	/* This is where the decoder takes its one session: busy if another has it */
	if (xioctl(c->fd, VIDIOC_STREAMON, &type) < 0) {
		VAStatus st = errno == EBUSY ? VA_STATUS_ERROR_HW_BUSY : VA_STATUS_ERROR_OPERATION_FAILED;

		dbg("start of the stream: %s", strerror(errno));
		context_close(d, c);
		return st;
	}
	return VA_STATUS_SUCCESS;
fail:
	dbg("set-up of the decoder: %s", strerror(errno));
	context_close(d, c);
	return VA_STATUS_ERROR_OPERATION_FAILED;
}

/* What a surface holds goes away, and its frame buffer goes back to the decoder */
static void surface_release(struct driver *d, struct surface *s)
{
	struct context *c = surface_context(d, s);

	if (s->fd >= 0)
		close(s->fd);
	s->fd = -1;
	if (s->cap >= 0 && c && c->capturing)
		queue_cap(c, s->cap);
	s->cap = -1;
	s->state = S_EMPTY;
}

static VAStatus surface_wait(struct driver *d, struct surface *s, uint64_t timeout_ms)
{
	uint64_t end = now_ms() + timeout_ms;

	while (s->state == S_PENDING) {
		struct context *c = surface_context(d, s);
		uint64_t now = now_ms();

		if (!c || c->failed) {
			s->state = S_FAILED;
			break;
		}
		if (now >= end)
			return VA_STATUS_ERROR_TIMEDOUT;
		if (pump(d, c, end - now > 50 ? 50 : (int)(end - now), false) < 0)
			usleep(1000);
	}
	return s->state == S_FAILED ? VA_STATUS_ERROR_DECODING_ERROR : VA_STATUS_SUCCESS;
}

/* The start of a VP9 frame: what the driver has to know about it */
struct vp9_head {
	bool show_existing, show, key;
	uint8_t refresh;
	int profile;
};

static int vp9_parse(const uint8_t *p, size_t len, struct vp9_head *h)
{
	unsigned int pos = 0;
#define BITS(n) ({ \
	unsigned int v_ = 0, n_ = (n); \
	while (n_--) { \
		if (pos / 8 >= len) \
			return -1; \
		v_ = v_ << 1 | ((p[pos / 8] >> (7 - pos % 8)) & 1); \
		pos++; \
	} \
	v_; })
	bool error_res, intra_only = false;

	memset(h, 0, sizeof(*h));
	if (BITS(2) != 2)
		return -1;
	h->profile = BITS(1);
	h->profile |= BITS(1) << 1;
	if (h->profile == 3)
		(void)BITS(1);
	h->show_existing = BITS(1);
	if (h->show_existing)
		return 0;
	h->key = !BITS(1);
	h->show = BITS(1);
	error_res = BITS(1);
	if (h->key) {
		h->refresh = 0xff;
		return 0;
	}
	if (!h->show)
		intra_only = BITS(1);
	if (!error_res)
		(void)BITS(2);
	if (intra_only) {
		if (BITS(24) != 0x498342)
			return -1;
		if (h->profile > 0)
			return -1;	/* more bits here: not a stream this driver takes */
	}
	h->refresh = BITS(8);
	return 0;
#undef BITS
}

/* H.264: the stream the decoder wants, from what the application gives */

struct bitw {
	uint8_t buf[2048];
	size_t len;
	uint32_t cur;
	int nbits;
	bool over;
};

static void bw_bits(struct bitw *w, uint32_t v, int n)
{
	while (n-- > 0) {
		w->cur = w->cur << 1 | ((v >> n) & 1);
		if (++w->nbits < 8)
			continue;
		if (w->len < sizeof(w->buf))
			w->buf[w->len++] = w->cur;
		else
			w->over = true;
		w->cur = 0;
		w->nbits = 0;
	}
}

static void bw_ue(struct bitw *w, uint32_t v)
{
	uint32_t c = v + 1;
	int n = 32 - __builtin_clz(c);

	bw_bits(w, 0, n - 1);
	bw_bits(w, c, n);
}

static void bw_se(struct bitw *w, int32_t v)
{
	bw_ue(w, v > 0 ? (uint32_t)(2 * v - 1) : (uint32_t)(-2 * v));
}

/* The NAL unit with its start code, the trailing bits and emulation prevention */
static int bw_nal(struct bitw *w, uint8_t header, uint8_t *out, size_t cap)
{
	size_t i, o = 0;
	int zeros = 0;

	bw_bits(w, 1, 1);
	while (w->nbits)
		bw_bits(w, 0, 1);
	if (w->over || cap < 5 + w->len * 3 / 2)
		return -1;
	out[o++] = 0;
	out[o++] = 0;
	out[o++] = 0;
	out[o++] = 1;
	out[o++] = header;
	for (i = 0; i < w->len; i++) {
		if (zeros >= 2 && w->buf[i] <= 3) {
			out[o++] = 3;
			zeros = 0;
		}
		out[o++] = w->buf[i];
		zeros = w->buf[i] ? 0 : zeros + 1;
	}
	return o;
}

/* Two-byte NAL header (HEVC VPS/SPS/PPS) with start code and emulation prevention */
static int bw_nal2(struct bitw *w, uint8_t h0, uint8_t h1, uint8_t *out, size_t cap)
{
	size_t i, o = 0;
	int zeros = 0;

	bw_bits(w, 1, 1);
	while (w->nbits)
		bw_bits(w, 0, 1);
	if (w->over || cap < 6 + w->len * 3 / 2)
		return -1;
	out[o++] = 0;
	out[o++] = 0;
	out[o++] = 0;
	out[o++] = 1;
	out[o++] = h0;
	out[o++] = h1;
	for (i = 0; i < w->len; i++) {
		if (zeros >= 2 && w->buf[i] <= 3) {
			out[o++] = 3;
			zeros = 0;
		}
		out[o++] = w->buf[i];
		zeros = w->buf[i] ? 0 : zeros + 1;
	}
	return o;
}

struct bitr {
	const uint8_t *p;
	size_t len, pos;
};

static uint32_t br_bits(struct bitr *r, int n)
{
	uint32_t v = 0;

	while (n-- > 0) {
		v <<= 1;
		if (r->pos / 8 < r->len)
			v |= (r->p[r->pos / 8] >> (7 - r->pos % 8)) & 1;
		r->pos++;
	}
	return v;
}

static uint32_t br_ue(struct bitr *r)
{
	int zeros = 0;

	while (!br_bits(r, 1) && zeros < 32)
		zeros++;
	return zeros ? (1u << zeros) - 1 + br_bits(r, zeros) : 0;
}

/* The level a picture of this size fits in, and the frames its picture buffer holds */
static void h264_level(int w, int h, int *level, unsigned int *max_dpb)
{
	static const struct { unsigned int area; int level; unsigned int dpb_mbs; } t[] = {
		{ 640 * 480, 30, 8100 }, { 1280 * 720, 31, 18000 }, { 1920 * 1088, 40, 32768 },
		{ 2560 * 1600, 42, 34816 }, { ~0u, 51, 184320 },
	};
	unsigned int area = (unsigned int)w * h, mbs = ((w + 15) / 16) * ((h + 15) / 16), i;

	for (i = 0; area > t[i].area; i++)
		;
	*level = t[i].level;
	*max_dpb = mbs ? t[i].dpb_mbs / mbs : 1;
	if (*max_dpb > 16)
		*max_dpb = 16;
	if (*max_dpb < 1)
		*max_dpb = 1;
}

/*
 * How many frames the decoder may hold back before it puts one out. The
 * stream's own value is not among the VA-API parameters. The decoder puts
 * frames out in display order and holds them until this many wait, while the
 * application waits for each surface it is about to show: too large a value
 * leaves both waiting. The number of reference frames is enough for any
 * reordering of the stream (vaapi-mtk-vcp measured this on the MT6895). A
 * decoder told 0 puts frames out in the order of decoding and may drop the
 * ones that come late in display order, as FFmpeg does.
 * MT6897_VA_H264_REORDER sets another value, for tests.
 */
static unsigned int h264_reorder(unsigned int nref, unsigned int max_dpb)
{
	const char *e = getenv("MT6897_VA_H264_REORDER");
	unsigned int v = nref;

	if (e && *e >= '0' && *e <= '9')
		v = strtoul(e, NULL, 0);
	return v < max_dpb ? v : max_dpb;
}

static int h264_sps(const struct context *c, uint8_t *out, size_t cap)
{
	const VAPictureParameterBufferH264 *p = &c->h264_pic;
	struct bitw w = { 0 };
	int profile_idc = c->profile == VAProfileH264ConstrainedBaseline ? 66 :
			  c->profile == VAProfileH264Main ? 77 : 100;
	unsigned int max_dpb, nref = p->num_ref_frames, buffering;
	int level;

	h264_level(c->width, c->height, &level, &max_dpb);
	buffering = nref < max_dpb ? nref : max_dpb;
	if (!buffering)
		buffering = 1;

	bw_bits(&w, profile_idc, 8);
	bw_bits(&w, profile_idc == 66 ? 0x40 : 0, 8);	/* constraint_set1 for constrained baseline */
	bw_bits(&w, level, 8);
	bw_ue(&w, 0);					/* seq_parameter_set_id */
	if (profile_idc >= 100) {
		bw_ue(&w, 1);				/* chroma_format_idc 4:2:0 */
		bw_ue(&w, 0);				/* bit depths */
		bw_ue(&w, 0);
		bw_bits(&w, 0, 1);			/* qpprime_y_zero_transform_bypass */
		bw_bits(&w, 0, 1);			/* seq_scaling_matrix_present */
	}
	bw_ue(&w, p->seq_fields.bits.log2_max_frame_num_minus4);
	bw_ue(&w, p->seq_fields.bits.pic_order_cnt_type);
	if (p->seq_fields.bits.pic_order_cnt_type == 0)
		bw_ue(&w, p->seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4);
	bw_ue(&w, nref);
	bw_bits(&w, p->seq_fields.bits.gaps_in_frame_num_value_allowed_flag, 1);
	bw_ue(&w, p->picture_width_in_mbs_minus1);
	bw_ue(&w, p->picture_height_in_mbs_minus1);
	bw_bits(&w, 1, 1);				/* frame_mbs_only: fields are refused */
	bw_bits(&w, p->seq_fields.bits.direct_8x8_inference_flag, 1);
	bw_bits(&w, 0, 1);				/* frame_cropping: the application crops */
	/* The VUI only for what the decoder sizes its picture buffer by */
	bw_bits(&w, 1, 1);				/* vui_parameters_present */
	bw_bits(&w, 0, 8);				/* aspect ratio .. pic_struct: none */
	bw_bits(&w, 1, 1);				/* bitstream_restriction */
	bw_bits(&w, 1, 1);				/* motion_vectors_over_pic_boundaries */
	bw_ue(&w, 0);					/* max_bytes_per_pic_denom */
	bw_ue(&w, 0);					/* max_bits_per_mb_denom */
	bw_ue(&w, 16);					/* log2_max_mv_length_horizontal */
	bw_ue(&w, 16);					/* log2_max_mv_length_vertical */
	bw_ue(&w, h264_reorder(nref, buffering));	/* max_num_reorder_frames */
	bw_ue(&w, buffering);				/* max_dec_frame_buffering */
	return bw_nal(&w, 0x67, out, cap);
}

static int h264_pps(const struct context *c, unsigned int id, uint8_t *out, size_t cap)
{
	const VAPictureParameterBufferH264 *p = &c->h264_pic;
	struct bitw w = { 0 };

	bw_ue(&w, id);
	bw_ue(&w, 0);					/* seq_parameter_set_id */
	bw_bits(&w, p->pic_fields.bits.entropy_coding_mode_flag, 1);
	bw_bits(&w, p->pic_fields.bits.pic_order_present_flag, 1);
	bw_ue(&w, 0);					/* num_slice_groups_minus1 */
	/* The slices of this picture use these unless they say otherwise */
	bw_ue(&w, c->h264_ref_l0);
	bw_ue(&w, c->h264_ref_l1);
	bw_bits(&w, p->pic_fields.bits.weighted_pred_flag, 1);
	bw_bits(&w, p->pic_fields.bits.weighted_bipred_idc, 2);
	bw_se(&w, p->pic_init_qp_minus26);
	bw_se(&w, p->pic_init_qs_minus26);
	bw_se(&w, p->chroma_qp_index_offset);
	bw_bits(&w, p->pic_fields.bits.deblocking_filter_control_present_flag, 1);
	bw_bits(&w, p->pic_fields.bits.constrained_intra_pred_flag, 1);
	bw_bits(&w, p->pic_fields.bits.redundant_pic_cnt_present_flag, 1);
	if (p->pic_fields.bits.transform_8x8_mode_flag || p->second_chroma_qp_index_offset !=
	    p->chroma_qp_index_offset) {
		bw_bits(&w, p->pic_fields.bits.transform_8x8_mode_flag, 1);
		bw_bits(&w, 0, 1);			/* pic_scaling_matrix_present */
		bw_se(&w, p->second_chroma_qp_index_offset);
	}
	return bw_nal(&w, 0x68, out, cap);
}

static bool flat(const uint8_t *m, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (m[i] != 16 && m[i])
			return false;
	return true;
}

/* A buffer of parameters of an H.264 picture */
static void h264_param(struct context *c, const struct buffer *b)
{
	size_t len = (size_t)b->size * b->count;
	unsigned int i;

	switch (b->type) {
	case VAPictureParameterBufferType:
		if (len < sizeof(c->h264_pic))
			break;
		memcpy(&c->h264_pic, b->data, sizeof(c->h264_pic));
		c->h264_pic_ok = true;
		break;
	case VASliceParameterBufferType:
		if (b->size < sizeof(VASliceParameterBufferH264))
			break;
		/* One slice per buffer of data: the bytes of a buffer are one NAL unit */
		if (b->count != 1) {
			dbg("%u slices in one buffer", b->count);
			c->h264_refused = true;
			break;
		}
		for (i = 0; i < b->count; i++) {
			const VASliceParameterBufferH264 *sp =
				(const void *)((const uint8_t *)b->data + (size_t)i * b->size);
			bool intra = sp->slice_type % 5 == 2 || sp->slice_type % 5 == 4;

			if (sp->slice_data_flag != VA_SLICE_DATA_FLAG_ALL || sp->slice_data_offset) {
				dbg("a slice in pieces");
				c->h264_refused = true;
			}
			/* The default numbers of references come from the first slice that has any */
			if (!c->h264_slice_ok || (!intra && !c->h264_ref_set)) {
				c->h264_ref_l0 = intra ? 0 : sp->num_ref_idx_l0_active_minus1;
				c->h264_ref_l1 = sp->slice_type % 5 == 1 ? sp->num_ref_idx_l1_active_minus1 : 0;
				c->h264_ref_set = !intra;
				c->h264_slice_ok = true;
			}
		}
		break;
	case VAIQMatrixBufferType: {
		const VAIQMatrixBufferH264 *m = b->data;

		if (len < sizeof(*m))
			break;
		if (!flat(&m->ScalingList4x4[0][0], sizeof(m->ScalingList4x4)) ||
		    !flat(&m->ScalingList8x8[0][0], sizeof(m->ScalingList8x8))) {
			dbg("scaling lists that are not flat");
			c->h264_refused = true;
		}
		break;
	}
	default:
		break;
	}
}

/*
 * The picture as the decoder wants it: parameter sets, then every slice with a
 * start code. Replaces c->au. @idr: the picture starts a sequence.
 */
static int h264_assemble(struct context *c, bool *idr)
{
	const VAPictureParameterBufferH264 *p = &c->h264_pic;
	unsigned int ids[N_PPS];
	int nids = 0, k, n;
	size_t cap, o = 0;
	uint8_t *out;

	*idr = false;
	if (c->h264_refused || !c->h264_pic_ok || !c->h264_slice_ok || !c->nslices)
		return -1;
	if ((p->CurrPic.flags & (VA_PICTURE_H264_TOP_FIELD | VA_PICTURE_H264_BOTTOM_FIELD)) ||
	    !p->seq_fields.bits.frame_mbs_only_flag || p->seq_fields.bits.pic_order_cnt_type == 1 ||
	    p->seq_fields.bits.chroma_format_idc != 1 || p->bit_depth_luma_minus8 ||
	    p->bit_depth_chroma_minus8) {
		dbg("an H.264 picture this driver does not take (fields, POC type 1, not 8 bit 4:2:0)");
		return -1;
	}
	cap = c->au_len + (size_t)c->nslices * 4 + 64 + (N_PPS + 1) * 400;
	out = malloc(cap);
	if (!out)
		return -1;
	o = h264_sps(c, out, cap);	/* the picture sets follow, once the slices named them */
	if ((int)o < 0)
		goto fail;
	{
		size_t ps_end = o;
		uint8_t *slices = out + ps_end + (N_PPS * 400);
		size_t so = 0;

		for (k = 0; k < c->nslices; k++) {
			size_t a = c->slice_off[k], e = k + 1 < c->nslices ? c->slice_off[k + 1] : c->au_len;
			const uint8_t *nal = c->au + a;
			size_t len = e - a, skip = 0;
			struct bitr r;
			unsigned int id, type;
			int q;

			if (len >= 3 && !nal[0] && !nal[1] && nal[2] == 1)
				skip = 3;
			else if (len >= 4 && !nal[0] && !nal[1] && !nal[2] && nal[3] == 1)
				skip = 4;
			if (len < skip + 2)
				goto fail;
			type = nal[skip] & 0x1f;
			if (type == 5)
				*idr = true;
			if (type == 1 || type == 5) {
				r = (struct bitr){ nal + skip + 1, len - skip - 1, 0 };
				br_ue(&r);		/* first_mb_in_slice */
				br_ue(&r);		/* slice_type */
				id = br_ue(&r);
				if (id > 255)
					goto fail;
				for (q = 0; q < nids && ids[q] != id; q++)
					;
				if (q == nids) {
					if (nids == N_PPS)
						goto fail;
					ids[nids++] = id;
				}
			}
			if (!skip) {
				slices[so++] = 0;
				slices[so++] = 0;
				slices[so++] = 1;
			}
			memcpy(slices + so, nal, len);
			so += len;
		}
		for (k = 0; k < nids; k++) {
			n = h264_pps(c, ids[k], out + o, 400);
			if (n < 0)
				goto fail;
			o += n;
		}
		memmove(out + o, slices, so);
		o += so;
	}
	free(c->au);
	c->au = out;
	c->au_len = o;
	c->au_cap = cap;
	return 0;
fail:
	dbg("an H.264 picture that could not be put together");
	free(out);
	return -1;
}


/* HEVC: synthesize VPS/SPS/PPS ahead of the raw slice NALs (8-bit 4:2:0 Main) */

static int hevc_level_idc(int w, int h)
{
	size_t area = (size_t)w * (size_t)h;

	if (area <= 640u * 480u)
		return 90;
	if (area <= 1280u * 720u)
		return 120;
	if (area <= 1920u * 1088u)
		return 123;
	if (area <= 3840u * 2160u)
		return 150;
	return 153;
}

static void hevc_write_ptl(struct bitw *w, int profile_idc, int level_idc)
{
	uint32_t compat = (profile_idc >= 1 && profile_idc <= 31) ? (1u << (31 - profile_idc)) : 0;

	bw_bits(w, 0, 2);				/* general_profile_space */
	bw_bits(w, 0, 1);				/* general_tier_flag */
	bw_bits(w, (uint32_t)profile_idc, 5);	/* general_profile_idc */
	bw_bits(w, compat, 32);			/* general_profile_compatibility_flag */
	bw_bits(w, 1, 1);				/* general_progressive_source_flag */
	bw_bits(w, 0, 1);				/* general_interlaced_source_flag */
	bw_bits(w, 1, 1);				/* general_non_packed_constraint_flag */
	bw_bits(w, 1, 1);				/* general_frame_only_constraint_flag */
	bw_bits(w, 0, 22);				/* general_reserved_zero_44bits (hi) */
	bw_bits(w, 0, 22);				/* general_reserved_zero_44bits (lo) */
	bw_bits(w, (uint32_t)level_idc, 8);		/* general_level_idc */
}

static int hevc_vps(const struct context *c, uint8_t *out, size_t cap)
{
	const VAPictureParameterBufferHEVC *p = &c->hevc_pic;
	struct bitw w = { 0 };
	uint32_t buf_m1 = p->sps_max_dec_pic_buffering_minus1 ? p->sps_max_dec_pic_buffering_minus1 : 4;
	uint32_t reorder = p->pic_fields.bits.NoPicReorderingFlag ? 0 : (buf_m1 > 4 ? 4 : buf_m1);

	bw_bits(&w, 0, 4);				/* vps_video_parameter_set_id */
	bw_bits(&w, 3, 2);				/* vps_base_layer_internal + available */
	bw_bits(&w, 0, 6);				/* vps_max_layers_minus1 */
	bw_bits(&w, 0, 3);				/* vps_max_sub_layers_minus1 */
	bw_bits(&w, 1, 1);				/* vps_temporal_id_nesting_flag */
	bw_bits(&w, 0xffff, 16);			/* vps_reserved_0xffff_16bits */
	hevc_write_ptl(&w, 1, hevc_level_idc(c->width, c->height));
	bw_bits(&w, 0, 1);				/* vps_sub_layer_ordering_info_present_flag */
	bw_ue(&w, buf_m1);				/* vps_max_dec_pic_buffering_minus1 */
	bw_ue(&w, reorder);				/* vps_max_num_reorder_pics */
	bw_ue(&w, 0);					/* vps_max_latency_increase_plus1 */
	bw_bits(&w, 0, 6);				/* vps_max_layer_id */
	bw_ue(&w, 0);					/* vps_num_layer_sets_minus1 */
	bw_bits(&w, 0, 1);				/* vps_timing_info_present_flag */
	bw_bits(&w, 0, 1);				/* vps_extension_flag */
	return bw_nal2(&w, (uint8_t)(32 << 1), 1, out, cap);
}

static int hevc_sps(const struct context *c, uint8_t *out, size_t cap)
{
	const VAPictureParameterBufferHEVC *p = &c->hevc_pic;
	struct bitw w = { 0 };
	uint32_t reorder = p->sps_max_dec_pic_buffering_minus1;
	uint32_t s, nsets = p->num_short_term_ref_pic_sets;

	if (p->pic_fields.bits.NoPicReorderingFlag)
		reorder = 0;
	else if (reorder > 4)
		reorder = 4;

	bw_bits(&w, 0, 4);				/* sps_video_parameter_set_id */
	bw_bits(&w, 0, 3);				/* sps_max_sub_layers_minus1 */
	bw_bits(&w, 1, 1);				/* sps_temporal_id_nesting_flag */
	hevc_write_ptl(&w, 1, hevc_level_idc(c->width, c->height));
	bw_ue(&w, 0);					/* sps_seq_parameter_set_id */
	bw_ue(&w, p->pic_fields.bits.chroma_format_idc);
	bw_ue(&w, p->pic_width_in_luma_samples);
	bw_ue(&w, p->pic_height_in_luma_samples);
	bw_bits(&w, 0, 1);				/* conformance_window_flag */
	bw_ue(&w, p->bit_depth_luma_minus8);
	bw_ue(&w, p->bit_depth_chroma_minus8);
	bw_ue(&w, p->log2_max_pic_order_cnt_lsb_minus4);
	bw_bits(&w, 0, 1);				/* sps_sub_layer_ordering_info_present_flag */
	bw_ue(&w, p->sps_max_dec_pic_buffering_minus1);
	bw_ue(&w, reorder);
	bw_ue(&w, 0);					/* sps_max_latency_increase_plus1 */
	bw_ue(&w, p->log2_min_luma_coding_block_size_minus3);
	bw_ue(&w, p->log2_diff_max_min_luma_coding_block_size);
	bw_ue(&w, p->log2_min_transform_block_size_minus2);
	bw_ue(&w, p->log2_diff_max_min_transform_block_size);
	bw_ue(&w, p->max_transform_hierarchy_depth_inter);
	bw_ue(&w, p->max_transform_hierarchy_depth_intra);
	bw_bits(&w, 0, 1);				/* scaling_list_enabled_flag */
	bw_bits(&w, p->pic_fields.bits.amp_enabled_flag, 1);
	bw_bits(&w, p->slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag, 1);
	bw_bits(&w, 0, 1);				/* pcm_enabled_flag */

	bw_ue(&w, nsets);
	{
		int32_t neg[16], pos[16];
		int nn = 0, np = 0, i, j;

		for (i = 0; i < 15; i++) {
			const VAPictureHEVC *r = &p->ReferenceFrames[i];
			int32_t d;

			if (r->flags & VA_PICTURE_HEVC_INVALID)
				continue;
			d = r->pic_order_cnt - p->CurrPic.pic_order_cnt;
			if ((r->flags & VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE) && d < 0)
				neg[nn++] = -d;
			else if ((r->flags & VA_PICTURE_HEVC_RPS_ST_CURR_AFTER) && d > 0)
				pos[np++] = d;
		}
		for (i = 1; i < nn; i++) {
			for (j = i; j > 0 && neg[j] < neg[j - 1]; j--) {
				int32_t t = neg[j];
				neg[j] = neg[j - 1];
				neg[j - 1] = t;
			}
		}
		for (i = 1; i < np; i++) {
			for (j = i; j > 0 && pos[j] < pos[j - 1]; j--) {
				int32_t t = pos[j];
				pos[j] = pos[j - 1];
				pos[j - 1] = t;
			}
		}
		for (s = 0; s < nsets; s++) {
			if (s != 0)
				bw_bits(&w, 0, 1);	/* inter_ref_pic_set_prediction_flag */
			bw_ue(&w, (uint32_t)nn);
			bw_ue(&w, (uint32_t)np);
			for (i = 0; i < nn; i++) {
				bw_ue(&w, (uint32_t)(neg[i] - 1));
				bw_bits(&w, 1, 1);	/* used_by_curr_pic_s0_flag */
			}
			for (i = 0; i < np; i++) {
				bw_ue(&w, (uint32_t)(pos[i] - 1));
				bw_bits(&w, 1, 1);	/* used_by_curr_pic_s1_flag */
			}
		}
	}

	bw_bits(&w, 0, 1);				/* long_term_ref_pics_present_flag */
	bw_bits(&w, p->slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag, 1);
	bw_bits(&w, p->pic_fields.bits.strong_intra_smoothing_enabled_flag, 1);
	bw_bits(&w, 0, 1);				/* vui_parameters_present_flag */
	bw_bits(&w, 0, 1);				/* sps_extension_present_flag */
	return bw_nal2(&w, (uint8_t)(33 << 1), 1, out, cap);
}

static int hevc_pps(const struct context *c, unsigned int id, uint8_t *out, size_t cap)
{
	const VAPictureParameterBufferHEVC *p = &c->hevc_pic;
	struct bitw w = { 0 };
	int ctrl = p->slice_parsing_fields.bits.deblocking_filter_override_enabled_flag ||
		   p->slice_parsing_fields.bits.pps_disable_deblocking_filter_flag;

	bw_ue(&w, id);
	bw_ue(&w, 0);					/* pps_seq_parameter_set_id */
	bw_bits(&w, p->slice_parsing_fields.bits.dependent_slice_segments_enabled_flag, 1);
	bw_bits(&w, p->slice_parsing_fields.bits.output_flag_present_flag, 1);
	bw_bits(&w, p->num_extra_slice_header_bits, 3);
	bw_bits(&w, p->pic_fields.bits.sign_data_hiding_enabled_flag, 1);
	bw_bits(&w, p->slice_parsing_fields.bits.cabac_init_present_flag, 1);
	bw_ue(&w, p->num_ref_idx_l0_default_active_minus1);
	bw_ue(&w, p->num_ref_idx_l1_default_active_minus1);
	bw_se(&w, p->init_qp_minus26);
	bw_bits(&w, p->pic_fields.bits.constrained_intra_pred_flag, 1);
	bw_bits(&w, p->pic_fields.bits.transform_skip_enabled_flag, 1);
	bw_bits(&w, p->pic_fields.bits.cu_qp_delta_enabled_flag, 1);
	if (p->pic_fields.bits.cu_qp_delta_enabled_flag)
		bw_ue(&w, p->diff_cu_qp_delta_depth);
	bw_se(&w, p->pps_cb_qp_offset);
	bw_se(&w, p->pps_cr_qp_offset);
	bw_bits(&w, p->slice_parsing_fields.bits.pps_slice_chroma_qp_offsets_present_flag, 1);
	bw_bits(&w, p->pic_fields.bits.weighted_pred_flag, 1);
	bw_bits(&w, p->pic_fields.bits.weighted_bipred_flag, 1);
	bw_bits(&w, p->pic_fields.bits.transquant_bypass_enabled_flag, 1);
	bw_bits(&w, p->pic_fields.bits.tiles_enabled_flag, 1);
	bw_bits(&w, p->pic_fields.bits.entropy_coding_sync_enabled_flag, 1);
	if (p->pic_fields.bits.tiles_enabled_flag) {
		bw_ue(&w, p->num_tile_columns_minus1);
		bw_ue(&w, p->num_tile_rows_minus1);
		bw_bits(&w, 1, 1);			/* uniform_spacing_flag */
		bw_bits(&w, p->pic_fields.bits.loop_filter_across_tiles_enabled_flag, 1);
	}
	bw_bits(&w, p->pic_fields.bits.pps_loop_filter_across_slices_enabled_flag, 1);
	bw_bits(&w, ctrl, 1);
	if (ctrl) {
		bw_bits(&w, p->slice_parsing_fields.bits.deblocking_filter_override_enabled_flag, 1);
		bw_bits(&w, p->slice_parsing_fields.bits.pps_disable_deblocking_filter_flag, 1);
		if (!p->slice_parsing_fields.bits.pps_disable_deblocking_filter_flag) {
			bw_se(&w, p->pps_beta_offset_div2);
			bw_se(&w, p->pps_tc_offset_div2);
		}
	}
	bw_bits(&w, 0, 1);				/* pps_scaling_list_data_present_flag */
	bw_bits(&w, p->slice_parsing_fields.bits.lists_modification_present_flag, 1);
	bw_ue(&w, p->log2_parallel_merge_level_minus2);
	bw_bits(&w, p->slice_parsing_fields.bits.slice_segment_header_extension_present_flag, 1);
	bw_bits(&w, 0, 1);				/* pps_extension_present_flag */
	return bw_nal2(&w, (uint8_t)(34 << 1), 1, out, cap);
}

static void hevc_param(struct context *c, const struct buffer *b)
{
	size_t len = (size_t)b->size * b->count;

	switch (b->type) {
	case VAPictureParameterBufferType:
		if (len < sizeof(c->hevc_pic))
			break;
		memcpy(&c->hevc_pic, b->data, sizeof(c->hevc_pic));
		c->hevc_pic_ok = true;
		break;
	case VASliceParameterBufferType: {
		unsigned int i;

		if (b->size < sizeof(VASliceParameterBufferHEVC))
			break;
		for (i = 0; i < b->count; i++) {
			const VASliceParameterBufferHEVC *sp =
				(const void *)((const uint8_t *)b->data + (size_t)i * b->size);

			if (sp->slice_data_flag != VA_SLICE_DATA_FLAG_ALL) {
				dbg("an hevc slice in pieces");
				c->hevc_refused = true;
				break;
			}
			if (c->n_hevc_sp < N_SLICE) {
				c->hevc_sp_off[c->n_hevc_sp] = sp->slice_data_offset;
				c->hevc_sp_sz[c->n_hevc_sp] = sp->slice_data_size;
				c->n_hevc_sp++;
			} else {
				dbg("more than %d hevc slices in a picture", N_SLICE);
				c->hevc_refused = true;
				break;
			}
		}
		if (b->count)
			c->hevc_slice_ok = true;
		break;
	}
	case VAIQMatrixBufferType: {
		const VAIQMatrixBufferHEVC *m = b->data;

		if (len < sizeof(*m))
			break;
		if (!flat(&m->ScalingList4x4[0][0], sizeof(m->ScalingList4x4)) ||
		    !flat(&m->ScalingList8x8[0][0], sizeof(m->ScalingList8x8)) ||
		    !flat(&m->ScalingList16x16[0][0], sizeof(m->ScalingList16x16)) ||
		    !flat(&m->ScalingList32x32[0][0], sizeof(m->ScalingList32x32))) {
			dbg("hevc scaling lists that are not flat");
			c->hevc_refused = true;
		}
		break;
	}
	default:
		break;
	}
}

static int hevc_assemble(struct context *c, bool *irap)
{
	const VAPictureParameterBufferHEVC *p = &c->hevc_pic;
	unsigned int ids[N_PPS];
	int nids = 0, k, n;
	size_t cap, o = 0;
	uint8_t *out;

	*irap = p->slice_parsing_fields.bits.RapPicFlag != 0;
	if (c->hevc_refused || !c->hevc_pic_ok || !c->hevc_slice_ok || !c->nslices)
		return -1;
	if (p->pic_fields.bits.chroma_format_idc != 1 || p->bit_depth_luma_minus8 ||
	    p->bit_depth_chroma_minus8 || p->pic_fields.bits.pcm_enabled_flag ||
	    p->pic_fields.bits.scaling_list_enabled_flag) {
		dbg("an HEVC picture this driver does not take (not 8-bit 4:2:0 or PCM/scaling)");
		return -1;
	}
	cap = c->au_len + (size_t)c->nslices * 4 + 128 + (N_PPS + 2) * 2048;
	out = malloc(cap);
	if (!out)
		return -1;
	n = hevc_vps(c, out + o, cap - o);
	if (n < 0)
		goto fail;
	o += n;
	n = hevc_sps(c, out + o, cap - o);
	if (n < 0)
		goto fail;
	o += n;
	{
		size_t ps_end = o;
		uint8_t *slices = out + ps_end + (N_PPS * 2048);
		size_t so = 0;

		for (k = 0; k < c->nslices; k++) {
			size_t a = c->slice_off[k], e = k + 1 < c->nslices ? c->slice_off[k + 1] : c->au_len;
			const uint8_t *nal = c->au + a;
			size_t len = e - a, skip = 0;
			struct bitr r;
			unsigned int id, type;
			int q;

			if (len >= 3 && !nal[0] && !nal[1] && nal[2] == 1)
				skip = 3;
			else if (len >= 4 && !nal[0] && !nal[1] && !nal[2] && nal[3] == 1)
				skip = 4;
			if (len < skip + 3)
				goto fail;
			type = (nal[skip] >> 1) & 0x3f;
			if (type >= 16 && type <= 23)
				*irap = true;
			if (type <= 31) {
				r = (struct bitr){ nal + skip + 2, len - skip - 2, 0 };
				br_bits(&r, 1);		/* first_slice_segment_in_pic_flag */
				if (type >= 16 && type <= 23)
					br_bits(&r, 1);	/* no_output_of_prior_pics_flag */
				id = br_ue(&r);
				if (id > 63)
					goto fail;
				for (q = 0; q < nids && ids[q] != id; q++)
					;
				if (q == nids) {
					if (nids == N_PPS)
						goto fail;
					ids[nids++] = id;
				}
			}
			if (!skip) {
				slices[so++] = 0;
				slices[so++] = 0;
				slices[so++] = 0;
				slices[so++] = 1;
			}
			memcpy(slices + so, nal, len);
			so += len;
		}
		if (!nids)
			goto fail;
		for (k = 0; k < nids; k++) {
			n = hevc_pps(c, ids[k], out + o, 2048);
			if (n < 0)
				goto fail;
			o += n;
		}
		memmove(out + o, slices, so);
		o += so;
	}
	free(c->au);
	c->au = out;
	c->au_len = o;
	c->au_cap = cap;
	return 0;
fail:
	dbg("an HEVC picture that could not be put together");
	free(out);
	return -1;
}

/* VA-API: what there is */

static VAStatus va_QueryConfigProfiles(VADriverContextP ctx, VAProfile *list, int *num)
{
	(void)ctx;
	list[0] = VAProfileVP9Profile0;
	list[1] = VAProfileH264ConstrainedBaseline;
	list[2] = VAProfileH264Main;
	list[3] = VAProfileH264High;
	list[4] = VAProfileHEVCMain;
	*num = 5;
	return VA_STATUS_SUCCESS;
}

static VAStatus va_QueryConfigEntrypoints(VADriverContextP ctx, VAProfile profile, VAEntrypoint *list, int *num)
{
	(void)ctx;
	if (!profile_ok(profile))
		return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
	list[0] = VAEntrypointVLD;
	*num = 1;
	return VA_STATUS_SUCCESS;
}

static unsigned int config_attrib(VAConfigAttribType type)
{
	switch (type) {
	case VAConfigAttribRTFormat:
		return VA_RT_FORMAT_YUV420;
	case VAConfigAttribMaxPictureWidth:
		return MAX_W;
	case VAConfigAttribMaxPictureHeight:
		return MAX_H;
	case VAConfigAttribDecSliceMode:
		return VA_DEC_SLICE_MODE_NORMAL;
	default:
		return VA_ATTRIB_NOT_SUPPORTED;
	}
}

static VAStatus va_GetConfigAttributes(VADriverContextP ctx, VAProfile profile, VAEntrypoint entrypoint,
				       VAConfigAttrib *attribs, int num)
{
	int i;

	(void)ctx;
	if (!profile_ok(profile))
		return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
	if (entrypoint != VAEntrypointVLD)
		return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
	for (i = 0; i < num; i++)
		attribs[i].value = config_attrib(attribs[i].type);
	return VA_STATUS_SUCCESS;
}

static VAStatus va_CreateConfig(VADriverContextP ctx, VAProfile profile, VAEntrypoint entrypoint,
				VAConfigAttrib *attribs, int num, VAConfigID *id)
{
	struct driver *d = drv(ctx);
	VAStatus st = VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
	int i;

	if (!profile_ok(profile))
		return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
	if (entrypoint != VAEntrypointVLD)
		return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
	for (i = 0; i < num; i++)
		if (attribs[i].type == VAConfigAttribRTFormat && !(attribs[i].value & VA_RT_FORMAT_YUV420))
			return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
	pthread_mutex_lock(&d->lock);
	for (i = 0; i < N_CONFIG; i++) {
		if (d->configs[i].used)
			continue;
		d->configs[i].used = true;
		d->configs[i].profile = profile;
		*id = ID_CONFIG + i;
		st = VA_STATUS_SUCCESS;
		break;
	}
	pthread_mutex_unlock(&d->lock);
	return st;
}

static VAStatus va_DestroyConfig(VADriverContextP ctx, VAConfigID id)
{
	struct driver *d = drv(ctx);
	struct config *c;

	pthread_mutex_lock(&d->lock);
	c = get_config(d, id);
	if (c)
		c->used = false;
	pthread_mutex_unlock(&d->lock);
	return c ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_CONFIG;
}

static VAStatus va_QueryConfigAttributes(VADriverContextP ctx, VAConfigID id, VAProfile *profile,
					 VAEntrypoint *entrypoint, VAConfigAttrib *attribs, int *num)
{
	static const VAConfigAttribType types[] = {
		VAConfigAttribRTFormat, VAConfigAttribMaxPictureWidth, VAConfigAttribMaxPictureHeight,
		VAConfigAttribDecSliceMode,
	};
	struct driver *d = drv(ctx);
	struct config *c;
	unsigned int i;

	pthread_mutex_lock(&d->lock);
	c = get_config(d, id);
	if (c)
		*profile = c->profile;
	pthread_mutex_unlock(&d->lock);
	if (!c)
		return VA_STATUS_ERROR_INVALID_CONFIG;
	*entrypoint = VAEntrypointVLD;
	for (i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
		attribs[i].type = types[i];
		attribs[i].value = config_attrib(types[i]);
	}
	*num = i;
	return VA_STATUS_SUCCESS;
}

static VAStatus va_QuerySurfaceAttributes(VADriverContextP ctx, VAConfigID config, VASurfaceAttrib *attribs,
					  unsigned int *num)
{
	static const struct {
		VASurfaceAttribType type;
		unsigned int flags;
		int value;
	} list[] = {
		{ VASurfaceAttribPixelFormat, VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
		  VA_FOURCC_NV12 },
		{ VASurfaceAttribMinWidth, VA_SURFACE_ATTRIB_GETTABLE, MIN_W },
		{ VASurfaceAttribMinHeight, VA_SURFACE_ATTRIB_GETTABLE, MIN_H },
		{ VASurfaceAttribMaxWidth, VA_SURFACE_ATTRIB_GETTABLE, MAX_W },
		{ VASurfaceAttribMaxHeight, VA_SURFACE_ATTRIB_GETTABLE, MAX_H },
		{ VASurfaceAttribMemoryType, VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
		  VA_SURFACE_ATTRIB_MEM_TYPE_VA },
	};
	const unsigned int n = sizeof(list) / sizeof(list[0]);
	unsigned int i;

	(void)ctx;
	(void)config;
	if (!attribs) {
		*num = n;
		return VA_STATUS_SUCCESS;
	}
	if (*num < n) {
		*num = n;
		return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
	}
	for (i = 0; i < n; i++) {
		attribs[i].type = list[i].type;
		attribs[i].flags = list[i].flags;
		attribs[i].value.type = VAGenericValueTypeInteger;
		attribs[i].value.value.i = list[i].value;
	}
	*num = n;
	return VA_STATUS_SUCCESS;
}

/* VA-API: surfaces */

static VAStatus va_CreateSurfaces2(VADriverContextP ctx, unsigned int format, unsigned int width,
				   unsigned int height, VASurfaceID *ids, unsigned int num,
				   VASurfaceAttrib *attribs, unsigned int num_attribs)
{
	struct driver *d = drv(ctx);
	unsigned int i, k, made = 0;

	if (format != VA_RT_FORMAT_YUV420)
		return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
	if (!width || !height || width > MAX_W || height > MAX_H)
		return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
	for (i = 0; i < num_attribs; i++) {
		if (!(attribs[i].flags & VA_SURFACE_ATTRIB_SETTABLE))
			continue;
		if (attribs[i].type == VASurfaceAttribPixelFormat &&
		    attribs[i].value.value.i != (int)VA_FOURCC_NV12)
			return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
		/* Frames are the decoder's own buffers: nothing is brought in from outside */
		if (attribs[i].type == VASurfaceAttribMemoryType &&
		    attribs[i].value.value.i != VA_SURFACE_ATTRIB_MEM_TYPE_VA)
			return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
		if (attribs[i].type == VASurfaceAttribExternalBufferDescriptor)
			return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
	}
	pthread_mutex_lock(&d->lock);
	for (k = 0; k < N_SURFACE && made < num; k++) {
		struct surface *s = &d->surfaces[k];

		if (s->used)
			continue;
		memset(s, 0, sizeof(*s));
		s->used = true;
		s->width = width;
		s->height = height;
		s->ctx = -1;
		s->cap = -1;
		s->fd = -1;
		ids[made++] = ID_SURFACE + k;
	}
	if (made < num) {
		for (i = 0; i < made; i++)
			d->surfaces[ids[i] - ID_SURFACE].used = false;
		pthread_mutex_unlock(&d->lock);
		return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
	}
	pthread_mutex_unlock(&d->lock);
	return VA_STATUS_SUCCESS;
}

static VAStatus va_CreateSurfaces(VADriverContextP ctx, int width, int height, int format, int num,
				  VASurfaceID *ids)
{
	return va_CreateSurfaces2(ctx, format, width, height, ids, num, NULL, 0);
}

static VAStatus va_DestroySurfaces(VADriverContextP ctx, VASurfaceID *ids, int num)
{
	struct driver *d = drv(ctx);
	VAStatus st = VA_STATUS_SUCCESS;
	int i;

	pthread_mutex_lock(&d->lock);
	for (i = 0; i < num; i++) {
		struct surface *s = get_surface(d, ids[i]);

		if (!s) {
			st = VA_STATUS_ERROR_INVALID_SURFACE;
			continue;
		}
		surface_release(d, s);
		s->used = false;
	}
	pthread_mutex_unlock(&d->lock);
	return st;
}

static VAStatus va_SyncSurface2(VADriverContextP ctx, VASurfaceID id, uint64_t timeout_ns)
{
	struct driver *d = drv(ctx);
	struct surface *s;
	VAStatus st = VA_STATUS_ERROR_INVALID_SURFACE;

	pthread_mutex_lock(&d->lock);
	s = get_surface(d, id);
	if (s)
		st = surface_wait(d, s, timeout_ns == VA_TIMEOUT_INFINITE ? EXPORT_WAIT_MS :
				  timeout_ns / 1000000);
	pthread_mutex_unlock(&d->lock);
	return st;
}

static VAStatus va_SyncSurface(VADriverContextP ctx, VASurfaceID id)
{
	return va_SyncSurface2(ctx, id, VA_TIMEOUT_INFINITE);
}

static VAStatus va_QuerySurfaceStatus(VADriverContextP ctx, VASurfaceID id, VASurfaceStatus *status)
{
	struct driver *d = drv(ctx);
	struct surface *s;

	pthread_mutex_lock(&d->lock);
	s = get_surface(d, id);
	if (s) {
		surface_wait(d, s, 0);
		*status = s->state == S_PENDING ? VASurfaceRendering : VASurfaceReady;
	}
	pthread_mutex_unlock(&d->lock);
	return s ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_SURFACE;
}

static VAStatus va_ExportSurfaceHandle(VADriverContextP ctx, VASurfaceID id, uint32_t mem_type, uint32_t flags,
				       void *descriptor)
{
	struct driver *d = drv(ctx);
	VADRMPRIMESurfaceDescriptor *p = descriptor;
	struct surface *s;
	VAStatus st;
	int fd;

	if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2)
		return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
	pthread_mutex_lock(&d->lock);
	s = get_surface(d, id);
	if (!s) {
		pthread_mutex_unlock(&d->lock);
		return VA_STATUS_ERROR_INVALID_SURFACE;
	}
	/* The application asks for the frame before it waits for it */
	st = surface_wait(d, s, EXPORT_WAIT_MS);
	if (st == VA_STATUS_SUCCESS && s->state != S_READY)
		st = VA_STATUS_ERROR_INVALID_SURFACE;	/* nothing was decoded into it */
	if (st != VA_STATUS_SUCCESS) {
		dbg("export of surface %#x: state %d, status %#x", id, s->state, st);
		pthread_mutex_unlock(&d->lock);
		return st;
	}
	fd = fcntl(s->fd, F_DUPFD_CLOEXEC, 0);
	if (fd < 0) {
		pthread_mutex_unlock(&d->lock);
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	}
	memset(p, 0, sizeof(*p));
	p->fourcc = VA_FOURCC_NV12;
	p->width = s->width;
	p->height = s->height;
	p->num_objects = 1;
	p->objects[0].fd = fd;
	p->objects[0].size = s->size;
	p->objects[0].drm_format_modifier = DRM_FORMAT_MOD_LINEAR;
	if (flags & VA_EXPORT_SURFACE_COMPOSED_LAYERS) {
		p->num_layers = 1;
		p->layers[0].drm_format = DRM_FORMAT_NV12;
		p->layers[0].num_planes = 2;
		p->layers[0].pitch[0] = s->stride;
		p->layers[0].offset[1] = s->stride * s->lines;
		p->layers[0].pitch[1] = s->stride;
	} else {
		p->num_layers = 2;
		p->layers[0].drm_format = DRM_FORMAT_R8;
		p->layers[0].num_planes = 1;
		p->layers[0].pitch[0] = s->stride;
		p->layers[1].drm_format = DRM_FORMAT_GR88;
		p->layers[1].num_planes = 1;
		p->layers[1].offset[0] = s->stride * s->lines;
		p->layers[1].pitch[0] = s->stride;
	}
	pthread_mutex_unlock(&d->lock);
	return VA_STATUS_SUCCESS;
}

/* VA-API: contexts and pictures */

static VAStatus va_CreateContext(VADriverContextP ctx, VAConfigID config, int width, int height, int flag,
				 VASurfaceID *targets, int num_targets, VAContextID *id)
{
	struct driver *d = drv(ctx);
	VAStatus st = VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
	struct config *cfg;
	int i;

	(void)flag;
	(void)targets;
	(void)num_targets;
	if (width < MIN_W || height < MIN_H || width > MAX_W || height > MAX_H)
		return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
	pthread_mutex_lock(&d->lock);
	cfg = get_config(d, config);
	if (!cfg) {
		pthread_mutex_unlock(&d->lock);
		return VA_STATUS_ERROR_INVALID_CONFIG;
	}
	for (i = 0; i < N_CONTEXT; i++) {
		struct context *c = &d->contexts[i];

		if (c->used)
			continue;
		memset(c, 0, sizeof(*c));
		c->width = width;
		c->height = height;
		c->target = -1;
		c->profile = cfg->profile;
		st = context_open(d, c);
		if (st != VA_STATUS_SUCCESS)
			break;
		c->used = true;
		c->gen = ++d->gen;
		*id = ID_CONTEXT + i;
		dbg("context %d: %s %dx%d", i, is_h264(c->profile) ? "H.264" : is_hevc(c->profile) ? "HEVC" : "VP9", width, height);
		break;
	}
	pthread_mutex_unlock(&d->lock);
	return st;
}

static VAStatus va_DestroyContext(VADriverContextP ctx, VAContextID id)
{
	struct driver *d = drv(ctx);
	struct context *c;

	pthread_mutex_lock(&d->lock);
	c = get_context(d, id);
	if (c)
		context_close(d, c);
	pthread_mutex_unlock(&d->lock);
	return c ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_CONTEXT;
}

static VAStatus va_CreateBuffer(VADriverContextP ctx, VAContextID context, VABufferType type, unsigned int size,
				unsigned int count, void *data, VABufferID *id)
{
	struct driver *d = drv(ctx);
	VAStatus st = VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
	void *mem;
	int i;

	(void)context;
	if (!size || !count || (uint64_t)size * count > (64u << 20))
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	mem = malloc((size_t)size * count);
	if (!mem)
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	if (data)
		memcpy(mem, data, (size_t)size * count);
	else
		memset(mem, 0, (size_t)size * count);
	pthread_mutex_lock(&d->lock);
	for (i = 0; i < N_BUFFER; i++) {
		struct buffer *b = &d->buffers[i];

		if (b->used)
			continue;
		b->used = true;
		b->type = type;
		b->size = size;
		b->count = count;
		b->data = mem;
		*id = ID_BUFFER + i;
		st = VA_STATUS_SUCCESS;
		break;
	}
	pthread_mutex_unlock(&d->lock);
	if (st != VA_STATUS_SUCCESS)
		free(mem);
	return st;
}

static VAStatus va_BufferSetNumElements(VADriverContextP ctx, VABufferID id, unsigned int count)
{
	struct driver *d = drv(ctx);
	VAStatus st = VA_STATUS_ERROR_INVALID_BUFFER;
	struct buffer *b;

	pthread_mutex_lock(&d->lock);
	b = get_buffer(d, id);
	if (b && count && count <= b->count) {
		b->count = count;
		st = VA_STATUS_SUCCESS;
	} else if (b) {
		st = VA_STATUS_ERROR_INVALID_PARAMETER;
	}
	pthread_mutex_unlock(&d->lock);
	return st;
}

static VAStatus va_MapBuffer(VADriverContextP ctx, VABufferID id, void **data)
{
	struct driver *d = drv(ctx);
	struct buffer *b;

	pthread_mutex_lock(&d->lock);
	b = get_buffer(d, id);
	if (b)
		*data = b->data;
	pthread_mutex_unlock(&d->lock);
	return b ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_BUFFER;
}

#if VA_CHECK_VERSION(1, 21, 0)
static VAStatus va_MapBuffer2(VADriverContextP ctx, VABufferID id, void **data, uint32_t flags)
{
	(void)flags;
	return va_MapBuffer(ctx, id, data);
}
#endif

static VAStatus va_UnmapBuffer(VADriverContextP ctx, VABufferID id)
{
	struct driver *d = drv(ctx);
	struct buffer *b;

	pthread_mutex_lock(&d->lock);
	b = get_buffer(d, id);
	pthread_mutex_unlock(&d->lock);
	return b ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_BUFFER;
}

static VAStatus va_DestroyBuffer(VADriverContextP ctx, VABufferID id)
{
	struct driver *d = drv(ctx);
	struct buffer *b;

	pthread_mutex_lock(&d->lock);
	b = get_buffer(d, id);
	if (b) {
		free(b->data);
		memset(b, 0, sizeof(*b));
	}
	pthread_mutex_unlock(&d->lock);
	return b ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_BUFFER;
}

static VAStatus va_BufferInfo(VADriverContextP ctx, VABufferID id, VABufferType *type, unsigned int *size,
			      unsigned int *count)
{
	struct driver *d = drv(ctx);
	struct buffer *b;

	pthread_mutex_lock(&d->lock);
	b = get_buffer(d, id);
	if (b) {
		*type = b->type;
		*size = b->size;
		*count = b->count;
	}
	pthread_mutex_unlock(&d->lock);
	return b ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_BUFFER;
}

static VAStatus va_BeginPicture(VADriverContextP ctx, VAContextID context, VASurfaceID target)
{
	struct driver *d = drv(ctx);
	struct context *c;
	struct surface *s;
	VAStatus st = VA_STATUS_SUCCESS;

	pthread_mutex_lock(&d->lock);
	c = get_context(d, context);
	s = get_surface(d, target);
	if (!c) {
		st = VA_STATUS_ERROR_INVALID_CONTEXT;
	} else if (!s) {
		st = VA_STATUS_ERROR_INVALID_SURFACE;
	} else {
		/* Whatever the surface held is no longer wanted */
		surface_release(d, s);
		s->ctx = c - d->contexts;
		s->ctx_gen = c->gen;
		c->target = s - d->surfaces;
		c->au_len = 0;
		c->nslices = 0;
		c->h264_pic_ok = c->h264_slice_ok = c->h264_ref_set = c->h264_refused = false;
		c->hevc_pic_ok = c->hevc_slice_ok = c->hevc_refused = false;
		c->n_hevc_sp = 0;
	}
	pthread_mutex_unlock(&d->lock);
	return st;
}

static VAStatus va_RenderPicture(VADriverContextP ctx, VAContextID context, VABufferID *ids, int num)
{
	struct driver *d = drv(ctx);
	VAStatus st = VA_STATUS_SUCCESS;
	struct context *c;
	int i;

	pthread_mutex_lock(&d->lock);
	c = get_context(d, context);
	if (!c || c->target < 0)
		st = VA_STATUS_ERROR_INVALID_CONTEXT;
	for (i = 0; st == VA_STATUS_SUCCESS && i < num; i++) {
		struct buffer *b = get_buffer(d, ids[i]);
		size_t len;

		if (!b) {
			st = VA_STATUS_ERROR_INVALID_BUFFER;
			break;
		}
		if (is_h264(c->profile) && b->type != VASliceDataBufferType) {
			h264_param(c, b);
			continue;
		}
		if (is_hevc(c->profile) && b->type != VASliceDataBufferType) {
			hevc_param(c, b);
			continue;
		}
		/* The decoder reads the stream itself: only the bytes of the picture matter */
		if (b->type != VASliceDataBufferType)
			continue;
		len = (size_t)b->size * b->count;
		if (c->au_len + len > c->au_cap) {
			size_t cap = (c->au_len + len) * 2;
			uint8_t *au = realloc(c->au, cap);

			if (!au) {
				st = VA_STATUS_ERROR_ALLOCATION_FAILED;
				break;
			}
			c->au = au;
			c->au_cap = cap;
		}
		if (is_hevc(c->profile) && c->n_hevc_sp > 0) {
			int k;

			for (k = 0; k < c->n_hevc_sp; k++) {
				if ((size_t)c->hevc_sp_off[k] + c->hevc_sp_sz[k] > len || c->nslices >= N_SLICE) {
					c->hevc_refused = true;
					break;
				}
				c->slice_off[c->nslices++] = c->au_len;
				memcpy(c->au + c->au_len, (const uint8_t *)b->data + c->hevc_sp_off[k], c->hevc_sp_sz[k]);
				c->au_len += c->hevc_sp_sz[k];
			}
			c->n_hevc_sp = 0;
			continue;
		}
		if (is_h264(c->profile) || is_hevc(c->profile)) {
			/* One slice NAL unit per buffer, as FFmpeg and GStreamer send them */
			if (c->nslices >= N_SLICE) {
				dbg("more than %d slices in a picture", N_SLICE);
				c->h264_refused = true;
			} else {
				c->slice_off[c->nslices++] = c->au_len;
			}
		}
		memcpy(c->au + c->au_len, b->data, len);
		c->au_len += len;
	}
	pthread_mutex_unlock(&d->lock);
	return st;
}

static VAStatus va_EndPicture(VADriverContextP ctx, VAContextID context)
{
	struct driver *d = drv(ctx);
	VAStatus st = VA_STATUS_ERROR_DECODING_ERROR;
	struct context *c;
	struct surface *s;
	struct vp9_head h;
	uint64_t cookie, end;
	int ci, k, pending;

	pthread_mutex_lock(&d->lock);
	c = get_context(d, context);
	if (!c || c->target < 0) {
		pthread_mutex_unlock(&d->lock);
		return VA_STATUS_ERROR_INVALID_CONTEXT;
	}
	ci = c - d->contexts;
	s = &d->surfaces[c->target];
	c->target = -1;
	if (c->failed)
		goto out;
	if (is_h264(c->profile)) {
		/* Every H.264 picture is shown; refresh only matters to VP9 */
		memset(&h, 0, sizeof(h));
		h.show = true;
		if (h264_assemble(c, &h.key) < 0)
			goto out;
	} else if (is_hevc(c->profile)) {
		memset(&h, 0, sizeof(h));
		h.show = true;
		if (hevc_assemble(c, &h.key) < 0)
			goto out;
	} else if (vp9_parse(c->au, c->au_len, &h) < 0 || h.show_existing || h.profile != 0) {
		dbg("a picture of %zu bytes that is not a VP9 profile 0 frame", c->au_len);
		goto out;
	}
	if (!c->capturing && !h.key) {
		/* The decoder finds its headers in a key frame; what comes before one is lost anyway */
		dbg("a picture before the first key frame is dropped");
		st = VA_STATUS_SUCCESS;
		goto out;
	}

	cookie = ++c->seq;
	if (h.show || h.refresh) {
		s->state = S_PENDING;
		s->cookie = cookie;
		/* Every picture that waits for its frame needs a buffer the decoder can fill */
		for (pending = 0, k = 0; k < N_SURFACE; k++) {
			struct surface *o = &d->surfaces[k];

			pending += o->used && o->state == S_PENDING && o->ctx == ci && o->ctx_gen == c->gen;
		}
		while (c->capturing && c->queued < pending && !add_cap(c))
			;
	}
	if (submit(d, c, c->au, c->au_len, cookie) < 0) {
		s->state = S_FAILED;
		goto out;
	}
	if (!h.show && h.refresh) {
		/* Decoded and not shown: have the decoder put it out all the same */
		uint8_t show = 0x88 | __builtin_ctz(h.refresh);

		if (submit(d, c, &show, 1, cookie) < 0) {
			s->state = S_FAILED;
			goto out;
		}
	}
	/* The first picture: wait until the decoder has read the headers and frames can flow */
	end = now_ms() + HEADER_WAIT_MS;
	while (!c->capturing && !c->failed) {
		bool busy = false;

		if (now_ms() >= end) {
			dbg("the decoder did not find the headers in time");
			c->failed = true;
			break;
		}
		if (pump(d, c, 50, true) < 0)
			usleep(1000);
		for (k = 0; k < c->nout; k++)
			busy |= c->out_busy[k];
		if (!c->capturing && !busy) {
			dbg("no headers in the first picture");
			s->state = S_FAILED;
			goto out;
		}
	}
	if (c->failed) {
		s->state = S_FAILED;
		goto out;
	}
	take_frames(d, c, ci);
	st = VA_STATUS_SUCCESS;
out:
	pthread_mutex_unlock(&d->lock);
	return st;
}

/* VA-API: reading a frame with the CPU (slow: the buffers are not cached memory) */

static VAStatus va_QueryImageFormats(VADriverContextP ctx, VAImageFormat *list, int *num)
{
	(void)ctx;
	memset(list, 0, sizeof(*list));
	list[0].fourcc = VA_FOURCC_NV12;
	list[0].byte_order = VA_LSB_FIRST;
	list[0].bits_per_pixel = 12;
	*num = 1;
	return VA_STATUS_SUCCESS;
}

static VAStatus va_CreateImage(VADriverContextP ctx, VAImageFormat *format, int width, int height, VAImage *out)
{
	struct driver *d = drv(ctx);
	VAStatus st;
	VAImage va;
	int i, w = (width + 1) & ~1, h = (height + 1) & ~1;

	if (format->fourcc != VA_FOURCC_NV12)
		return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
	if (width <= 0 || height <= 0 || width > MAX_W || height > MAX_H)
		return VA_STATUS_ERROR_INVALID_PARAMETER;
	memset(&va, 0, sizeof(va));
	va.format = *format;
	va.width = width;
	va.height = height;
	va.data_size = w * h * 3 / 2;
	va.num_planes = 2;
	va.pitches[0] = w;
	va.pitches[1] = w;
	va.offsets[1] = w * h;
	st = va_CreateBuffer(ctx, VA_INVALID_ID, VAImageBufferType, va.data_size, 1, NULL, &va.buf);
	if (st != VA_STATUS_SUCCESS)
		return st;
	st = VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
	pthread_mutex_lock(&d->lock);
	for (i = 0; i < N_IMAGE; i++) {
		if (d->images[i].used)
			continue;
		va.image_id = ID_IMAGE + i;
		d->images[i].used = true;
		d->images[i].va = va;
		*out = va;
		st = VA_STATUS_SUCCESS;
		break;
	}
	pthread_mutex_unlock(&d->lock);
	if (st != VA_STATUS_SUCCESS)
		va_DestroyBuffer(ctx, va.buf);
	return st;
}

static VAStatus va_DestroyImage(VADriverContextP ctx, VAImageID id)
{
	struct driver *d = drv(ctx);
	VABufferID buf = VA_INVALID_ID;
	struct image *im;

	pthread_mutex_lock(&d->lock);
	im = get_image(d, id);
	if (im) {
		buf = im->va.buf;
		im->used = false;
	}
	pthread_mutex_unlock(&d->lock);
	if (!im)
		return VA_STATUS_ERROR_INVALID_IMAGE;
	va_DestroyBuffer(ctx, buf);
	return VA_STATUS_SUCCESS;
}

static VAStatus va_GetImage(VADriverContextP ctx, VASurfaceID surface, int x, int y, unsigned int width,
			    unsigned int height, VAImageID image)
{
	struct driver *d = drv(ctx);
	struct surface *s;
	struct image *im;
	struct buffer *b;
	const uint8_t *src;
	uint8_t *dst;
	unsigned int row;
	VAStatus st;

	pthread_mutex_lock(&d->lock);
	s = get_surface(d, surface);
	im = get_image(d, image);
	b = im ? get_buffer(d, im->va.buf) : NULL;
	if (!s || !im || !b) {
		pthread_mutex_unlock(&d->lock);
		return s ? VA_STATUS_ERROR_INVALID_IMAGE : VA_STATUS_ERROR_INVALID_SURFACE;
	}
	st = surface_wait(d, s, EXPORT_WAIT_MS);
	if (st == VA_STATUS_SUCCESS && s->state != S_READY)
		st = VA_STATUS_ERROR_INVALID_SURFACE;
	if (st == VA_STATUS_SUCCESS &&
	    (x < 0 || y < 0 || (x & 1) || (y & 1) || x + width > (unsigned int)s->width ||
	     y + height > (unsigned int)s->height || width > im->va.width || height > im->va.height))
		st = VA_STATUS_ERROR_INVALID_PARAMETER;
	if (st != VA_STATUS_SUCCESS) {
		pthread_mutex_unlock(&d->lock);
		return st;
	}
	src = mmap(NULL, s->size, PROT_READ, MAP_SHARED, s->fd, 0);
	if (src == MAP_FAILED) {
		pthread_mutex_unlock(&d->lock);
		return VA_STATUS_ERROR_OPERATION_FAILED;
	}
	dst = b->data;
	for (row = 0; row < height; row++)
		memcpy(dst + im->va.offsets[0] + (size_t)row * im->va.pitches[0],
		       src + (size_t)(y + row) * s->stride + x, width);
	for (row = 0; row < (height + 1) / 2; row++)
		memcpy(dst + im->va.offsets[1] + (size_t)row * im->va.pitches[1],
		       src + (size_t)s->stride * s->lines + (size_t)(y / 2 + row) * s->stride + x,
		       (width + 1) & ~1u);
	munmap((void *)src, s->size);
	pthread_mutex_unlock(&d->lock);
	return VA_STATUS_SUCCESS;
}

/* VA-API: the rest */

static VAStatus va_unsupported(VADriverContextP ctx)
{
	(void)ctx;
	return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus va_QueryDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *list, int *num)
{
	(void)ctx;
	(void)list;
	*num = 0;
	return VA_STATUS_SUCCESS;
}

static VAStatus va_Terminate(VADriverContextP ctx)
{
	struct driver *d = drv(ctx);
	int i;

	pthread_mutex_lock(&d->lock);
	for (i = 0; i < N_CONTEXT; i++)
		if (d->contexts[i].used)
			context_close(d, &d->contexts[i]);
	for (i = 0; i < N_SURFACE; i++)
		if (d->surfaces[i].used && d->surfaces[i].fd >= 0)
			close(d->surfaces[i].fd);
	for (i = 0; i < N_BUFFER; i++)
		free(d->buffers[i].data);
	pthread_mutex_unlock(&d->lock);
	pthread_mutex_destroy(&d->lock);
	free(d);
	ctx->pDriverData = NULL;
	return VA_STATUS_SUCCESS;
}

static VAStatus driver_init(VADriverContextP ctx)
{
	struct VADriverVTable *vt = ctx->vtable;
	struct driver *d = calloc(1, sizeof(*d));

	if (!d)
		return VA_STATUS_ERROR_ALLOCATION_FAILED;
	if (find_node(d->node, sizeof(d->node)) < 0) {
		dbg("no " DECODER_NAME " among the video devices");
		free(d);
		return VA_STATUS_ERROR_UNKNOWN;
	}
	pthread_mutex_init(&d->lock, NULL);

	vt->vaTerminate = va_Terminate;
	vt->vaQueryConfigProfiles = va_QueryConfigProfiles;
	vt->vaQueryConfigEntrypoints = va_QueryConfigEntrypoints;
	vt->vaGetConfigAttributes = va_GetConfigAttributes;
	vt->vaCreateConfig = va_CreateConfig;
	vt->vaDestroyConfig = va_DestroyConfig;
	vt->vaQueryConfigAttributes = va_QueryConfigAttributes;
	vt->vaCreateSurfaces = va_CreateSurfaces;
	vt->vaDestroySurfaces = va_DestroySurfaces;
	vt->vaCreateContext = va_CreateContext;
	vt->vaDestroyContext = va_DestroyContext;
	vt->vaCreateBuffer = va_CreateBuffer;
	vt->vaBufferSetNumElements = va_BufferSetNumElements;
	vt->vaMapBuffer = va_MapBuffer;
	vt->vaUnmapBuffer = va_UnmapBuffer;
	vt->vaDestroyBuffer = va_DestroyBuffer;
	vt->vaBeginPicture = va_BeginPicture;
	vt->vaRenderPicture = va_RenderPicture;
	vt->vaEndPicture = va_EndPicture;
	vt->vaSyncSurface = va_SyncSurface;
	vt->vaQuerySurfaceStatus = va_QuerySurfaceStatus;
	vt->vaQuerySurfaceError = (void *)va_unsupported;
	vt->vaPutSurface = (void *)va_unsupported;
	vt->vaQueryImageFormats = va_QueryImageFormats;
	vt->vaCreateImage = va_CreateImage;
	vt->vaDeriveImage = (void *)va_unsupported;
	vt->vaDestroyImage = va_DestroyImage;
	vt->vaSetImagePalette = (void *)va_unsupported;
	vt->vaGetImage = va_GetImage;
	vt->vaPutImage = (void *)va_unsupported;
	vt->vaQuerySubpictureFormats = (void *)va_unsupported;
	vt->vaCreateSubpicture = (void *)va_unsupported;
	vt->vaDestroySubpicture = (void *)va_unsupported;
	vt->vaSetSubpictureImage = (void *)va_unsupported;
	vt->vaSetSubpictureChromakey = (void *)va_unsupported;
	vt->vaSetSubpictureGlobalAlpha = (void *)va_unsupported;
	vt->vaAssociateSubpicture = (void *)va_unsupported;
	vt->vaDeassociateSubpicture = (void *)va_unsupported;
	vt->vaQueryDisplayAttributes = va_QueryDisplayAttributes;
	vt->vaGetDisplayAttributes = (void *)va_unsupported;
	vt->vaSetDisplayAttributes = (void *)va_unsupported;
	vt->vaBufferInfo = va_BufferInfo;
	vt->vaLockSurface = (void *)va_unsupported;
	vt->vaUnlockSurface = (void *)va_unsupported;
	vt->vaGetSurfaceAttributes = (void *)va_unsupported;
	vt->vaCreateSurfaces2 = va_CreateSurfaces2;
	vt->vaQuerySurfaceAttributes = va_QuerySurfaceAttributes;
	vt->vaAcquireBufferHandle = (void *)va_unsupported;
	vt->vaReleaseBufferHandle = (void *)va_unsupported;
	vt->vaExportSurfaceHandle = va_ExportSurfaceHandle;
	vt->vaSyncSurface2 = va_SyncSurface2;
#if VA_CHECK_VERSION(1, 21, 0)
	vt->vaMapBuffer2 = va_MapBuffer2;
#endif

	ctx->version_major = VA_MAJOR_VERSION;
	ctx->version_minor = VA_MINOR_VERSION;
	ctx->max_profiles = 5;
	ctx->max_entrypoints = 1;
	ctx->max_attributes = 8;
	ctx->max_image_formats = 1;
	ctx->max_subpic_formats = 1;
	ctx->max_display_attributes = 1;
	ctx->str_vendor = "buntOS MT6897 video decoder (V4L2)";
	ctx->pDriverData = d;
	dbg("decoder at %s", d->node);
	return VA_STATUS_SUCCESS;
}

/* libva looks for the name of its own version first and for older ones after it */
__attribute__((visibility("default"))) VAStatus __vaDriverInit_1_0(VADriverContextP ctx);
VAStatus __vaDriverInit_1_0(VADriverContextP ctx)
{
	return driver_init(ctx);
}

#if defined(VA_DRIVER_INIT_FUNC) && VA_MINOR_VERSION > 0
__attribute__((visibility("default"))) VAStatus VA_DRIVER_INIT_FUNC(VADriverContextP ctx);
VAStatus VA_DRIVER_INIT_FUNC(VADriverContextP ctx)
{
	return driver_init(ctx);
}
#endif


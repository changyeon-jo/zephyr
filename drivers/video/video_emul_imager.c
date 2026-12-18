/*
 * Copyright (c) 2024 tinyVision.ai Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_video_emul_imager

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/video.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/video/video.h>

#ifdef CONFIG_VIDEO_EMUL_IMAGER_HOST_FRAMES
#include <nsi_errno.h>
#include <nsi_host_trampolines.h>

#include "soc.h"
#include "video_native_sim_fifo_bottom.h"
#endif

#include "video_common.h"
#include "video_emul_imager.h"

LOG_MODULE_REGISTER(video_emul_imager, CONFIG_VIDEO_LOG_LEVEL);

#define EMUL_IMAGER_REG_SENSOR_ID 0x0000
#define EMUL_IMAGER_SENSOR_ID     0x99
#define EMUL_IMAGER_REG_CTRL      0x0001
#define EMUL_IMAGER_REG_INIT1     0x0002
#define EMUL_IMAGER_REG_INIT2     0x0003
#define EMUL_IMAGER_REG_TIMING1   0x0004
#define EMUL_IMAGER_REG_TIMING2   0x0005
#define EMUL_IMAGER_REG_TIMING3   0x0006
#define EMUL_IMAGER_REG_CUSTOM    0x0007
#define EMUL_IMAGER_REG_FORMAT    0x000a
#define EMUL_IMAGER_PATTERN_OFF   0x00
#define EMUL_IMAGER_PATTERN_BARS1 0x01
#define EMUL_IMAGER_PATTERN_BARS2 0x02

/* Custom control that is just an I2C write for example and test purpose */
#define EMUL_IMAGER_CID_CUSTOM (VIDEO_CID_PRIVATE_BASE + 0x01)

/* Emulated register bank */
uint8_t emul_imager_fake_regs[20];

enum emul_imager_fmt_id {
	RGB565_320x240,
	YUYV_320x240,
};

struct emul_imager_reg {
	uint16_t addr;
	uint8_t value;
};

struct emul_imager_mode {
	uint8_t fps;
	/* List of registers lists to configure the various properties of the sensor.
	 * This permits to deduplicate the list of registers in case some lare sections
	 * are repeated across modes, such as the resolution for different FPS.
	 */
	const struct emul_imager_reg *regs[3];
	/* More fields can be added according to the needs of the sensor driver */
};

/* Exposure and gain at which the image is 50% gray, the sensor's nominal brightness */
#define EMUL_IMAGER_EXPOSURE_DEF 100
#define EMUL_IMAGER_GAIN_DEF     16

/* Largest frame of the emulated imager, for the frames read from the host */
#define EMUL_IMAGER_FRAME_SIZE_MAX (320 * 240 * sizeof(uint16_t))

struct emul_imager_config {
	struct i2c_dt_spec i2c;
	/* Frames after which a new exposure or gain takes effect, as with real sensors */
	uint8_t exposure_delay;
	uint8_t gain_delay;
	/* Host FIFO to read the scene from, and two frames to read it into, or NULL */
	const char *fifo_path;
	uint8_t (*host_frames)[EMUL_IMAGER_FRAME_SIZE_MAX];
};

#ifdef CONFIG_VIDEO_EMUL_IMAGER_HOST_FRAMES
/* The scene in front of the sensor, as frames read from the host */
struct emul_imager_host {
	int fd;
	/* The driver created the FIFO, so it removes it on exit */
	bool created;
	/* Frame being read, and the number of bytes of it read so far */
	uint8_t *incoming;
	size_t offset;
	/* Last complete frame, or NULL until the host sends one */
	const uint8_t *scene;
};
#endif

/* A control whose new value takes effect on a later frame */
struct emul_imager_delayed {
	/* Value in use for the current frame */
	int32_t applied;
	/* Value waiting for frame `at`, if `pending` */
	int32_t value;
	uint32_t at;
	bool pending;
};

/* Number of groups of controls that can wait for their frame */
#define EMUL_IMAGER_REQUESTS 4

/* A group of controls queued to take effect together on frame `at` */
struct emul_imager_request {
	uint32_t at;
	uint32_t tag;
	int32_t exposure;
	int32_t gain;
	bool has_exposure;
	bool has_gain;
};

struct emul_imager_ctrls {
	struct video_ctrl custom;
	struct video_ctrl exposure;
	struct video_ctrl gain;
};

struct emul_imager_data {
	/* First field is a line buffer for I/O emulation purpose */
	uint8_t framebuffer[320 * sizeof(uint16_t)];
	/* Other fields are shared with real hardware drivers */
	const struct emul_imager_mode *mode;
	enum emul_imager_fmt_id fmt_id;
	struct video_format fmt;
	struct emul_imager_ctrls ctrls;
	/* Protects the fields below, used by the receiver at each frame */
	struct k_spinlock lock;
	struct emul_imager_delayed exposure;
	struct emul_imager_delayed gain;
	/* Component values after the exposure and gain in use, for 5, 6 and 8-bit components */
	uint8_t lut5[32];
	uint8_t lut6[64];
	uint8_t lut8[256];
	/* Groups of controls waiting for their frame, in the order of their frames */
	struct emul_imager_request requests[EMUL_IMAGER_REQUESTS];
	uint8_t request_first;
	uint8_t request_count;
	/* Number of frames started since the stream started */
	uint32_t frame;
	bool streaming;
#ifdef CONFIG_VIDEO_EMUL_IMAGER_HOST_FRAMES
	struct emul_imager_host host;
#endif
};

/* All the I2C registers sent on various scenario */
static const struct emul_imager_reg emul_imager_init_regs[] = {
	{EMUL_IMAGER_REG_CTRL, 0x00},
	{EMUL_IMAGER_REG_INIT1, 0x10},
	{EMUL_IMAGER_REG_INIT2, 0x00},
	/* Undocumented registers from the vendor */
	{0x1200, 0x01},
	{0x1204, 0x01},
	{0x1205, 0x20},
	{0x1209, 0x7f},
	{0},
};
static const struct emul_imager_reg emul_imager_rgb565[] = {
	{EMUL_IMAGER_REG_FORMAT, 0x01},
	{0},
};
static const struct emul_imager_reg emul_imager_yuyv[] = {
	{EMUL_IMAGER_REG_FORMAT, 0x02},
	{0},
};
static const struct emul_imager_reg emul_imager_320x240[] = {
	{EMUL_IMAGER_REG_TIMING1, 0x32},
	{EMUL_IMAGER_REG_TIMING2, 0x24},
	{0},
};
static const struct emul_imager_reg emul_imager_15fps[] = {
	{EMUL_IMAGER_REG_TIMING3, 15},
	{0},
};
static const struct emul_imager_reg emul_imager_30fps[] = {
	{EMUL_IMAGER_REG_TIMING3, 30},
	{0},
};
static const struct emul_imager_reg emul_imager_60fps[] = {
	{EMUL_IMAGER_REG_TIMING3, 60},
	{0},
};

/* Description of "modes", that pick lists of registesr that will be all sentto the imager */
struct emul_imager_mode emul_imager_rgb565_320x240_modes[] = {
	{.fps = 15, .regs = {emul_imager_320x240, emul_imager_rgb565, emul_imager_15fps}},
	{.fps = 30, .regs = {emul_imager_320x240, emul_imager_rgb565, emul_imager_30fps}},
	{.fps = 60, .regs = {emul_imager_320x240, emul_imager_rgb565, emul_imager_60fps}},
	{0},
};
struct emul_imager_mode emul_imager_yuyv_320x240_modes[] = {
	{.fps = 15, .regs = {emul_imager_320x240, emul_imager_yuyv, emul_imager_15fps}},
	{.fps = 30, .regs = {emul_imager_320x240, emul_imager_yuyv, emul_imager_30fps}},
	{0},
};

/* Summary of all the modes of all the frame formats, with indexes matching those of fmts[]. */
static const struct emul_imager_mode *emul_imager_modes[] = {
	[RGB565_320x240] = emul_imager_rgb565_320x240_modes,
	[YUYV_320x240] = emul_imager_yuyv_320x240_modes,
};

/* Video device capabilities where the supported resolutions and pixel formats are listed.
 * The format ID is used as index to fetch the matching mode from the list above.
 */
#define EMUL_IMAGER_VIDEO_FORMAT_CAP(format, width, height)                                        \
	{                                                                                          \
		/* For a real imager, the width and height would be macro parameters */            \
		.pixelformat = (format),                                                           \
		.width_min = (width),                                                              \
		.width_max = (width),                                                              \
		.width_step = 0,                                                                   \
		.height_min = (height),                                                            \
		.height_max = (height),                                                            \
		.height_step = 0,                                                                  \
	}
static const struct video_format_cap fmts[] = {
	[RGB565_320x240] = EMUL_IMAGER_VIDEO_FORMAT_CAP(VIDEO_PIX_FMT_RGB565, 320, 240),
	[YUYV_320x240] = EMUL_IMAGER_VIDEO_FORMAT_CAP(VIDEO_PIX_FMT_YUYV, 320, 240),
	{0},
};

/* Emulated I2C register interface, to replace with actual I2C calls for real hardware */
static int emul_imager_read_reg(const struct device *const dev, uint8_t reg_addr, uint8_t *value)
{
	LOG_DBG("Placeholder for I2C read from 0x%02x", reg_addr);
	switch (reg_addr) {
	case EMUL_IMAGER_REG_SENSOR_ID:
		*value = EMUL_IMAGER_SENSOR_ID;
		break;
	default:
		*value = emul_imager_fake_regs[reg_addr];
	}
	return 0;
}

/* Some sensors will need reg8 or reg16 variants. */
static int emul_imager_write_reg(const struct device *const dev, uint8_t reg_addr, uint8_t value)
{
	LOG_DBG("Placeholder for I2C write 0x%08x to 0x%02x", value, reg_addr);
	emul_imager_fake_regs[reg_addr] = value;
	return 0;
}

static int emul_imager_write_multi(const struct device *const dev,
				   const struct emul_imager_reg *regs)
{
	int ret;

	for (int i = 0; regs[i].addr != 0; i++) {
		ret = emul_imager_write_reg(dev, regs[i].addr, regs[i].value);
		if (ret < 0) {
			return ret;
		}
	}
	return 0;
}

/*
 * The imager outputs gamma-encoded images, as cameras do, while exposure and gain act on the
 * light. Decoding table of the sRGB transfer function, from an 8-bit value to linear light on
 * 16 bits.
 */
static const uint16_t emul_imager_srgb_to_linear[256] = {
	0,     20,    40,    60,    80,    99,    119,   139,   159,   179,   199,   219,   241,
	264,   288,   313,   340,   367,   396,   427,   458,   491,   526,   562,   599,   637,
	677,   718,   761,   805,   851,   898,   947,   997,   1048,  1101,  1156,  1212,  1270,
	1330,  1391,  1453,  1517,  1583,  1651,  1720,  1790,  1863,  1937,  2013,  2090,  2170,
	2250,  2333,  2418,  2504,  2592,  2681,  2773,  2866,  2961,  3058,  3157,  3258,  3360,
	3464,  3570,  3678,  3788,  3900,  4014,  4129,  4247,  4366,  4488,  4611,  4736,  4864,
	4993,  5124,  5257,  5392,  5530,  5669,  5810,  5953,  6099,  6246,  6395,  6547,  6700,
	6856,  7014,  7174,  7335,  7500,  7666,  7834,  8004,  8177,  8352,  8528,  8708,  8889,
	9072,  9258,  9445,  9635,  9828,  10022, 10219, 10417, 10619, 10822, 11028, 11235, 11446,
	11658, 11873, 12090, 12309, 12530, 12754, 12980, 13209, 13440, 13673, 13909, 14146, 14387,
	14629, 14874, 15122, 15371, 15623, 15878, 16135, 16394, 16656, 16920, 17187, 17456, 17727,
	18001, 18277, 18556, 18837, 19121, 19407, 19696, 19987, 20281, 20577, 20876, 21177, 21481,
	21787, 22096, 22407, 22721, 23038, 23357, 23678, 24002, 24329, 24658, 24990, 25325, 25662,
	26001, 26344, 26688, 27036, 27386, 27739, 28094, 28452, 28813, 29176, 29542, 29911, 30282,
	30656, 31033, 31412, 31794, 32179, 32567, 32957, 33350, 33745, 34143, 34544, 34948, 35355,
	35764, 36176, 36591, 37008, 37429, 37852, 38278, 38706, 39138, 39572, 40009, 40449, 40891,
	41337, 41785, 42236, 42690, 43147, 43606, 44069, 44534, 45002, 45473, 45947, 46423, 46903,
	47385, 47871, 48359, 48850, 49344, 49841, 50341, 50844, 51349, 51858, 52369, 52884, 53401,
	53921, 54445, 54971, 55500, 56032, 56567, 57105, 57646, 58190, 58737, 59287, 59840, 60396,
	60955, 61517, 62082, 62650, 63221, 63795, 64372, 64952, 65535,
};

/* Encode linear light to the nearest 8-bit value */
static uint8_t emul_imager_linear_to_srgb(uint32_t linear)
{
	size_t lo = 0;
	size_t hi = ARRAY_SIZE(emul_imager_srgb_to_linear) - 1;

	while (lo < hi) {
		size_t mid = (lo + hi + 1) / 2;

		if (emul_imager_srgb_to_linear[mid] <= linear) {
			lo = mid;
		} else {
			hi = mid - 1;
		}
	}

	if ((lo < ARRAY_SIZE(emul_imager_srgb_to_linear) - 1) &&
	    ((emul_imager_srgb_to_linear[lo + 1] - linear) <
	     (linear - emul_imager_srgb_to_linear[lo]))) {
		lo++;
	}

	return (uint8_t)lo;
}

/*
 * Update the transfer of each component value for the exposure and gain in use: decode it to
 * linear light, scale it, saturate it, and encode it again.
 */
static void emul_imager_update_luts(struct emul_imager_data *data)
{
	uint32_t num = (uint32_t)data->exposure.applied * (uint32_t)data->gain.applied;
	uint32_t den = EMUL_IMAGER_EXPOSURE_DEF * EMUL_IMAGER_GAIN_DEF;

	for (uint32_t v = 0; v < ARRAY_SIZE(data->lut8); v++) {
		uint64_t linear = (uint64_t)emul_imager_srgb_to_linear[v] * num / den;

		data->lut8[v] = emul_imager_linear_to_srgb((uint32_t)MIN(linear, UINT16_MAX));
	}

	/* 5 and 6-bit components of RGB565, through their 8-bit expansion */
	for (uint32_t v = 0; v < ARRAY_SIZE(data->lut5); v++) {
		uint32_t out = data->lut8[(v << 3) | (v >> 2)];

		data->lut5[v] = (uint8_t)((out * 0x1f + 0x7f) / 0xff);
	}

	for (uint32_t v = 0; v < ARRAY_SIZE(data->lut6); v++) {
		uint32_t out = data->lut8[(v << 2) | (v >> 4)];

		data->lut6[v] = (uint8_t)((out * 0x3f + 0x7f) / 0xff);
	}
}

/*
 * For the purpose of simulation, fill the image line buffer with gray, 50% at the nominal
 * exposure and gain. This data will be collected by the video_emul_rx driver.
 */
static void emul_imager_fill_line(struct emul_imager_data *data)
{
	const struct video_format *fmt = &data->fmt;

	emul_imager_update_luts(data);

	if (fmt->pixelformat == VIDEO_PIX_FMT_RGB565) {
		uint16_t px = (uint16_t)((data->lut5[0x0f] << 11) | (data->lut6[0x1f] << 5) |
					 data->lut5[0x0f]);

		for (uint32_t i = 0; i < fmt->width; i++) {
			((uint16_t *)data->framebuffer)[i] = sys_cpu_to_le16(px);
		}
	} else {
		/* Y'CbCr: only the luma follows the exposure and gain */
		memset(data->framebuffer, 0x7f, fmt->pitch);
		for (uint32_t i = 0; i < fmt->pitch; i += 2) {
			data->framebuffer[i] = data->lut8[0x7f];
		}
	}
}

/* Apply a new value now, or schedule it for the frame `delay` frames after the current one */
static void emul_imager_delay_ctrl(struct emul_imager_data *data, struct emul_imager_delayed *ctrl,
				   int32_t value, uint8_t delay)
{
	if (!data->streaming || delay == 0) {
		ctrl->applied = value;
		ctrl->pending = false;
		emul_imager_fill_line(data);
		return;
	}

	/* The current frame is the last one started, so the next one has index data->frame */
	ctrl->value = value;
	ctrl->at = data->frame + delay - 1U;
	ctrl->pending = true;
}

/* Take a scheduled value if it is due on frame `frame`, and tell whether it changed */
static bool emul_imager_take_ctrl(struct emul_imager_delayed *ctrl, uint32_t frame)
{
	if (!ctrl->pending || frame < ctrl->at) {
		return false;
	}

	ctrl->applied = ctrl->value;
	ctrl->pending = false;

	return true;
}

static size_t emul_imager_frame_size(const struct video_format *fmt)
{
	return fmt->width * fmt->height * video_bits_per_pixel(fmt->pixelformat) / BITS_PER_BYTE;
}

#ifdef CONFIG_VIDEO_EMUL_IMAGER_HOST_FRAMES
/*
 * Read what the host sent of its next frame, without blocking, and make it the scene once it
 * is complete. At most one frame is taken per frame of the sensor, so a host writing faster
 * than the frame rate is slowed down by the pipe, while a slower one has its last frame
 * repeated.
 */
static void emul_imager_host_poll(const struct device *dev)
{
	const struct emul_imager_config *cfg = dev->config;
	struct emul_imager_data *data = dev->data;
	struct emul_imager_host *host = &data->host;
	k_spinlock_key_t key;
	int ret;

	if (host->fd < 0) {
		return;
	}

	ret = video_nsi_fifo_read_bottom(host->fd, host->incoming,
					 emul_imager_frame_size(&data->fmt), &host->offset);
	if (ret == -NSI_ERRNO_MID_EPIPE) {
		/* The writer left: drop its partial frame so that the next one starts aligned */
		host->offset = 0;
		return;
	}
	if (ret < 0) {
		return;
	}

	key = k_spin_lock(&data->lock);
	host->scene = host->incoming;
	host->incoming = cfg->host_frames[host->incoming == cfg->host_frames[0] ? 1 : 0];
	host->offset = 0;
	k_spin_unlock(&data->lock, key);
}

/* The light of the scene reaches the sensor through the exposure and gain in use */
static void emul_imager_expose_line(struct emul_imager_data *data, const uint8_t *src, uint8_t *dst,
				    size_t size)
{
	if (data->fmt.pixelformat == VIDEO_PIX_FMT_RGB565) {
		for (size_t i = 0; i + sizeof(uint16_t) <= size; i += sizeof(uint16_t)) {
			uint16_t px = sys_get_le16(&src[i]);

			px = (uint16_t)((data->lut5[px >> 11] << 11) |
					(data->lut6[(px >> 5) & 0x3f] << 5) |
					data->lut5[px & 0x1f]);
			sys_put_le16(px, &dst[i]);
		}
	} else {
		/* Y'CbCr: only the luma follows the exposure and gain */
		for (size_t i = 0; i < size; i++) {
			dst[i] = (i % 2 == 0) ? data->lut8[src[i]] : src[i];
		}
	}
}
#endif

void emul_imager_read_line(const struct device *dev, uint32_t line, uint8_t *dst, size_t size)
{
	struct emul_imager_data *data = dev->data;
	size_t pitch = emul_imager_frame_size(&data->fmt) / data->fmt.height;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	size = MIN(size, pitch);

#ifdef CONFIG_VIDEO_EMUL_IMAGER_HOST_FRAMES
	if (data->host.scene != NULL && line < data->fmt.height) {
		emul_imager_expose_line(data, &data->host.scene[line * pitch], dst, size);
		k_spin_unlock(&data->lock, key);
		return;
	}
#else
	ARG_UNUSED(line);
#endif

	memcpy(dst, data->framebuffer, size);
	k_spin_unlock(&data->lock, key);
}

/* Take the group of controls due on frame `frame`, if any, and return its tag */
static uint32_t emul_imager_take_request(struct emul_imager_data *data, uint32_t frame)
{
	struct emul_imager_request *req = &data->requests[data->request_first];

	if (data->request_count == 0 || frame < req->at) {
		return 0;
	}

	if (req->has_exposure) {
		data->exposure.applied = req->exposure;
		data->exposure.pending = false;
	}

	if (req->has_gain) {
		data->gain.applied = req->gain;
		data->gain.pending = false;
	}

	data->request_first = (data->request_first + 1) % EMUL_IMAGER_REQUESTS;
	data->request_count--;

	return req->tag;
}

uint32_t emul_imager_frame_start(const struct device *dev)
{
	struct emul_imager_data *data = dev->data;
	k_spinlock_key_t key;
	uint32_t frame;
	uint32_t tag;

#ifdef CONFIG_VIDEO_EMUL_IMAGER_HOST_FRAMES
	emul_imager_host_poll(dev);
#endif

	key = k_spin_lock(&data->lock);
	frame = data->frame++;
	bool exposure = emul_imager_take_ctrl(&data->exposure, frame);
	bool gain = emul_imager_take_ctrl(&data->gain, frame);

	tag = emul_imager_take_request(data, frame);
	if (exposure || gain || tag != 0) {
		emul_imager_fill_line(data);
	}

	k_spin_unlock(&data->lock, key);

	return tag;
}

/*
 * Each control of the group takes effect `delay` frames after it is written, so a real driver
 * would write each one `delay` frames before the frame of the group. As the emulated imager
 * only needs the result, it applies all of them when that frame starts.
 */
static int emul_imager_queue_ctrls(const struct device *dev, const struct video_control *ctrls,
				   size_t count, uint32_t tag)
{
	const struct emul_imager_config *cfg = dev->config;
	struct emul_imager_data *data = dev->data;
	struct emul_imager_request req = {.tag = tag};
	uint8_t delay = 1;
	k_spinlock_key_t key;
	int ret = 0;

	for (size_t i = 0; i < count; i++) {
		switch (ctrls[i].id) {
		case VIDEO_CID_EXPOSURE:
			req.exposure = ctrls[i].val;
			req.has_exposure = true;
			delay = MAX(delay, cfg->exposure_delay);
			break;
		case VIDEO_CID_ANALOGUE_GAIN:
			req.gain = ctrls[i].val;
			req.has_gain = true;
			delay = MAX(delay, cfg->gain_delay);
			break;
		default:
			return -ENOTSUP;
		}
	}

	key = k_spin_lock(&data->lock);

	if (data->request_count == EMUL_IMAGER_REQUESTS) {
		ret = -ENOBUFS;
		goto unlock;
	}

	/* Stopped, the group can take effect on the first frame of the stream */
	req.at = data->streaming ? data->frame + delay - 1U : 0;
	if (data->request_count > 0) {
		uint8_t last =
			(data->request_first + data->request_count - 1) % EMUL_IMAGER_REQUESTS;

		req.at = MAX(req.at, data->requests[last].at + 1U);
	}

	data->requests[(data->request_first + data->request_count) % EMUL_IMAGER_REQUESTS] = req;
	data->request_count++;

unlock:
	k_spin_unlock(&data->lock, key);

	return ret;
}

static int emul_imager_set_ctrl(const struct device *dev, uint32_t id)
{
	const struct emul_imager_config *cfg = dev->config;
	struct emul_imager_data *data = dev->data;
	k_spinlock_key_t key;

	switch (id) {
	case VIDEO_CID_EXPOSURE:
		key = k_spin_lock(&data->lock);
		emul_imager_delay_ctrl(data, &data->exposure, data->ctrls.exposure.val,
				       cfg->exposure_delay);
		k_spin_unlock(&data->lock, key);
		return 0;
	case VIDEO_CID_ANALOGUE_GAIN:
		key = k_spin_lock(&data->lock);
		emul_imager_delay_ctrl(data, &data->gain, data->ctrls.gain.val, cfg->gain_delay);
		k_spin_unlock(&data->lock, key);
		return 0;
	default:
		return emul_imager_write_reg(dev, EMUL_IMAGER_REG_CUSTOM, data->ctrls.custom.val);
	}
}

/* Customize this function according to your "struct emul_imager_mode". */
static int emul_imager_set_mode(const struct device *dev, const struct emul_imager_mode *mode)
{
	struct emul_imager_data *data = dev->data;
	int ret;

	if (data->mode == mode) {
		return 0;
	}

	LOG_DBG("Applying mode %p at %d FPS", mode, mode->fps);

	/* Apply all the configuration registers for that mode */
	for (int i = 0; i < 2; i++) {
		ret = emul_imager_write_multi(dev, mode->regs[i]);
		if (ret < 0) {
			goto err;
		}
	}

	data->mode = mode;
	return 0;
err:
	LOG_ERR("Could not apply mode %p (%u FPS)", mode, mode->fps);
	return ret;
}

static int emul_imager_set_frmival(const struct device *dev, struct video_frmival *frmival)
{
	struct emul_imager_data *data = dev->data;
	struct video_frmival_enum fie = {.format = &data->fmt, .discrete = *frmival};
	int ret;

	ret = video_closest_frmival(dev, &fie);
	if (ret < 0) {
		return ret;
	}

	LOG_DBG("Applying frame interval number %u", fie.index);
	return emul_imager_set_mode(dev, &emul_imager_modes[data->fmt_id][fie.index]);
}

static int emul_imager_get_frmival(const struct device *dev, struct video_frmival *frmival)
{
	struct emul_imager_data *data = dev->data;

	frmival->numerator = 1;
	frmival->denominator = data->mode->fps;
	return 0;
}

static int emul_imager_enum_frmival(const struct device *dev, struct video_frmival_enum *fie)
{
	const struct emul_imager_mode *mode;
	size_t fmt_id;
	int ret;

	ret = video_format_caps_index(fmts, fie->format, &fmt_id);
	if (ret < 0) {
		return ret;
	}

	mode = &emul_imager_modes[fmt_id][fie->index];

	fie->type = VIDEO_FRMIVAL_TYPE_DISCRETE;
	fie->discrete.numerator = 1;
	fie->discrete.denominator = mode->fps;

	return mode->fps == 0;
}

static int emul_imager_set_fmt(const struct device *const dev, struct video_format *fmt)
{
	struct emul_imager_data *data = dev->data;
	size_t fmt_id;
	int ret;

	if (memcmp(&data->fmt, fmt, sizeof(data->fmt)) == 0) {
		return 0;
	}

	ret = video_format_caps_index(fmts, fmt, &fmt_id);
	if (ret < 0) {
		LOG_ERR("Format %x %ux%u not found", fmt->pixelformat, fmt->width, fmt->height);
		return ret;
	}

	ret = emul_imager_set_mode(dev, &emul_imager_modes[fmt_id][0]);
	if (ret < 0) {
		return ret;
	}

	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->fmt_id = fmt_id;
	data->fmt = *fmt;
	emul_imager_fill_line(data);
#ifdef CONFIG_VIDEO_EMUL_IMAGER_HOST_FRAMES
	/* The host frames now come in the new format */
	data->host.scene = NULL;
	data->host.offset = 0;
#endif
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int emul_imager_get_fmt(const struct device *dev, struct video_format *fmt)
{
	struct emul_imager_data *data = dev->data;

	*fmt = data->fmt;
	return 0;
}

static int emul_imager_get_caps(const struct device *dev, struct video_caps *caps)
{
	caps->format_caps = fmts;
	return 0;
}

static int emul_imager_set_stream(const struct device *dev, bool enable, enum video_buf_type type)
{
	struct emul_imager_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	/* A new stream starts with every scheduled value in effect */
	data->streaming = enable;
	data->frame = 0;
	/* Groups of controls left at the end of a stream are dropped, not those queued before it */
	if (!enable) {
		data->request_count = 0;
	}
	(void)emul_imager_take_ctrl(&data->exposure, UINT32_MAX);
	(void)emul_imager_take_ctrl(&data->gain, UINT32_MAX);
	emul_imager_fill_line(data);
	k_spin_unlock(&data->lock, key);

	return emul_imager_write_reg(dev, EMUL_IMAGER_REG_CTRL, enable ? 1 : 0);
}

static DEVICE_API(video, emul_imager_driver_api) = {
	.set_ctrl = emul_imager_set_ctrl,
	.set_frmival = emul_imager_set_frmival,
	.get_frmival = emul_imager_get_frmival,
	.enum_frmival = emul_imager_enum_frmival,
	.set_format = emul_imager_set_fmt,
	.get_format = emul_imager_get_fmt,
	.get_caps = emul_imager_get_caps,
	.set_stream = emul_imager_set_stream,
	.queue_ctrls = emul_imager_queue_ctrls,
};

static int emul_imager_init_controls(const struct device *dev)
{
	struct emul_imager_data *drv_data = dev->data;
	int ret;

	ret = video_register_ctrl(&drv_data->ctrls.custom, dev);
	if (ret < 0) {
		return ret;
	}

	ret = video_register_ctrl(&drv_data->ctrls.exposure, dev);
	if (ret < 0) {
		return ret;
	}

	return video_register_ctrl(&drv_data->ctrls.gain, dev);
}

#ifdef CONFIG_VIDEO_EMUL_IMAGER_HOST_FRAMES
/* Frames the host pipe is enlarged to hold, so that a frame is written at once */
#define EMUL_IMAGER_PIPE_FRAMES 2

static int emul_imager_host_init(const struct device *dev)
{
	const struct emul_imager_config *cfg = dev->config;
	struct emul_imager_host *host = &((struct emul_imager_data *)dev->data)->host;
	int ret;

	host->fd = -1;
	if (cfg->fifo_path == NULL) {
		return 0;
	}

	/* Created now, so that a writer can attach at any time, streaming or not */
	ret = video_nsi_fifo_open_bottom(cfg->fifo_path, &host->created);
	if (ret < 0) {
		LOG_ERR("Could not open the host FIFO %s (%d)", cfg->fifo_path,
			-nsi_errno_from_mid(-ret));
		return -nsi_errno_from_mid(-ret);
	}

	host->fd = ret;
	host->incoming = cfg->host_frames[0];

	ret = video_nsi_fifo_grow_pipe_bottom(host->fd,
					      EMUL_IMAGER_PIPE_FRAMES * EMUL_IMAGER_FRAME_SIZE_MAX);
	if (ret >= 0 && (size_t)ret < EMUL_IMAGER_FRAME_SIZE_MAX) {
		LOG_WRN("Host FIFO capped at %d bytes, less than a frame", ret);
	}

	LOG_INF("Reading the scene from the host FIFO %s", cfg->fifo_path);

	return 0;
}

static void emul_imager_host_cleanup(const struct device *dev)
{
	const struct emul_imager_config *cfg = dev->config;
	struct emul_imager_host *host = &((struct emul_imager_data *)dev->data)->host;

	if (host->created) {
		video_nsi_fifo_unlink_bottom(cfg->fifo_path);
	}
}
#endif

int emul_imager_init(const struct device *dev)
{
	struct video_format fmt = {
		.pixelformat = fmts[0].pixelformat,
		.width = fmts[0].width_min,
		.height = fmts[0].height_min,
	};
	struct emul_imager_data *data = dev->data;
	uint8_t sensor_id;
	int ret;

	data->exposure.applied = EMUL_IMAGER_EXPOSURE_DEF;
	data->gain.applied = EMUL_IMAGER_GAIN_DEF;

	if (/* !i2c_is_ready_dt(&cfg->i2c) */ false) {
		/* LOG_ERR("Bus %s is not ready", cfg->i2c.bus->name); */
		return -ENODEV;
	}

	ret = emul_imager_read_reg(dev, EMUL_IMAGER_REG_SENSOR_ID, &sensor_id);
	if (ret < 0 || sensor_id != EMUL_IMAGER_SENSOR_ID) {
		LOG_ERR("Failed to get a correct sensor ID 0x%x",  sensor_id);
		return ret;
	}

	ret = emul_imager_write_multi(dev, emul_imager_init_regs);
	if (ret < 0) {
		LOG_ERR("Could not set initial registers");
		return ret;
	}

	ret = emul_imager_set_fmt(dev, &fmt);
	if (ret < 0) {
		LOG_ERR("Failed to set to default format %x %ux%u",
			fmt.pixelformat, fmt.width, fmt.height);
	}

#ifdef CONFIG_VIDEO_EMUL_IMAGER_HOST_FRAMES
	ret = emul_imager_host_init(dev);
	if (ret < 0) {
		return ret;
	}
#endif

	/* Initialize controls */
	return emul_imager_init_controls(dev);
}

#ifdef CONFIG_VIDEO_EMUL_IMAGER_HOST_FRAMES
#define EMUL_IMAGER_HAS_HOST(inst) DT_INST_NODE_HAS_PROP(inst, fifo_path)

/* Frames are only allocated for the instances reading from the host */
#define EMUL_IMAGER_HOST_DEFINE(inst)                                                              \
	IF_ENABLED(EMUL_IMAGER_HAS_HOST(inst),                                                     \
		   (static uint8_t emul_imager_host_frames_##inst[2][EMUL_IMAGER_FRAME_SIZE_MAX];))

#define EMUL_IMAGER_HOST_FRAMES(inst)                                                              \
	COND_CODE_1(EMUL_IMAGER_HAS_HOST(inst), (emul_imager_host_frames_##inst), (NULL))

#define EMUL_IMAGER_HOST_CLEANUP(inst)                                                             \
	static void emul_imager_host_cleanup_##inst(void)                                          \
	{                                                                                          \
		emul_imager_host_cleanup(DEVICE_DT_INST_GET(inst));                                \
	}                                                                                          \
	NATIVE_TASK(emul_imager_host_cleanup_##inst, ON_EXIT, 1);
#else
#define EMUL_IMAGER_HOST_DEFINE(inst)
#define EMUL_IMAGER_HOST_FRAMES(inst) NULL
#define EMUL_IMAGER_HOST_CLEANUP(inst)
#endif

#define EMUL_IMAGER_DEFINE(inst)                                                                   \
	static struct emul_imager_data emul_imager_data_##inst = {                                 \
		.ctrls.custom = {.id = EMUL_IMAGER_CID_CUSTOM,                                     \
				 .range = {.max = 255, .def = 128}},                               \
		.ctrls.exposure = {.id = VIDEO_CID_EXPOSURE,                                       \
				   .range = {.min = 1,                                             \
					     .max = 1000,                                          \
					     .def = EMUL_IMAGER_EXPOSURE_DEF}},                    \
		.ctrls.gain = {.id = VIDEO_CID_ANALOGUE_GAIN,                                      \
			       .range = {.min = 1, .max = 64, .def = EMUL_IMAGER_GAIN_DEF}},       \
	};                                                                                         \
                                                                                                   \
	EMUL_IMAGER_HOST_DEFINE(inst)                                                              \
                                                                                                   \
	static const struct emul_imager_config emul_imager_cfg_##inst = {                          \
		.i2c = /* I2C_DT_SPEC_INST_GET(inst) */ {0},                                       \
		.exposure_delay = DT_INST_PROP(inst, exposure_delay),                              \
		.gain_delay = DT_INST_PROP(inst, gain_delay),                                      \
		.fifo_path = DT_INST_PROP_OR(inst, fifo_path, NULL),                               \
		.host_frames = EMUL_IMAGER_HOST_FRAMES(inst),                                      \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, &emul_imager_init, NULL, &emul_imager_data_##inst,             \
			      &emul_imager_cfg_##inst, POST_KERNEL, CONFIG_VIDEO_INIT_PRIORITY,    \
			      &emul_imager_driver_api);                                            \
                                                                                                   \
	VIDEO_DEVICE_DEFINE(emul_imager_##inst, DEVICE_DT_INST_GET(inst), NULL);                   \
                                                                                                   \
	EMUL_IMAGER_HOST_CLEANUP(inst)

DT_INST_FOREACH_STATUS_OKAY(EMUL_IMAGER_DEFINE)

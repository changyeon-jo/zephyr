/*
 * Copyright (c) 2024 tinyVision.ai Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_video_emul_rx

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/video.h>
#include <zephyr/drivers/video/emul_rx.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/video/video.h>

#include "video_common.h"
#include "video_emul_imager.h"

LOG_MODULE_REGISTER(video_emul_rx, CONFIG_VIDEO_LOG_LEVEL);

struct emul_rx_config {
	const struct device *source_dev;
	/* Produce frames at the source's frame rate, dropping those that find no buffer */
	bool frame_pacing;
};

struct emul_rx_data {
	const struct device *dev;
	struct video_format fmt;
	struct k_work work;
	struct k_fifo fifo_in;
	struct k_fifo fifo_out;
#ifdef CONFIG_POLL
	struct k_poll_signal *sig;
#endif
	/* Statistics buffers, filled with each frame while the metadata stream runs */
	struct k_fifo meta_fifo_in;
	struct k_fifo meta_fifo_out;
	bool meta_streaming;
	/* Sequence number of the next frame */
	uint32_t sequence;
	/* Frame clock, with frame-pacing */
	struct k_timer frame_timer;
	struct k_work frame_work;
};

static const struct video_format_cap emul_rx_meta_caps[] = {
	{.pixelformat = VIDEO_META_FMT_EMUL_RX_STATS},
	{0},
};

static void emul_rx_meta_fmt(struct video_format *fmt)
{
	fmt->pixelformat = VIDEO_META_FMT_EMUL_RX_STATS;
	fmt->width = 0;
	fmt->height = 0;
	fmt->pitch = 0;
	fmt->size = sizeof(struct video_emul_rx_stats);
}

static int emul_rx_set_frmival(const struct device *dev, struct video_frmival *frmival)
{
	const struct emul_rx_config *cfg = dev->config;

	return video_set_frmival(cfg->source_dev, frmival);
}

static int emul_rx_get_frmival(const struct device *dev, struct video_frmival *frmival)
{
	const struct emul_rx_config *cfg = dev->config;

	return video_get_frmival(cfg->source_dev, frmival);
}

static int emul_rx_enum_frmival(const struct device *dev, struct video_frmival_enum *fie)
{
	const struct emul_rx_config *cfg = dev->config;

	return video_enum_frmival(cfg->source_dev, fie);
}

static int emul_rx_set_fmt(const struct device *const dev, struct video_format *fmt)
{
	const struct emul_rx_config *cfg = dev->config;
	struct emul_rx_data *data = dev->data;
	int ret;

	if (fmt->type == VIDEO_BUF_TYPE_META_OUTPUT) {
		if (fmt->pixelformat != VIDEO_META_FMT_EMUL_RX_STATS) {
			return -ENOTSUP;
		}
		emul_rx_meta_fmt(fmt);
		return 0;
	}

	if (fmt->type == VIDEO_BUF_TYPE_META_INPUT) {
		return -ENOTSUP;
	}

	/* Propagate the format selection to the source */
	ret = video_set_format(cfg->source_dev, fmt);
	if (ret < 0) {
		LOG_DBG("Failed to set %s format to %x %ux%u", cfg->source_dev->name,
			fmt->pixelformat, fmt->width, fmt->height);
		return -EINVAL;
	}

	/* Cache the format selected locally to use it for getting the size of the buffer  */
	ret = video_estimate_fmt_size(fmt);
	if (ret < 0) {
		return ret;
	}

	data->fmt = *fmt;

	return 0;
}

static int emul_rx_get_fmt(const struct device *dev, struct video_format *fmt)
{
	struct emul_rx_data *data = dev->data;

	if (fmt->type == VIDEO_BUF_TYPE_META_OUTPUT) {
		emul_rx_meta_fmt(fmt);
		return 0;
	}

	*fmt = data->fmt;
	return 0;
}

static int emul_rx_get_caps(const struct device *dev, struct video_caps *caps)
{
	const struct emul_rx_config *cfg = dev->config;

	caps->min_vbuf_count = 1;

	if (caps->type == VIDEO_BUF_TYPE_META_OUTPUT) {
		caps->format_caps = emul_rx_meta_caps;
		return 0;
	}

	if (caps->type == VIDEO_BUF_TYPE_META_INPUT) {
		return -ENOTSUP;
	}

	return video_get_caps(cfg->source_dev, caps);
}

static int emul_rx_set_stream(const struct device *dev, bool enable, enum video_buf_type type)
{
	const struct emul_rx_config *cfg = dev->config;
	struct emul_rx_data *data = dev->data;
	struct video_frmival frmival;
	k_timeout_t period;
	int ret;

	if (type == VIDEO_BUF_TYPE_META_OUTPUT) {
		data->meta_streaming = enable;
		return 0;
	}

	if (type == VIDEO_BUF_TYPE_META_INPUT) {
		return -ENOTSUP;
	}

	if (enable) {
		data->sequence = 0;
	} else if (cfg->frame_pacing) {
		k_timer_stop(&data->frame_timer);
		k_work_cancel(&data->frame_work);
	}

	/* A real hardware driver would first start / stop its own peripheral */
	ret = enable ? video_stream_start(cfg->source_dev, type)
		     : video_stream_stop(cfg->source_dev, type);
	if (ret < 0 || !enable || !cfg->frame_pacing) {
		return ret;
	}

	ret = video_get_frmival(cfg->source_dev, &frmival);
	if (ret < 0 || frmival.denominator == 0) {
		return -EIO;
	}

	period = K_USEC(
		DIV_ROUND_CLOSEST((uint64_t)USEC_PER_SEC * frmival.numerator, frmival.denominator));
	k_timer_start(&data->frame_timer, period, period);

	return 0;
}

/* Simulate a statistics block measuring the frame, if a statistics buffer is queued */
static void emul_rx_fill_stats(struct emul_rx_data *data, const struct video_buffer *vbuf)
{
	struct video_emul_rx_stats stats = {.bytes = vbuf->bytesused};
	struct video_buffer *mbuf;

	if (!data->meta_streaming) {
		return;
	}

	mbuf = k_fifo_get(&data->meta_fifo_in, K_NO_WAIT);
	if (mbuf == NULL) {
		return;
	}

	for (size_t i = 0; i < vbuf->bytesused; i++) {
		stats.sum += vbuf->buffer[i];
	}

	memcpy(mbuf->buffer, &stats, sizeof(stats));
	mbuf->bytesused = sizeof(stats);
	mbuf->sequence = vbuf->sequence;
	mbuf->tag = vbuf->tag;
	mbuf->timestamp = vbuf->timestamp;
	mbuf->line_offset = 0;

	k_fifo_put(&data->meta_fifo_out, mbuf);
#ifdef CONFIG_POLL
	if (data->sig != NULL) {
		k_poll_signal_raise(data->sig, VIDEO_BUF_DONE);
	}
#endif
}

/* Receive the frame that the imager just started into the buffer */
static void emul_rx_fill(struct emul_rx_data *data, struct video_buffer *vbuf, uint32_t sequence,
			 uint32_t tag)
{
	const struct emul_rx_config *cfg = data->dev->config;
	struct video_format *fmt = &data->fmt;

	vbuf->bytesused = fmt->pitch * fmt->height;
	vbuf->line_offset = 0;
	vbuf->sequence = sequence;
	vbuf->tag = tag;
	vbuf->timestamp = k_uptime_get_32();

	LOG_DBG("Inserting %u bytes into buffer %p", vbuf->bytesused, vbuf->buffer);

	/* Simulate the MIPI/DVP hardware transferring image data line-by-line from the
	 * imager to the video buffer memory using DMA copying the data line-by-line over
	 * the whole frame. vbuf->size is already checked in emul_rx_enqueue().
	 */
	for (size_t i = 0; i + fmt->pitch <= vbuf->bytesused; i += fmt->pitch) {
		emul_imager_read_line(cfg->source_dev, i / fmt->pitch, vbuf->buffer + i,
				      fmt->pitch);
	}

	emul_rx_fill_stats(data, vbuf);

	/* Once the buffer is completed, submit it to the video buffer */
	k_fifo_put(&data->fifo_out, vbuf);
#ifdef CONFIG_POLL
	if (data->sig != NULL) {
		k_poll_signal_raise(data->sig, VIDEO_BUF_DONE);
	}
#endif
}

/* Without frame-pacing, a frame is produced as soon as a buffer is queued */
static void emul_rx_worker(struct k_work *work)
{
	struct emul_rx_data *data = CONTAINER_OF(work, struct emul_rx_data, work);
	const struct emul_rx_config *cfg = data->dev->config;
	struct video_format *fmt = &data->fmt;
	struct video_buffer *vbuf;

	LOG_DBG("Queueing a frame of %u bytes in format %x %ux%u", fmt->pitch * fmt->height,
		fmt->pixelformat, fmt->width, fmt->height);

	while ((vbuf = k_fifo_get(&data->fifo_in, K_NO_WAIT)) != NULL) {
		uint32_t tag = emul_imager_frame_start(cfg->source_dev);

		emul_rx_fill(data, vbuf, data->sequence++, tag);
	}
}

/* With frame-pacing, a frame is produced at each tick, and dropped if no buffer is queued */
static void emul_rx_frame_worker(struct k_work *work)
{
	struct emul_rx_data *data = CONTAINER_OF(work, struct emul_rx_data, frame_work);
	const struct emul_rx_config *cfg = data->dev->config;
	uint32_t sequence = data->sequence++;
	struct video_buffer *vbuf;
	uint32_t tag;

	tag = emul_imager_frame_start(cfg->source_dev);

	vbuf = k_fifo_get(&data->fifo_in, K_NO_WAIT);
	if (vbuf == NULL) {
		LOG_DBG("Frame %u dropped: no buffer", sequence);
		return;
	}

	emul_rx_fill(data, vbuf, sequence, tag);
}

static void emul_rx_frame_tick(struct k_timer *timer)
{
	struct emul_rx_data *data = CONTAINER_OF(timer, struct emul_rx_data, frame_timer);

	k_work_submit(&data->frame_work);
}

static int emul_rx_enqueue(const struct device *dev, struct video_buffer *vbuf)
{
	const struct emul_rx_config *cfg = dev->config;
	struct emul_rx_data *data = dev->data;
	struct video_format *fmt = &data->fmt;

	if (vbuf->type == VIDEO_BUF_TYPE_META_OUTPUT) {
		if (vbuf->size < sizeof(struct video_emul_rx_stats)) {
			LOG_ERR("Buffer too small for the statistics");
			return -ENOMEM;
		}

		vbuf->bytesused = 0;
		k_fifo_put(&data->meta_fifo_in, vbuf);
		return 0;
	}

	if (vbuf->type == VIDEO_BUF_TYPE_META_INPUT) {
		return -ENOTSUP;
	}

	if (vbuf->size < fmt->pitch * fmt->height) {
		LOG_ERR("Buffer too small for a full frame");
		return -ENOMEM;
	}

	/* The buffer has not been filled yet: flag as empty */
	vbuf->bytesused = 0;

	/* Submit the buffer for processing in the worker, where everything happens */
	k_fifo_put(&data->fifo_in, vbuf);
	if (!cfg->frame_pacing) {
		k_work_submit(&data->work);
	}

	return 0;
}

static int emul_rx_dequeue(const struct device *dev, struct video_buffer **vbufp,
			   k_timeout_t timeout)
{
	struct emul_rx_data *data = dev->data;
	bool meta = (*vbufp != NULL) && ((*vbufp)->type == VIDEO_BUF_TYPE_META_OUTPUT);

	/* All the processing is expected to happen in the worker */
	*vbufp = k_fifo_get(meta ? &data->meta_fifo_out : &data->fifo_out, timeout);
	if (*vbufp == NULL) {
		return -EAGAIN;
	}

	return 0;
}

static int emul_rx_flush(const struct device *dev, bool cancel)
{
	const struct emul_rx_config *cfg = dev->config;
	struct emul_rx_data *data = dev->data;
	struct k_work_sync sync;

	if (cancel) {
		struct video_buffer *vbuf;

		/* Cancel the jobs that were not running */
		k_work_cancel(&data->work);

		/* Flush the jobs that were still running */
		k_work_flush(&data->work, &sync);

		/* Empty all the cancelled items */
		while ((vbuf = k_fifo_get(&data->fifo_in, K_NO_WAIT))) {
			k_fifo_put(&data->fifo_out, vbuf);
#ifdef CONFIG_POLL
			if (data->sig != NULL) {
				k_poll_signal_raise(data->sig, VIDEO_BUF_ABORTED);
			}
#endif
		}
		while ((vbuf = k_fifo_get(&data->meta_fifo_in, K_NO_WAIT))) {
			k_fifo_put(&data->meta_fifo_out, vbuf);
#ifdef CONFIG_POLL
			if (data->sig != NULL) {
				k_poll_signal_raise(data->sig, VIDEO_BUF_ABORTED);
			}
#endif
		}
	} else if (cfg->frame_pacing) {
		/* Wait for the frame clock to fill all the queued buffers */
		while (!k_fifo_is_empty(&data->fifo_in)) {
			k_sleep(K_MSEC(1));
		}
	} else {
		/* Process all the remaining items from the queue */
		k_work_flush(&data->work, &sync);
	}

	return 0;
}

#ifdef CONFIG_POLL
static int emul_rx_set_signal(const struct device *dev, struct k_poll_signal *sig)
{
	struct emul_rx_data *data = dev->data;

	if (data->sig != NULL && sig != NULL) {
		return -EALREADY;
	}

	data->sig = sig;

	return 0;
}
#endif

static DEVICE_API(video, emul_rx_driver_api) = {
	.set_frmival = emul_rx_set_frmival,
	.get_frmival = emul_rx_get_frmival,
	.enum_frmival = emul_rx_enum_frmival,
	.set_format = emul_rx_set_fmt,
	.get_format = emul_rx_get_fmt,
	.get_caps = emul_rx_get_caps,
	.set_stream = emul_rx_set_stream,
	.enqueue = emul_rx_enqueue,
	.dequeue = emul_rx_dequeue,
	.flush = emul_rx_flush,
#ifdef CONFIG_POLL
	.set_signal = emul_rx_set_signal,
#endif
};

int emul_rx_init(const struct device *dev)
{
	struct emul_rx_data *data = dev->data;
	const struct emul_rx_config *cfg = dev->config;
	int ret;

	data->dev = dev;

	if (!device_is_ready(cfg->source_dev)) {
		LOG_ERR("Source device %s is not ready", cfg->source_dev->name);
		return -ENODEV;
	}

	ret = video_get_format(cfg->source_dev, &data->fmt);
	if (ret < 0) {
		return ret;
	}

	ret = video_estimate_fmt_size(&data->fmt);
	if (ret < 0) {
		return ret;
	}

	k_fifo_init(&data->fifo_in);
	k_fifo_init(&data->fifo_out);
	k_fifo_init(&data->meta_fifo_in);
	k_fifo_init(&data->meta_fifo_out);
	k_work_init(&data->work, &emul_rx_worker);
	k_work_init(&data->frame_work, &emul_rx_frame_worker);
	k_timer_init(&data->frame_timer, &emul_rx_frame_tick, NULL);

	return 0;
}

#define SOURCE_DEV(n) DEVICE_DT_GET(DT_NODE_REMOTE_DEVICE(DT_INST_ENDPOINT_BY_ID(n, 0, 0)))

#define EMUL_RX_DEFINE(n)                                                                          \
	static const struct emul_rx_config emul_rx_cfg_##n = {                                     \
		.source_dev = SOURCE_DEV(n),                                                       \
		.frame_pacing = DT_INST_PROP(n, frame_pacing),                                     \
	};                                                                                         \
                                                                                                   \
	static struct emul_rx_data emul_rx_data_##n = {                                            \
		.dev = DEVICE_DT_INST_GET(n),                                                      \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, &emul_rx_init, NULL, &emul_rx_data_##n, &emul_rx_cfg_##n,         \
			      POST_KERNEL, CONFIG_VIDEO_INIT_PRIORITY, &emul_rx_driver_api);       \
                                                                                                   \
	VIDEO_DEVICE_DEFINE(emul_rx_##n, DEVICE_DT_INST_GET(n), SOURCE_DEV(n));

DT_INST_FOREACH_STATUS_OKAY(EMUL_RX_DEFINE)

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/video.h>
#include <zephyr/kernel.h>
#include <zephyr/video/video.h>
#include <zephyr/ztest.h>

static const struct device *const video_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_camera));

/* Queue the buffer and wait for the next frame in it */
static uint32_t capture(struct video_buffer *vbuf)
{
	struct video_buffer *out = vbuf;

	zassert_ok(video_enqueue(video_dev, vbuf));
	zassert_ok(video_dequeue(video_dev, &out, K_SECONDS(1)));
	zassert_equal(out, vbuf);

	return out->sequence;
}

ZTEST(video_sequence, test_video_sequence)
{
	struct video_format fmt = {.type = VIDEO_BUF_TYPE_OUTPUT};
	struct video_buffer *vbuf;
	uint32_t sequence;
	uint32_t period;
	uint32_t last;

	zassert_true(device_is_ready(video_dev));
	zassert_ok(video_get_format(video_dev, &fmt));

	vbuf = video_buffer_alloc(fmt.pitch * fmt.height, K_NO_WAIT);
	zassert_not_null(vbuf);
	vbuf->type = VIDEO_BUF_TYPE_OUTPUT;

	/* A buffer queued before the stream starts gets frame 0 */
	zassert_ok(video_enqueue(video_dev, vbuf));
	zassert_ok(video_stream_start(video_dev, VIDEO_BUF_TYPE_OUTPUT));
	zassert_ok(video_dequeue(video_dev, &vbuf, K_SECONDS(1)));
	zassert_equal(vbuf->sequence, 0, "first frame: %u", vbuf->sequence);
	last = vbuf->timestamp;

	/* Queued again right away, the buffer gets the next frame */
	sequence = capture(vbuf);
	zassert_equal(sequence, 1, "next frame: %u", sequence);
	period = vbuf->timestamp - last;
	last = vbuf->timestamp;
	zassert_true(period > 0);

	/* The frames produced while no buffer is queued are dropped, but counted */
	k_sleep(K_MSEC(10 * period));
	sequence = capture(vbuf);
	zassert_true(sequence > 2, "no frame counted as dropped: %u", sequence);
	zassert_equal(sequence - 1, (vbuf->timestamp - last + period / 2) / period,
		      "frame %u after %u ms, at one frame every %u ms", sequence,
		      vbuf->timestamp - last, period);

	/* A new stream counts from 0 again */
	zassert_ok(video_stream_stop(video_dev, VIDEO_BUF_TYPE_OUTPUT));
	zassert_ok(video_enqueue(video_dev, vbuf));
	zassert_ok(video_stream_start(video_dev, VIDEO_BUF_TYPE_OUTPUT));
	zassert_ok(video_dequeue(video_dev, &vbuf, K_SECONDS(1)));
	zassert_equal(vbuf->sequence, 0, "first frame of a new stream: %u", vbuf->sequence);

	zassert_ok(video_stream_stop(video_dev, VIDEO_BUF_TYPE_OUTPUT));
	zassert_ok(video_buffer_release(vbuf));
}

ZTEST_SUITE(video_sequence, NULL, NULL, NULL, NULL, NULL);

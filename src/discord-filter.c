/*
obs-discord-golive
Copyright (C) 2026 obs-discord-golive contributors

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * "Discord Go Live" filter: marks a source that the dock can stream on its
 * own, instead of the whole OBS output.
 *
 * The filter itself passes video and audio through untouched. When the dock
 * starts a stream for it (discord_filter_begin), it creates:
 *
 *   - an obs_view that renders the filter's parent source on a canvas of the
 *     source's size, with its own video_t for the encoder;
 *   - an audio_t carrying the source's own audio. On every tick of OBS's
 *     audio clock the source's audio for that tick, as OBS rendered it for
 *     mixing (obs_source_get_audio_mix), is copied with the tick's timestamp
 *     into a small buffer that our audio output drains.
 *
 * So only that source's picture and sound go to Discord, whatever the
 * current scene shows and whatever else is in the audio mix.
 */

#include <obs-module.h>
#include <media-io/audio-io.h>
#include <util/deque.h>
#include <util/platform.h>
#include <util/util_uint64.h>
#include <util/threading.h>

#include "discord-filter.h"
#include "plugin-support.h"

/* How long to wait for a source that was not showing to report its size. */
#define SIZE_WAIT_MS 2000

/*
 * Audio is handed from OBS's audio thread (main_audio_tick) to our audio output's
 * thread through a small buffer. Both tick every AUDIO_OUTPUT_FRAMES samples
 * but not in step, so output starts only once this much is buffered.
 */
#define PREFILL_FRAMES (AUDIO_OUTPUT_FRAMES * 2)
/* More than this waiting means our output thread stalled: drop the oldest. */
#define MAX_BUFFERED_FRAMES (AUDIO_OUTPUT_FRAMES * 48)
/* A source that sends no audio at all gets silence after this many output blocks (~0.5 s). */
#define SILENT_START_BLOCKS 24

struct discord_filter {
	obs_source_t *self;

	pthread_mutex_t mutex;
	bool capturing; /* guarded by mutex: main_audio_tick copies audio */
	size_t channels;
	uint32_t sample_rate;
	struct deque audio_buf[MAX_AUDIO_CHANNELS];

	/*
	 * Timestamps (OBS clock, ns) keep audio in sync with video: the encoder
	 * lines the first audio up with the first video frame by them. They come
	 * from OBS's audio clock, so they are exactly what OBS itself uses when
	 * the source is in the program (filter_audio only sees the source's own
	 * timestamps, which for e.g. VLC run ~200 ms ahead of playback).
	 */
	uint64_t front_ts; /* timestamp of the oldest buffered sample */
	uint64_t next_ts;  /* timestamp of the next sample the output sends */
	bool started;
	int idle_blocks;

	/* Only touched from the UI thread (begin/end/destroy). */
	obs_source_t *active_parent; /* parent we made active, with a reference */
	obs_view_t *view;
	video_t *video;
	bool tapping; /* connected to OBS's audio clock */
	audio_t *audio;
};

static const char *discord_filter_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("DiscordGoLive.Filter");
}

static void *discord_filter_create(obs_data_t *settings, obs_source_t *source)
{
	UNUSED_PARAMETER(settings);

	struct discord_filter *df = bzalloc(sizeof(*df));
	df->self = source;
	pthread_mutex_init_value(&df->mutex);
	if (pthread_mutex_init(&df->mutex, NULL) != 0) {
		bfree(df);
		return NULL;
	}
	return df;
}

static void clear_audio(struct discord_filter *df)
{
	for (size_t i = 0; i < MAX_AUDIO_CHANNELS; i++)
		deque_free(&df->audio_buf[i]);
	df->front_ts = df->next_ts = 0;
	df->started = false;
	df->idle_blocks = 0;
}

static inline size_t buffered_frames(const struct discord_filter *df)
{
	return df->audio_buf[0].size / sizeof(float);
}

static inline uint64_t frames_to_ns(const struct discord_filter *df, size_t frames)
{
	return util_mul_div64(frames, 1000000000ULL, df->sample_rate);
}

/* Signed difference a - b in frames, rounded. */
static inline int64_t ns_diff_frames(const struct discord_filter *df, uint64_t a, uint64_t b)
{
	double ns = (double)(int64_t)(a - b);
	double frames = ns * df->sample_rate / 1000000000.0;
	return (int64_t)(frames < 0 ? frames - 0.5 : frames + 0.5);
}

static inline uint64_t ts_diff(uint64_t a, uint64_t b)
{
	return a < b ? b - a : a - b;
}

static void drop_front(struct discord_filter *df, size_t frames)
{
	for (size_t ch = 0; ch < df->channels; ch++)
		deque_pop_front(&df->audio_buf[ch], NULL, frames * sizeof(float));
	df->front_ts += frames_to_ns(df, frames);
}

static void main_audio_tick(void *param, size_t mix_idx, struct audio_data *data);

static void stop_capture(struct discord_filter *df)
{
	/* Order matters: nothing may pull audio or render after its owner is gone. */
	if (df->tapping) {
		audio_output_disconnect(obs_get_audio(), 0, main_audio_tick, df);
		df->tapping = false;
	}
	if (df->audio) {
		audio_output_close(df->audio);
		df->audio = NULL;
	}
	if (df->view) {
		obs_view_remove(df->view);
		obs_view_set_source(df->view, 0, NULL);
		obs_view_destroy(df->view);
		df->view = NULL;
	}
	df->video = NULL;
	if (df->active_parent) {
		obs_source_dec_active(df->active_parent);
		obs_source_release(df->active_parent);
		df->active_parent = NULL;
	}

	pthread_mutex_lock(&df->mutex);
	df->capturing = false;
	clear_audio(df);
	pthread_mutex_unlock(&df->mutex);
}

static void discord_filter_destroy(void *data)
{
	struct discord_filter *df = data;

	stop_capture(df);
	pthread_mutex_destroy(&df->mutex);
	bfree(df);
}

static obs_properties_t *discord_filter_properties(void *data)
{
	struct discord_filter *df = data;
	return discord_filter_build_properties(df->self);
}

static void discord_filter_update(void *data, obs_data_t *settings)
{
	struct discord_filter *df = data;
	UNUSED_PARAMETER(settings);
	discord_filter_settings_changed(df->self);
}

static void discord_filter_video_render(void *data, gs_effect_t *effect)
{
	struct discord_filter *df = data;
	UNUSED_PARAMETER(effect);
	obs_source_skip_video_filter(df->self);
}

/* The filter leaves the source's audio untouched. */
static struct obs_audio_data *discord_filter_audio(void *data, struct obs_audio_data *audio)
{
	UNUSED_PARAMETER(data);
	return audio;
}

/*
 * OBS audio thread, after each tick: take the source's audio that OBS just
 * rendered for this tick (the same data it mixes into the program when the
 * source is in it), stamped with the tick's time. The audio has the source's
 * volume and mute from the Audio Mixer applied, like in OBS's own output.
 */
static void main_audio_tick(void *param, size_t mix_idx, struct audio_data *data)
{
	struct discord_filter *df = param;
	UNUSED_PARAMETER(mix_idx);

	obs_source_t *parent = obs_filter_get_parent(df->self);
	if (!parent || !data->frames)
		return;

	/* OBS used the source's audio for exactly this window: it advanced the
	 * source's audio clock to the window's end. Otherwise the buffer is stale. */
	uint64_t end = data->timestamp + frames_to_ns(df, data->frames);
	if (ts_diff(obs_source_get_audio_timestamp(parent), end) > 1000000)
		return; /* nothing new (silent or paused source): the output fills silence */

	/* The source renders only the tracks it is assigned to; use its first one. */
	uint32_t mixers = obs_source_get_audio_mixers(parent);
	size_t track = 0;
	while (track < MAX_AUDIO_MIXES && !(mixers & (1u << track)))
		track++;
	if (track == MAX_AUDIO_MIXES)
		return;

	struct obs_source_audio_mix mix;
	obs_source_get_audio_mix(parent, &mix);
	if (!mix.output[track].data[0])
		return;

	pthread_mutex_lock(&df->mutex);
	if (df->capturing) {
		size_t have = buffered_frames(df);

		/* A jump in time starts a fresh run of audio. */
		if (have) {
			uint64_t expected = df->front_ts + frames_to_ns(df, have);
			int64_t off = ns_diff_frames(df, data->timestamp, expected);
			if (off > 2 || off < -2) {
				for (size_t ch = 0; ch < df->channels; ch++)
					deque_free(&df->audio_buf[ch]);
				have = 0;
			}
		}
		if (!have)
			df->front_ts = data->timestamp;

		size_t bytes = data->frames * sizeof(float);
		for (size_t ch = 0; ch < df->channels; ch++) {
			if (mix.output[track].data[ch])
				deque_push_back(&df->audio_buf[ch], mix.output[track].data[ch], bytes);
			else
				deque_push_back_zero(&df->audio_buf[ch], bytes);
		}

		have = buffered_frames(df);
		if (have > MAX_BUFFERED_FRAMES)
			drop_front(df, have - PREFILL_FRAMES);
	}
	pthread_mutex_unlock(&df->mutex);
}

/*
 * Our audio output's thread: send the next block of the source's audio, placed
 * by timestamp. Audio older than the block is dropped and gaps are silence,
 * so a late or missing chunk costs a short gap, never lasting A/V offset.
 */
static bool audio_input(void *param, uint64_t start_ts, uint64_t end_ts, uint64_t *new_ts, uint32_t active_mixers,
			struct audio_output_data *mixes)
{
	struct discord_filter *df = param;
	UNUSED_PARAMETER(end_ts);
	UNUSED_PARAMETER(active_mixers);

	pthread_mutex_lock(&df->mutex);

	if (!df->started) {
		if (buffered_frames(df) >= PREFILL_FRAMES) {
			df->next_ts = df->front_ts;
		} else if (++df->idle_blocks > SILENT_START_BLOCKS) {
			/* No audio from this source: send silence so the stream can start. */
			df->next_ts = start_ts;
		} else {
			pthread_mutex_unlock(&df->mutex);
			return false; /* nothing sent; the encoder waits */
		}
		df->started = true;
	}

	/* Mix buffers start zeroed: whatever is not filled below stays silent. */
	size_t out = 0;
	while (out < AUDIO_OUTPUT_FRAMES) {
		size_t have = buffered_frames(df);
		if (!have)
			break;

		uint64_t want_ts = df->next_ts + frames_to_ns(df, out);
		int64_t ahead = ns_diff_frames(df, df->front_ts, want_ts);
		if (ahead < 0) {
			/* Older than what we send now (it came too late): drop it. */
			drop_front(df, (size_t)-ahead < have ? (size_t)-ahead : have);
			continue;
		}
		if (ahead > 0) {
			/* Starts later: silence until then. */
			if ((size_t)ahead >= AUDIO_OUTPUT_FRAMES - out)
				break;
			out += (size_t)ahead;
		}

		size_t n = AUDIO_OUTPUT_FRAMES - out < have ? AUDIO_OUTPUT_FRAMES - out : have;
		for (size_t ch = 0; ch < df->channels; ch++)
			deque_pop_front(&df->audio_buf[ch], mixes[0].data[ch] + out, n * sizeof(float));
		df->front_ts += frames_to_ns(df, n);
		out += n;
	}

	*new_ts = df->next_ts;
	df->next_ts += frames_to_ns(df, AUDIO_OUTPUT_FRAMES);
	pthread_mutex_unlock(&df->mutex);
	return true;
}

const char *discord_filter_begin(obs_source_t *filter, video_t **video, audio_t **audio, uint32_t *width,
				 uint32_t *height)
{
	struct discord_filter *df = obs_obj_get_data(filter);
	obs_source_t *parent = obs_filter_get_parent(filter);
	if (!df || !parent)
		return "DiscordGoLive.Error.FilterSource";

	stop_capture(df);

	/*
	 * Make the source fully active, as if it were in the program: media files
	 * and similar sources only start playing then, so a source that is not
	 * in the current scene still streams. It reports its size once its first
	 * frame is in, so wait a moment for that.
	 */
	df->active_parent = obs_source_get_ref(parent);
	if (df->active_parent)
		obs_source_inc_active(df->active_parent);

	df->view = obs_view_create();
	obs_view_set_source(df->view, 0, parent);

	uint32_t w = 0, h = 0;
	for (int waited = 0; waited <= SIZE_WAIT_MS; waited += 50) {
		/* Encoders need even sizes. */
		w = obs_source_get_width(parent) & ~1u;
		h = obs_source_get_height(parent) & ~1u;
		if (w && h)
			break;
		os_sleep_ms(50);
	}
	if (!w || !h) {
		stop_capture(df);
		return "DiscordGoLive.Error.FilterNoVideo";
	}

	struct obs_video_info ovi;
	if (!obs_get_video_info(&ovi)) {
		stop_capture(df);
		return "DiscordGoLive.Error.FilterSource";
	}
	ovi.base_width = ovi.output_width = w;
	ovi.base_height = ovi.output_height = h;

	df->video = obs_view_add2(df->view, &ovi);
	if (!df->video) {
		stop_capture(df);
		return "DiscordGoLive.Error.FilterSource";
	}

	struct obs_audio_info oai;
	if (!obs_get_audio_info(&oai)) {
		stop_capture(df);
		return "DiscordGoLive.Error.FilterSource";
	}

	pthread_mutex_lock(&df->mutex);
	clear_audio(df);
	df->channels = get_audio_channels(oai.speakers);
	df->sample_rate = oai.samples_per_sec;
	df->capturing = true;
	pthread_mutex_unlock(&df->mutex);

	struct audio_output_info aoi = {
		.name = "discord golive source audio",
		.samples_per_sec = oai.samples_per_sec,
		.format = AUDIO_FORMAT_FLOAT_PLANAR,
		.speakers = oai.speakers,
		.input_callback = audio_input,
		.input_param = df,
	};
	if (audio_output_open(&df->audio, &aoi) != AUDIO_OUTPUT_SUCCESS) {
		df->audio = NULL;
		stop_capture(df);
		return "DiscordGoLive.Error.FilterSource";
	}

	/* Raw float planar, like the source's own audio buffers. */
	if (!audio_output_connect(obs_get_audio(), 0, NULL, main_audio_tick, df)) {
		stop_capture(df);
		return "DiscordGoLive.Error.FilterSource";
	}
	df->tapping = true;

	obs_log(LOG_INFO, "streaming source '%s' on its own (%ux%u)", obs_source_get_name(parent), w, h);
	*video = df->video;
	*audio = df->audio;
	*width = w;
	*height = h;
	return NULL;
}

void discord_filter_end(obs_source_t *filter)
{
	struct discord_filter *df = filter ? obs_obj_get_data(filter) : NULL;
	if (df)
		stop_capture(df);
}

bool discord_filter_is(obs_source_t *source)
{
	return source && strcmp(obs_source_get_id(source), DISCORD_FILTER_ID) == 0;
}

void discord_register_filter(void)
{
	struct obs_source_info info = {
		.id = DISCORD_FILTER_ID,
		.type = OBS_SOURCE_TYPE_FILTER,
		.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO,
		.get_name = discord_filter_name,
		.create = discord_filter_create,
		.destroy = discord_filter_destroy,
		.get_properties = discord_filter_properties,
		.update = discord_filter_update,
		.video_render = discord_filter_video_render,
		.filter_audio = discord_filter_audio,
	};

	obs_register_source(&info);
}

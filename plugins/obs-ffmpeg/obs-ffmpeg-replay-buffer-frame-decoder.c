#include "obs-ffmpeg-replay-buffer-frame-decoder.h"

#include "obs-ffmpeg-compat.h"

#include <obs.h>
#include <util/bmem.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>

#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/mem.h>
#include <libswscale/swscale.h>

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#if defined(__has_include) && __has_include(<pthread/qos.h>)
#include <pthread/qos.h>
#endif
#else
#include <sys/resource.h>
#endif

struct replay_buffer_decoder {
	AVCodecContext *decoder;
	SwsContext *scaler;
	/* Device kept for the whole playback session; NULL while decoding on the
	 * CPU. hw_format is the pixel format the decoder produces on it. */
	AVBufferRef *hw_device;
	enum AVHWDeviceType hw_type;
	enum AVPixelFormat hw_format;
	bool hw_disabled;
	/* Colour description currently applied to scaler; -1 means the context was
	 * just rebuilt and still carries libswscale's own defaults. */
	int scaler_colorspace;
	int scaler_range;
	int scaler_width;
	int scaler_height;
	enum AVPixelFormat scaler_format;
	bool scaler_configured;
	bool hdr_reported;
	bool failed;
	bool has_extradata;
	int failures;
};

struct replay_buffer_frame_decoder {
	obs_encoder_t *encoder;
	replay_buffer_cache_t *cache;

	/* A single latest request: a slow decode must never queue up behind older
	 * requests while the timeline is being dragged. */
	pthread_t thread;
	bool thread_started;
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	bool stopping;
	bool has_request;
	int64_t request_time_usec;
	uint64_t request_id;
	uint64_t latest_id;
	bool has_result;
	uint64_t result_id;
	bool result_failed;
	uint8_t *rgba;
	uint32_t width;
	uint32_t height;
	size_t size;
	struct replay_buffer_decoder decoder;
};

/* Encoders report their codec with whatever spelling they like - Quartz reports
 * "h264", the QSV plugin reports "H.264" - so compare without case and accept
 * the usual aliases. */
static enum AVCodecID codec_id_from_name(const char *codec)
{
	if (!codec) {
		return AV_CODEC_ID_NONE;
	}

	char lower[32];
	size_t len = strlen(codec);
	if (len >= sizeof(lower)) {
		len = sizeof(lower) - 1;
	}
	for (size_t i = 0; i < len; i++) {
		lower[i] = (char)tolower((unsigned char)codec[i]);
	}
	lower[len] = 0;

	if (strcmp(lower, "h264") == 0 || strcmp(lower, "h.264") == 0 || strcmp(lower, "avc") == 0 ||
	    strcmp(lower, "avc1") == 0) {
		return AV_CODEC_ID_H264;
	}
	if (strcmp(lower, "hevc") == 0 || strcmp(lower, "h265") == 0 || strcmp(lower, "h.265") == 0 ||
	    strcmp(lower, "hev1") == 0 || strcmp(lower, "hvc1") == 0) {
		return AV_CODEC_ID_HEVC;
	}
	if (strcmp(lower, "av1") == 0 || strcmp(lower, "av01") == 0) {
		return AV_CODEC_ID_AV1;
	}
	if (strcmp(lower, "prores") == 0) {
		return AV_CODEC_ID_PRORES;
	}
	if (strcmp(lower, "vp9") == 0) {
		return AV_CODEC_ID_VP9;
	}
	if (strcmp(lower, "vp8") == 0) {
		return AV_CODEC_ID_VP8;
	}

	return AV_CODEC_ID_NONE;
}

/* Everything OBS can hand the replay decodes through libavcodec, so the
 * known names are mapped explicitly and anything else is looked up by name. */
static const AVCodec *find_decoder_for_codec(const char *codec_name)
{
	if (!codec_name || !*codec_name) {
		return NULL;
	}

	const enum AVCodecID codec_id = codec_id_from_name(codec_name);
	if (codec_id != AV_CODEC_ID_NONE) {
		const AVCodec *codec = avcodec_find_decoder(codec_id);
		if (codec) {
			return codec;
		}
	}

	return avcodec_find_decoder_by_name(codec_name);
}

static void decoder_thread_set_low_priority(void)
{
#ifdef _WIN32
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__APPLE__)
	/* Nice values are per-process on macOS, so lowering them would drag the
	 * whole application down; use the thread QoS class instead. SDKs without
	 * the QoS API simply keep the default priority. */
#if defined(__has_include) && __has_include(<pthread/qos.h>)
	pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
#elif defined(__linux__)
	/* Linux applies nice values per thread. */
	setpriority(PRIO_PROCESS, 0, 10);
#endif
}

static void decoder_report_failure(struct replay_buffer_decoder *decoder, int code)
{
	if (decoder->failures < 3) {
		blog(LOG_INFO, "[replay] keyframe decode failed (%d)", code);
	}

	decoder->failures++;

	/* A device that keeps rejecting pictures would leave playback stuck on a
	 * blank frame; drop it so the next decode reopens the stream in software. */
	if (decoder->hw_device && decoder->failures >= 10) {
		blog(LOG_INFO, "[replay] hardware decoding stopped working, falling back to software");
		av_buffer_unref(&decoder->hw_device);
		decoder->hw_disabled = true;
		avcodec_free_context(&decoder->decoder);
	}
}

/* Appends every parameter set NAL it finds in an Annex B packet, start code
 * included, so libavcodec gets the same shape it expects in extradata. */
static bool append_parameter_sets(enum AVCodecID codec_id, const uint8_t *data, size_t size, struct dstr *out)
{
	if (!data || !size) {
		return false;
	}

	size_t i = 0;
	bool found = false;
	while (i + 3 < size) {
		size_t start = 0;
		if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
			start = i + 3;
		} else if (i + 4 < size && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) {
			start = i + 4;
		} else {
			i++;
			continue;
		}

		/* End of this NAL: the next start code, or the end of the packet. */
		size_t end = size;
		for (size_t j = start; j + 2 < size; j++) {
			if (data[j] == 0 && data[j + 1] == 0 &&
			    (data[j + 2] == 1 || (data[j + 2] == 0 && j + 3 < size && data[j + 3] == 1))) {
				end = j;
				break;
			}
		}
		if (end <= start) {
			i = start;
			continue;
		}

		const int nal_type = codec_id == AV_CODEC_ID_HEVC ? (int)((data[start] >> 1) & 0x3F)
								  : (int)(data[start] & 0x1F);
		const bool wanted = codec_id == AV_CODEC_ID_HEVC ? (nal_type == 32 || nal_type == 33 || nal_type == 34)
								 : (nal_type == 7 || nal_type == 8);

		if (wanted) {
			dstr_ncat(out, "\x00\x00\x00\x01", 4);
			dstr_ncat(out, (const char *)data + start, end - start);
			found = true;
		}

		i = end;
	}

	return found;
}

/* Device types worth trying, best first. A codec may not be decodable on every
 * one of them, in which case the next entry is tried. */
static const enum AVHWDeviceType hw_device_priority[] = {
#ifdef _WIN32
	AV_HWDEVICE_TYPE_D3D11VA,
	AV_HWDEVICE_TYPE_DXVA2,
#elif defined(__APPLE__)
	AV_HWDEVICE_TYPE_VIDEOTOOLBOX,
#else
	AV_HWDEVICE_TYPE_VAAPI,
	AV_HWDEVICE_TYPE_VDPAU,
#endif
};

/* Whether this decoder can take a device of the given type, and which pixel
 * format it produces on it. */
static bool decoder_hw_config(const AVCodec *codec, enum AVHWDeviceType type, enum AVPixelFormat *format)
{
	for (int i = 0;; i++) {
		const AVCodecHWConfig *config = avcodec_get_hw_config(codec, i);
		if (!config) {
			return false;
		}

		if ((config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) && config->device_type == type) {
			*format = config->pix_fmt;
			return true;
		}
	}
}

/* Creates the first usable device. It is kept for the whole playback session:
 * creating one is expensive and the bitstream never changes codec while the
 * buffer is running. */
static bool decoder_init_hw(struct replay_buffer_decoder *decoder, const AVCodec *codec)
{
	for (size_t i = 0; i < sizeof(hw_device_priority) / sizeof(hw_device_priority[0]); i++) {
		enum AVPixelFormat format;
		if (!decoder_hw_config(codec, hw_device_priority[i], &format)) {
			continue;
		}
		if (av_hwdevice_ctx_create(&decoder->hw_device, hw_device_priority[i], NULL, NULL, 0) < 0) {
			continue;
		}

		decoder->hw_type = hw_device_priority[i];
		decoder->hw_format = format;
		return true;
	}

	return false;
}

/* Builds and opens one decoder context. Returns NULL when the codec or the
 * requested settings (a hardware device in particular) could not be opened. */
static AVCodecContext *decoder_create_context(obs_encoder_t *encoder, replay_buffer_cache_t *cache,
					      struct replay_buffer_decoder *decoder, const AVCodec *codec,
					      int thread_count, bool hardware)
{
	AVCodecContext *context = avcodec_alloc_context3(codec);
	if (!context) {
		return NULL;
	}

	uint8_t *extra_data = NULL;
	size_t extra_size = 0;
	struct dstr captured = {0};

	if (!obs_encoder_get_extra_data(encoder, &extra_data, &extra_size) || !extra_data || !extra_size) {
		/* The encoder does not expose the parameter sets, so take them from the
		 * oldest keyframe in the buffer: encoders only carry them in the first
		 * keyframe of a session, which is why decoding a later one on its own
		 * produced nothing. */
		const char *codec_name = obs_encoder_get_codec(encoder);
		const enum AVCodecID codec_id = codec_id_from_name(codec_name);
		const bool an_annex_b_stream = codec_id == AV_CODEC_ID_H264 || codec_id == AV_CODEC_ID_HEVC;
		struct encoder_packet first;
		if (an_annex_b_stream && replay_buffer_cache_ref_first_keyframe(cache, &first)) {
			if (append_parameter_sets(codec_id, first.data, first.size, &captured)) {
				extra_data = (uint8_t *)captured.array;
				extra_size = captured.len;
			}
			obs_encoder_packet_release(&first);
		}
	}

	if (extra_data && extra_size) {
		context->extradata = av_mallocz(extra_size + AV_INPUT_BUFFER_PADDING_SIZE);
		if (context->extradata) {
			memcpy(context->extradata, extra_data, extra_size);
			context->extradata_size = (int)extra_size;
			decoder->has_extradata = true;
		}
	}

	dstr_free(&captured);

	const uint32_t width = obs_encoder_get_width(encoder);
	const uint32_t height = obs_encoder_get_height(encoder);
	if (width && height) {
		context->width = (int)width;
		context->height = (int)height;
	}

	/* The review canvas decodes a single keyframe, so a couple of threads keeps
	 * the latency down; playback decodes continuously and needs throughput, so
	 * it passes 0 and lets libavcodec pick the thread count. */
	context->thread_count = thread_count;

	if (hardware) {
		context->hw_device_ctx = av_buffer_ref(decoder->hw_device);
	}

	const int ret = avcodec_open2(context, codec, NULL);
	if (ret < 0) {
		blog(LOG_WARNING, "[replay] failed to open '%s' decoder (%d)",
		     obs_encoder_get_codec(encoder), ret);
		avcodec_free_context(&context);
		return NULL;
	}

	return context;
}

static bool decoder_open(obs_encoder_t *encoder, replay_buffer_cache_t *cache, struct replay_buffer_decoder *decoder,
			 int thread_count, bool hardware)
{
	if (decoder->decoder) {
		return true;
	}
	if (decoder->failed) {
		return false;
	}

	const char *codec_name = obs_encoder_get_codec(encoder);
	const AVCodec *codec = find_decoder_for_codec(codec_name);
	if (!codec) {
		blog(LOG_WARNING, "[replay] no keyframe decoder for codec '%s'", codec_name ? codec_name : "(null)");
		decoder->failed = true;
		return false;
	}

	if (hardware && !decoder->hw_disabled && !decoder->hw_device && !decoder_init_hw(decoder, codec)) {
		/* No device this machine can use; the software decoder takes over. */
		hardware = false;
	}
	const bool use_hardware = hardware && decoder->hw_device;

	AVCodecContext *context =
		decoder_create_context(encoder, cache, decoder, codec, thread_count, use_hardware);
	if (!context && use_hardware) {
		/* The device opened but the decoder refused it; disable hardware so this
		 * retry, and any later reopen, stay in software. */
		av_buffer_unref(&decoder->hw_device);
		decoder->hw_disabled = true;
		context = decoder_create_context(encoder, cache, decoder, codec, thread_count, false);
	}
	if (!context) {
		decoder->failed = true;
		return false;
	}

	decoder->decoder = context;
	blog(LOG_INFO, "[replay] decoder opened: codec '%s', extradata %d bytes, %dx%d, %d threads, %s",
	     codec_name ? codec_name : "(null)", context->extradata_size, context->width, context->height,
	     context->thread_count,
	     context->hw_device_ctx ? av_hwdevice_get_type_name(decoder->hw_type) : "software");
	return true;
}

/* libswscale ignores AVFrame colour metadata in sws_scale(); the coefficients
 * have to be pushed into the context explicitly. The mapping follows the one
 * OBS uses for its own scaler (video-scaler-ffmpeg.c).
 *
 * The common SDR HD case is special: before this preview handled colour at
 * all, libswscale's default coefficients were used, and those are BT.601
 * (SWS_CS_DEFAULT). That look is kept deliberately so existing previews do not
 * shift. It is set explicitly rather than skipped, because the scaler context
 * is reused: skipping would leave whatever the previous source configured
 * (601 full range, BT.2020, ...) in place. Do not "fix" this to ITU709
 * without re-checking the expected preview colours. */
static int scaler_colorspace_for(const AVFrame *frame)
{
	if (frame->color_range != AVCOL_RANGE_JPEG) {
		switch (frame->colorspace) {
		case AVCOL_SPC_UNSPECIFIED:
		case AVCOL_SPC_RESERVED:
		case AVCOL_SPC_BT709:
			return SWS_CS_DEFAULT;
		default:
			break;
		}
	}

	switch (frame->colorspace) {
	case AVCOL_SPC_BT470BG:
	case AVCOL_SPC_SMPTE170M:
		return SWS_CS_ITU601;
	case AVCOL_SPC_SMPTE240M:
		return SWS_CS_SMPTE240M;
	case AVCOL_SPC_FCC:
		return SWS_CS_FCC;
	case AVCOL_SPC_BT2020_NCL:
	case AVCOL_SPC_BT2020_CL:
		return SWS_CS_BT2020;
	case AVCOL_SPC_BT709:
	default:
		return SWS_CS_ITU709;
	}
}

/* The preview target is full-range sRGB, so only the source range varies. */
static int scaler_range_for(const AVFrame *frame)
{
	return frame->color_range == AVCOL_RANGE_JPEG ? 1 : 0;
}

static bool frame_is_hdr(const AVFrame *frame)
{
	return frame->color_trc == AVCOL_TRC_SMPTE2084 || frame->color_trc == AVCOL_TRC_ARIB_STD_B67;
}

static bool decoder_scale_frame(struct replay_buffer_decoder *decoder, const AVFrame *frame, uint8_t **out_rgba,
				uint32_t *out_width, uint32_t *out_height)
{
	const int width = frame->width;
	const int height = frame->height;
	if (width <= 0 || height <= 0) {
		return false;
	}

	if ((size_t)width > (size_t)INT_MAX / 4) {
		return false;
	}
	const size_t row_size = (size_t)width * 4;
	if ((size_t)height > SIZE_MAX / row_size) {
		return false;
	}

	const enum AVPixelFormat format = (enum AVPixelFormat)frame->format;
	const bool scaler_rebuilt = !decoder->scaler_configured || decoder->scaler_width != width ||
				    decoder->scaler_height != height || decoder->scaler_format != format;
	/* sws_getCachedContext() may free the old context when its parameters
	 * change, including when allocating the replacement fails. Store the
	 * return value immediately so a failed rebuild cannot leave a dangling
	 * context for the next frame. */
	decoder->scaler = sws_getCachedContext(decoder->scaler, width, height, format, width, height,
					       AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
	if (!decoder->scaler) {
		decoder->scaler_configured = false;
		return false;
	}

	/* A rebuilt context starts over with libswscale's defaults, so the colour
	 * description has to be applied again even when it did not change. */
	if (scaler_rebuilt) {
		decoder->scaler_width = width;
		decoder->scaler_height = height;
		decoder->scaler_format = format;
		decoder->scaler_configured = true;
		decoder->scaler_colorspace = -1;
		decoder->scaler_range = -1;
	}

	const int colorspace = scaler_colorspace_for(frame);
	const int src_range = scaler_range_for(frame);
	if (decoder->scaler_colorspace != colorspace || decoder->scaler_range != src_range) {
		const int *coefficients = sws_getCoefficients(colorspace);
		if (!coefficients ||
		    sws_setColorspaceDetails(decoder->scaler, coefficients, src_range, coefficients, 1, 0, 1 << 16,
					     1 << 16) < 0) {
			blog(LOG_DEBUG, "[replay] sws_setColorspaceDetails failed; will retry on the next frame");
		} else {
			decoder->scaler_colorspace = colorspace;
			decoder->scaler_range = src_range;
		}
	}

	/* PQ/HLG has no tone mapping here: the frame only gets the BT.2020 matrix
	 * applied before being written as 8-bit sRGB, so HDR material looks darker
	 * and washed out compared to the recording. A faithful conversion needs a
	 * 16-bit pass with a transfer-function mapping, which this preview does not
	 * have. */
	if (!decoder->hdr_reported && frame_is_hdr(frame)) {
		decoder->hdr_reported = true;
		blog(LOG_INFO,
		     "[replay] HDR source (%s) is previewed without tone mapping; colours and brightness will differ from the recording",
		     frame->color_trc == AVCOL_TRC_SMPTE2084 ? "PQ" : "HLG");
	}

	const size_t size = row_size * (size_t)height;
	uint8_t *rgba = bmalloc(size);
	if (!rgba) {
		return false;
	}

	uint8_t *dst_data[4] = {rgba, NULL, NULL, NULL};
	int dst_linesize[4] = {(int)row_size, 0, 0, 0};
	const int scaled = sws_scale(decoder->scaler, (const uint8_t *const *)frame->data, frame->linesize, 0,
				     frame->height, dst_data, dst_linesize);

	if (scaled != height) {
		bfree(rgba);
		return false;
	}

	*out_rgba = rgba;
	*out_width = (uint32_t)width;
	*out_height = (uint32_t)height;
	return true;
}

static bool decoder_decode(replay_buffer_frame_decoder_t *frame_decoder, struct replay_buffer_decoder *decoder,
			   const struct encoder_packet *packets, size_t count, uint64_t request_id, uint8_t **out_rgba,
			   uint32_t *out_width, uint32_t *out_height)
{
	if (!packets || !count) {
		return false;
	}

	if (!packets[0].data || !packets[0].size || packets[0].size > (size_t)INT_MAX) {
		return false;
	}
	if (!decoder_open(frame_decoder->encoder, frame_decoder->cache, decoder, 2, false)) {
		return false;
	}

	AVCodecContext *context = decoder->decoder;

	/* Every request starts from a keyframe, so a clean decoder state is enough;
	 * there is no need to rebuild the decoder for each GOP. */
	avcodec_flush_buffers(context);

	AVFrame *frame = av_frame_alloc();
	AVFrame *last = av_frame_alloc();
	if (!frame || !last) {
		av_frame_free(&frame);
		av_frame_free(&last);
		return false;
	}

	bool have_last = false;

	for (size_t i = 0; i < count; i++) {
		if (!packets[i].data || !packets[i].size || packets[i].size > (size_t)INT_MAX) {
			break;
		}

		AVPacket *av_packet = av_packet_alloc();
		if (!av_packet) {
			break;
		}

		if (av_new_packet(av_packet, (int)packets[i].size) < 0) {
			av_packet_free(&av_packet);
			break;
		}

		memcpy(av_packet->data, packets[i].data, packets[i].size);
		av_packet->pts = packets[i].pts;
		av_packet->dts = packets[i].dts;
		/* Without the flag a decoder that was just flushed may drop the packet
		 * instead of starting a new GOP (HEVC in particular). */
		if (packets[i].keyframe) {
			av_packet->flags |= AV_PKT_FLAG_KEY;
		}

		const int send_ret = avcodec_send_packet(context, av_packet);
		av_packet_free(&av_packet);

		if (send_ret < 0) {
			decoder_report_failure(decoder, send_ret);
			continue;
		}

		for (;;) {
			const int ret = avcodec_receive_frame(context, frame);
			if (ret == 0) {
				av_frame_unref(last);
				av_frame_move_ref(last, frame);
				have_last = true;
				break;
			}
			if (ret == AVERROR(EAGAIN)) {
				break;
			}
			decoder_report_failure(decoder, ret);
			break;
		}

		if (have_last) {
			break;
		}

		/* A newer request makes the rest pointless; drop the work instead of
		 * finishing a picture nobody will see. */
		if ((i & 15) == 0) {
			pthread_mutex_lock(&frame_decoder->mutex);
			const bool superseded = !frame_decoder->stopping && frame_decoder->latest_id != request_id;
			pthread_mutex_unlock(&frame_decoder->mutex);
			if (superseded) {
				break;
			}
		}
	}

	if (!have_last) {
		/* Drain: some streams only output the first frame once the decoder is
		 * told there is no more input. */
		avcodec_send_packet(context, NULL);

		for (;;) {
			const int ret = avcodec_receive_frame(context, frame);
			if (ret == 0) {
				av_frame_unref(last);
				av_frame_move_ref(last, frame);
				have_last = true;
			}
			break;
		}
	}

	av_frame_free(&frame);

	if (!have_last) {
		av_frame_free(&last);
		/* Some encoders only expose extradata after the first packet. If it
		 * was missing, allow the next keyframe to reopen the decoder with the
		 * now-available extradata. */
		if (!decoder->has_extradata) {
			avcodec_free_context(&decoder->decoder);
		}
		return false;
	}

	const bool scaled = decoder_scale_frame(decoder, last, out_rgba, out_width, out_height);
	av_frame_free(&last);
	return scaled;
}
static void frame_process(replay_buffer_frame_decoder_t *frame_decoder, int64_t time_usec, uint64_t request_id)
{
	uint8_t *rgba = NULL;
	uint32_t width = 0;
	uint32_t height = 0;
	bool decoded = false;

	/* Resolve the keyframe by time: the cache maps the timestamp to the GOP that
	 * covers it and hands back that packet's absolute index, so the packets that
	 * follow can be walked without any sequence bookkeeping. */
	/* A keyframe plus a few following video packets: a lone keyframe may not
	 * decode when the encoder emits B-frames and an open GOP, and the review
	 * canvas shows a representative frame for the GOP rather than an exact
	 * seek. Keep the walk short so a fast drag stays responsive. */
	struct encoder_packet packets[33];
	size_t count = 0;

	uint64_t keyframe_index = 0;
	struct encoder_packet keyframe;
	if (replay_buffer_cache_ref_keyframe_at(frame_decoder->cache, time_usec, &keyframe_index, &keyframe)) {
		packets[count++] = keyframe;

		/* A lone keyframe may not decode when the encoder emits B-frames and an
		 * open GOP, so take a few video packets after it and keep the first
		 * picture that comes out. */
		const size_t max_packets = sizeof(packets) / sizeof(packets[0]);
		/* Bound the scan itself, not just the number of video packets collected:
		 * a long run of interleaved audio packets must not delay a newer scrub
		 * request on the single preview-decoder thread. */
		const uint64_t max_scan_packets = 32;
		for (uint64_t scanned = 0; scanned < max_scan_packets && count < max_packets; scanned++) {
			struct encoder_packet packet;
			if (!replay_buffer_cache_ref_packet_at(frame_decoder->cache, keyframe_index + 1 + scanned,
						       &packet)) {
				break;
			}
			if (packet.type != OBS_ENCODER_VIDEO) {
				obs_encoder_packet_release(&packet);
				continue;
			}
			packets[count++] = packet;
			if (count >= 9) {
				break;
			}
		}
	}

	if (count) {
		decoded = decoder_decode(frame_decoder, &frame_decoder->decoder, packets, count, request_id, &rgba,
					 &width, &height);
		for (size_t i = 0; i < count; i++) {
			obs_encoder_packet_release(&packets[i]);
		}
	}

	pthread_mutex_lock(&frame_decoder->mutex);
	/* A newer request may have arrived while this frame was decoding; drop the
	 * stale result instead of publishing it to the UI. */
	if (!frame_decoder->stopping && request_id == frame_decoder->latest_id) {
		bfree(frame_decoder->rgba);
		frame_decoder->rgba = decoded ? rgba : NULL;
		frame_decoder->width = decoded ? width : 0;
		frame_decoder->height = decoded ? height : 0;
		frame_decoder->size = decoded ? (size_t)width * 4 * (size_t)height : 0;
		frame_decoder->result_id = request_id;
		frame_decoder->result_failed = !decoded;
		frame_decoder->has_result = true;
		rgba = NULL;
	}
	pthread_mutex_unlock(&frame_decoder->mutex);

	if (rgba) {
		bfree(rgba);
	}
}

static void *frame_thread(void *param)
{
	replay_buffer_frame_decoder_t *frame_decoder = param;

	/* Kept within 15 bytes: Linux truncates thread names past that. */
	os_set_thread_name("replaybuf:frame");
	decoder_thread_set_low_priority();

	for (;;) {
		pthread_mutex_lock(&frame_decoder->mutex);

		while (!frame_decoder->stopping && !frame_decoder->has_request) {
			pthread_cond_wait(&frame_decoder->cond, &frame_decoder->mutex);
		}

		if (frame_decoder->stopping) {
			pthread_mutex_unlock(&frame_decoder->mutex);
			break;
		}

		const int64_t time_usec = frame_decoder->request_time_usec;
		const uint64_t request_id = frame_decoder->request_id;
		frame_decoder->has_request = false;
		pthread_mutex_unlock(&frame_decoder->mutex);

		frame_process(frame_decoder, time_usec, request_id);
	}

	return NULL;
}

bool replay_buffer_frame_decoder_request(replay_buffer_frame_decoder_t *frame_decoder, int64_t time_usec,
					 uint64_t request_id)
{
	if (!frame_decoder || request_id == 0) {
		return false;
	}

	bool accepted = false;
	pthread_mutex_lock(&frame_decoder->mutex);

	if (!frame_decoder->stopping) {
		/* Keep only the newest request in the slot. */
		frame_decoder->request_time_usec = time_usec;
		frame_decoder->request_id = request_id;
		frame_decoder->latest_id = request_id;
		frame_decoder->has_request = true;

		/* The previous result belongs to an older interaction and is no longer
		 * useful; release it early to keep at most one frame. */
		if (frame_decoder->has_result && frame_decoder->result_id != request_id) {
			bfree(frame_decoder->rgba);
			frame_decoder->rgba = NULL;
			frame_decoder->has_result = false;
		}

		accepted = true;
		pthread_cond_signal(&frame_decoder->cond);
	}

	pthread_mutex_unlock(&frame_decoder->mutex);
	return accepted;
}

bool replay_buffer_frame_decoder_copy(replay_buffer_frame_decoder_t *frame_decoder, uint64_t request_id, uint8_t *dst,
				      size_t capacity, int *status, uint32_t *width, uint32_t *height, size_t *size)
{
	if (!frame_decoder || !status || !width || !height || !size) {
		return false;
	}

	*status = REPLAY_FRAME_PENDING;
	*width = 0;
	*height = 0;
	*size = 0;

	pthread_mutex_lock(&frame_decoder->mutex);

	if (frame_decoder->has_result && frame_decoder->result_id == request_id) {
		if (frame_decoder->result_failed) {
			*status = REPLAY_FRAME_FAILED;
		} else {
			*status = REPLAY_FRAME_READY;
			*width = frame_decoder->width;
			*height = frame_decoder->height;
			*size = frame_decoder->size;

			if (dst) {
				if (capacity >= frame_decoder->size) {
					memcpy(dst, frame_decoder->rgba, frame_decoder->size);
				} else {
					*status = REPLAY_FRAME_FAILED;
				}
			}
		}
	}

	pthread_mutex_unlock(&frame_decoder->mutex);
	return true;
}

static void replay_buffer_frame_decoder_free_decoder(struct replay_buffer_decoder *decoder)
{
	if (decoder->decoder) {
		avcodec_free_context(&decoder->decoder);
	}
	if (decoder->hw_device) {
		av_buffer_unref(&decoder->hw_device);
	}
	if (decoder->scaler) {
		sws_freeContext(decoder->scaler);
	}
}

replay_buffer_frame_decoder_t *replay_buffer_frame_decoder_create(obs_encoder_t *video_encoder,
								  replay_buffer_cache_t *cache)
{
	if (!video_encoder || !cache) {
		return NULL;
	}

	const char *codec_name = obs_encoder_get_codec(video_encoder);
	if (!find_decoder_for_codec(codec_name)) {
		blog(LOG_WARNING, "[replay] decoder for codec '%s' is not available",
		     codec_name ? codec_name : "(null)");
		return NULL;
	}

	replay_buffer_frame_decoder_t *frame_decoder = bzalloc(sizeof(*frame_decoder));
	if (!frame_decoder) {
		return NULL;
	}

	frame_decoder->encoder = obs_encoder_get_ref(video_encoder);
	if (!frame_decoder->encoder) {
		bfree(frame_decoder);
		return NULL;
	}

	frame_decoder->cache = cache;

	if (pthread_mutex_init(&frame_decoder->mutex, NULL) != 0) {
		goto fail_encoder;
	}
	if (pthread_cond_init(&frame_decoder->cond, NULL) != 0) {
		goto fail_mutex;
	}

	if (pthread_create(&frame_decoder->thread, NULL, frame_thread, frame_decoder) != 0) {
		goto fail_cond;
	}

	frame_decoder->thread_started = true;
	return frame_decoder;

fail_cond:
	pthread_cond_destroy(&frame_decoder->cond);
fail_mutex:
	pthread_mutex_destroy(&frame_decoder->mutex);
fail_encoder:
	obs_encoder_release(frame_decoder->encoder);
	bfree(frame_decoder);
	return NULL;
}

void replay_buffer_frame_decoder_destroy(replay_buffer_frame_decoder_t *frame_decoder)
{
	if (!frame_decoder) {
		return;
	}

	pthread_mutex_lock(&frame_decoder->mutex);
	frame_decoder->stopping = true;
	frame_decoder->has_request = false;
	pthread_cond_broadcast(&frame_decoder->cond);
	pthread_mutex_unlock(&frame_decoder->mutex);

	if (frame_decoder->thread_started) {
		pthread_join(frame_decoder->thread, NULL);
	}

	replay_buffer_frame_decoder_free_decoder(&frame_decoder->decoder);

	if (frame_decoder->rgba) {
		bfree(frame_decoder->rgba);
	}

	pthread_cond_destroy(&frame_decoder->cond);
	pthread_mutex_destroy(&frame_decoder->mutex);
	obs_encoder_release(frame_decoder->encoder);
	bfree(frame_decoder);
}

/* ------------------------------------------------------------------------- */
/* Sequential playback                                                       */
/* ------------------------------------------------------------------------- */

/* Frames decoded ahead of the UI. A short queue absorbs decode jitter without
 * letting the player run far past the position the panel is showing. */
#define REPLAY_PLAYER_QUEUE_MAX 6
/* Pin updates take the cache lock and may trim, so only advance the pin every
 * this many microseconds of playback. */
#define REPLAY_PLAYER_PIN_STEP_USEC 100000
/* When the requested rate outruns what the decoder can produce, the worker
 * keeps decoding every frame and lets the effective rate fall below the one
 * requested, which looks like continuous fast-forward. Only when the decoded
 * position falls this far behind the moment that is due does it jump ahead to
 * a keyframe near that moment, cutting out a stretch of video. Keeping the
 * threshold large makes that cut a last resort rather than something that
 * happens every few hundred milliseconds. */
#define REPLAY_PLAYER_SKIP_LAG_USEC 5000000
#define REPLAY_PLAYER_SKIP_INTERVAL_NS 100000000LL

struct replay_player_frame {
	uint8_t *rgba;
	uint32_t width;
	uint32_t height;
	size_t size;
	int64_t dts_usec;
};

struct replay_buffer_player {
	obs_encoder_t *encoder;
	replay_buffer_cache_t *cache;

	pthread_t thread;
	bool thread_started;
	pthread_mutex_t mutex;
	pthread_cond_t cond;

	/* Shared with the UI thread. */
	bool stopping;
	bool paused;
	bool seek_pending;
	int64_t seek_time_usec;
	/* The moment the panel wants on screen, in the same clock as the decoded
	 * timestamps. INT64_MIN until the panel makes its first query. */
	int64_t playback_target_usec;
	bool at_end;
	struct replay_player_frame queue[REPLAY_PLAYER_QUEUE_MAX];
	size_t queue_head;
	size_t queue_count;

	/* Worker only. */
	struct replay_buffer_decoder decoder;
	uint64_t cursor;
	bool have_cursor;
	/* Presentation timestamps are shifted by this amount to share the dts
	 * clock of the cache, so the panel can compare them with its timeline. */
	int64_t display_offset_usec;
	int64_t skip_before_usec;
	int64_t last_dts_usec;
	int64_t pin_progress_usec;
	uint64_t last_skip_ns;
};

/* Converts a PTS in the encoder timebase to microseconds. Returns INT64_MIN
 * when the timestamp is not usable. */
static int64_t player_pts_to_usec(int64_t pts, int32_t timebase_num, int32_t timebase_den)
{
	if (pts == AV_NOPTS_VALUE || timebase_num <= 0 || timebase_den <= 0) {
		return INT64_MIN;
	}

	return (int64_t)((double)pts * (double)timebase_num * 1000000.0 / (double)timebase_den);
}

static void player_clear_queue_locked(replay_buffer_player_t *player)
{
	while (player->queue_count > 0) {
		struct replay_player_frame *frame = &player->queue[player->queue_head];
		bfree(frame->rgba);
		frame->rgba = NULL;
		player->queue_head = (player->queue_head + 1) % REPLAY_PLAYER_QUEUE_MAX;
		player->queue_count--;
	}
	player->queue_head = 0;
}

static void player_mark_at_end(replay_buffer_player_t *player)
{
	pthread_mutex_lock(&player->mutex);
	if (!player->seek_pending) {
		player->at_end = true;
		replay_buffer_cache_clear_playback_pin(player->cache);
	}
	pthread_mutex_unlock(&player->mutex);
}

/* A hardware decoder that has been disabled must restart from a keyframe.
 * Reopening a software decoder on the next inter-frame packet cannot recover
 * the reference pictures that were decoded by the failed hardware context. */
static void player_restart_after_hardware_failure(replay_buffer_player_t *player, int64_t dts_usec)
{
	if (!player->decoder.hw_disabled || player->decoder.decoder || dts_usec == INT64_MIN) {
		return;
	}

	pthread_mutex_lock(&player->mutex);
	if (!player->stopping && !player->paused && !player->seek_pending) {
		player->seek_time_usec = dts_usec;
		player->seek_pending = true;
		pthread_cond_broadcast(&player->cond);
	}
	pthread_mutex_unlock(&player->mutex);
}

/* Resets decoding to the keyframe covering start_usec. Runs on the worker. */
static void player_begin(replay_buffer_player_t *player, int64_t start_usec)
{
	player->display_offset_usec = 0;
	player->skip_before_usec = start_usec;
	player->last_dts_usec = start_usec;
	player->pin_progress_usec = start_usec;
	player->last_skip_ns = 0;
	player->have_cursor = false;

	if (player->decoder.decoder) {
		avcodec_flush_buffers(player->decoder.decoder);
	}
	player->decoder.failures = 0;

	pthread_mutex_lock(&player->mutex);
	if (player->stopping || player->paused || player->seek_pending) {
		/* The player was stopped or superseded while this seek was queued; do
		 * not take a pin for an abandoned start. */
		pthread_mutex_unlock(&player->mutex);
		return;
	}
	player_clear_queue_locked(player);
	player->at_end = false;
	pthread_mutex_unlock(&player->mutex);

	struct replay_buffer_keyframe_info info;
	/* Resolve the covering GOP and pin it atomically. Separate ordinal lookup,
	 * info lookup and pin calls can race a front-GOP eviction on the encoder
	 * thread, causing the ordinal to refer to a different keyframe. */
	pthread_mutex_lock(&player->mutex);
	if (player->stopping || player->paused || player->seek_pending) {
		pthread_mutex_unlock(&player->mutex);
		return;
	}
	const bool found = replay_buffer_cache_pin_playback_keyframe(player->cache, start_usec, &info);
	pthread_mutex_unlock(&player->mutex);
	if (!found) {
		player_mark_at_end(player);
		return;
	}

	uint64_t index = 0;
	struct encoder_packet keyframe;
	if (!replay_buffer_cache_ref_keyframe_at(player->cache, info.dts_usec, &index, &keyframe)) {
		player_mark_at_end(player);
		return;
	}

	const int64_t pts_usec = player_pts_to_usec(keyframe.pts, keyframe.timebase_num, keyframe.timebase_den);
	if (pts_usec != INT64_MIN) {
		/* Align presentation time with the dts clock the cache and the
		 * timeline speak: a frame's pts can sit ahead of its dts by the codec
		 * reorder delay. */
		player->display_offset_usec = pts_usec - keyframe.dts_usec;
	}

	player->cursor = index;
	player->have_cursor = true;
	obs_encoder_packet_release(&keyframe);
}

/* Queues one decoded frame; takes ownership of rgba. Drops it when the player
 * was paused or stopped meanwhile. */
static void player_queue_frame(replay_buffer_player_t *player, uint8_t *rgba, uint32_t width, uint32_t height,
			       size_t size, int64_t dts_usec)
{
	bool queued = false;

	pthread_mutex_lock(&player->mutex);
	if (!player->stopping && !player->paused && !player->seek_pending &&
	    player->queue_count < REPLAY_PLAYER_QUEUE_MAX) {
		struct replay_player_frame *frame =
			&player->queue[(player->queue_head + player->queue_count) % REPLAY_PLAYER_QUEUE_MAX];
		frame->rgba = rgba;
		frame->width = width;
		frame->height = height;
		frame->size = size;
		frame->dts_usec = dts_usec;
		player->queue_count++;
		queued = true;
	}
	pthread_mutex_unlock(&player->mutex);

	if (!queued) {
		bfree(rgba);
	}
}

static void player_update_pin(replay_buffer_player_t *player, int64_t dts_usec)
{
	pthread_mutex_lock(&player->mutex);
	if (!player->stopping && !player->paused && !player->seek_pending &&
	    dts_usec > player->pin_progress_usec + REPLAY_PLAYER_PIN_STEP_USEC) {
		player->pin_progress_usec = dts_usec;
		replay_buffer_cache_set_playback_pin_progress(player->cache, dts_usec);
	}
	pthread_mutex_unlock(&player->mutex);
}

/* True when the decoded position has fallen far enough behind the moment the
 * panel wants that the remaining packets cannot be decoded in time. */
static bool player_skip_due(replay_buffer_player_t *player, int64_t target_usec)
{
	if (target_usec == INT64_MIN || !player->have_cursor) {
		return false;
	}
	if (target_usec - player->last_dts_usec <= REPLAY_PLAYER_SKIP_LAG_USEC) {
		return false;
	}
	if (player->last_skip_ns && os_gettime_ns() - player->last_skip_ns < REPLAY_PLAYER_SKIP_INTERVAL_NS) {
		return false;
	}
	return true;
}

/* Abandons the undecoded packets before target_usec and resumes decoding at the
 * last keyframe before it, so a rate faster than the decoder can produce still
 * tracks the wall clock. Only a keyframe that is actually due is used, and only
 * one ahead of the frame decoded last: playback never holds for a future frame
 * and never appears to rewind. The queued frames are kept; they are all older
 * than the new position and the panel drops them as they are behind its target. */
static void player_skip_ahead(replay_buffer_player_t *player, int64_t target_usec)
{
	/* Stamped even when the jump is not taken, so a run of packets that cannot
	 * be skipped does not repeat the timeline lookup on every decode. */
	player->last_skip_ns = os_gettime_ns();

	struct replay_buffer_keyframe_info info;
	if (!replay_buffer_cache_get_prev_keyframe_info(player->cache, target_usec, &info)) {
		return;
	}
	if (info.dts_usec <= player->last_dts_usec || info.dts_usec > target_usec) {
		/* The packets between here and the target are already being decoded
		 * faster than a jump of one GOP would help; carry on in order. */
		return;
	}

	/* The absolute packet index remains meaningful if older GOPs roll out
	 * between the lookup and this reference. The active playback pin protects
	 * this future GOP; stop may clear it, in which case the reference fails. */
	struct encoder_packet keyframe;
	if (!replay_buffer_cache_ref_packet_at(player->cache, info.packet_index, &keyframe)) {
		return;
	}
	const uint64_t index = info.packet_index;

	/* A new GOP may not carry a usable PTS. Never reuse the previous GOP's
	 * presentation offset when that happens. */
	player->display_offset_usec = 0;
	const int64_t pts_usec = player_pts_to_usec(keyframe.pts, keyframe.timebase_num, keyframe.timebase_den);
	if (pts_usec != INT64_MIN) {
		player->display_offset_usec = pts_usec - keyframe.dts_usec;
	}
	obs_encoder_packet_release(&keyframe);

	if (player->decoder.decoder) {
		avcodec_flush_buffers(player->decoder.decoder);
	}

	player->cursor = index;
	player->have_cursor = true;
	player->skip_before_usec = info.dts_usec;
	player->last_dts_usec = info.dts_usec;
	player->pin_progress_usec = info.dts_usec;

	/* Moved under the lock stop() clears the pin with, so a stop that wins the
	 * race cannot leave the cache pinned by this jump. */
	pthread_mutex_lock(&player->mutex);
	if (!player->stopping && !player->paused && !player->seek_pending) {
		replay_buffer_cache_set_playback_pin(player->cache, info.dts_usec);
	}
	pthread_mutex_unlock(&player->mutex);
}

/* Decodes one buffered packet. Returns false when there was nothing to do (end
 * of the buffer or a missing packet). */
static bool player_decode_one(replay_buffer_player_t *player)
{
	if (!player->have_cursor) {
		return false;
	}

	uint64_t first = 0;
	uint64_t next = 0;
	replay_buffer_cache_get_packet_range(player->cache, &first, &next);

	if (player->cursor < first || player->cursor >= next) {
		player_mark_at_end(player);
		return false;
	}

	struct encoder_packet packet;
	if (!replay_buffer_cache_ref_packet_at(player->cache, player->cursor, &packet)) {
		player_mark_at_end(player);
		return false;
	}
	if (packet.type != OBS_ENCODER_VIDEO || !packet.data || !packet.size ||
	    packet.size > (size_t)INT_MAX) {
		player->cursor++;
		obs_encoder_packet_release(&packet);
		return true;
	}

	if (!decoder_open(player->encoder, player->cache, &player->decoder, 0, true)) {
		obs_encoder_packet_release(&packet);
		player_mark_at_end(player);
		return false;
	}

	AVCodecContext *context = player->decoder.decoder;

	AVPacket *av_packet = av_packet_alloc();
	if (!av_packet) {
		obs_encoder_packet_release(&packet);
		return false;
	}
	if (av_new_packet(av_packet, (int)packet.size) < 0) {
		av_packet_free(&av_packet);
		obs_encoder_packet_release(&packet);
		return false;
	}

	memcpy(av_packet->data, packet.data, packet.size);
	AVFrame *frame = av_frame_alloc();
	if (!frame) {
		av_packet_free(&av_packet);
		obs_encoder_packet_release(&packet);
		return false;
	}
	/* Keep the cursor on this packet if packet or frame allocation fails so
	 * the worker can retry instead of silently skipping compressed input. */
	player->cursor++;
	av_packet->pts = packet.pts;
	av_packet->dts = packet.dts;
	if (packet.keyframe) {
		av_packet->flags |= AV_PKT_FLAG_KEY;
	}

	const int32_t timebase_num = packet.timebase_num;
	const int32_t timebase_den = packet.timebase_den;
	int64_t packet_dts_usec = packet.dts_usec;
	if (packet_dts_usec == INT64_MIN) {
		packet_dts_usec = player->last_dts_usec;
	}

	const int send_ret = avcodec_send_packet(context, av_packet);
	av_packet_free(&av_packet);

	obs_encoder_packet_release(&packet);

	if (send_ret < 0) {
		decoder_report_failure(&player->decoder, send_ret);
		player_restart_after_hardware_failure(player, packet_dts_usec);
		return true;
	}

	for (;;) {
		pthread_mutex_lock(&player->mutex);
		while (!player->stopping && !player->paused && !player->seek_pending &&
		       player->queue_count >= REPLAY_PLAYER_QUEUE_MAX) {
			/* Drain this packet's delayed output before sending another one.
			 * Otherwise send_packet() can return EAGAIN and the next input
			 * packet would be lost while the decoder still has frames queued. */
			pthread_cond_wait(&player->cond, &player->mutex);
		}
		const bool active = !player->stopping && !player->paused && !player->seek_pending;
		pthread_mutex_unlock(&player->mutex);
		if (!active) {
			break;
		}

		const int ret = avcodec_receive_frame(context, frame);
		if (ret == AVERROR(EAGAIN)) {
			break;
		}
		if (ret < 0) {
			decoder_report_failure(&player->decoder, ret);
			player_restart_after_hardware_failure(player, packet_dts_usec);
			break;
		}

		int64_t pts = frame->best_effort_timestamp;
		if (pts == AV_NOPTS_VALUE) {
			pts = frame->pts;
		}
		int64_t dts_usec = player_pts_to_usec(pts, timebase_num, timebase_den);
		if (dts_usec == INT64_MIN) {
			dts_usec = player->last_dts_usec;
		} else {
			dts_usec -= player->display_offset_usec;
		}

		if (dts_usec < player->skip_before_usec) {
			av_frame_unref(frame);
			continue;
		}

		if (player->decoder.hw_device && frame->format == player->decoder.hw_format) {
			/* The scaler works on system memory, so pull the picture off the
			 * device once; the copy is still far cheaper than decoding the
			 * whole stream on the CPU. */
			AVFrame *sw_frame = av_frame_alloc();
			if (!sw_frame) {
				av_frame_unref(frame);
				continue;
			}

			const int transfer_ret = av_hwframe_transfer_data(sw_frame, frame, 0);
			if (transfer_ret < 0) {
				av_frame_free(&sw_frame);
				av_frame_unref(frame);
				decoder_report_failure(&player->decoder, transfer_ret);
				player_restart_after_hardware_failure(player, packet_dts_usec);
				break;
			}
			if (av_frame_copy_props(sw_frame, frame) < 0) {
				av_frame_free(&sw_frame);
				av_frame_unref(frame);
				continue;
			}
			av_frame_unref(frame);
			av_frame_move_ref(frame, sw_frame);
			av_frame_free(&sw_frame);
		}

		uint8_t *rgba = NULL;
		uint32_t width = 0;
		uint32_t height = 0;
		if (decoder_scale_frame(&player->decoder, frame, &rgba, &width, &height)) {
			const size_t size = (size_t)width * 4 * (size_t)height;
			player_queue_frame(player, rgba, width, height, size, dts_usec);
			player->last_dts_usec = dts_usec;
			player_update_pin(player, dts_usec);
		}

		av_frame_unref(frame);
	}

	av_frame_free(&frame);
	return true;
}

static void *player_thread(void *param)
{
	replay_buffer_player_t *player = param;

	/* Kept within 15 bytes: Linux truncates thread names past that. */
	os_set_thread_name("replaybuf:play");
	decoder_thread_set_low_priority();

	for (;;) {
		pthread_mutex_lock(&player->mutex);

		while (!player->stopping && (player->paused || player->queue_count >= REPLAY_PLAYER_QUEUE_MAX)) {
			pthread_cond_wait(&player->cond, &player->mutex);
		}

		if (player->stopping) {
			pthread_mutex_unlock(&player->mutex);
			break;
		}

		const bool seek = player->seek_pending;
		const int64_t seek_time_usec = player->seek_time_usec;
		const int64_t target_usec = player->playback_target_usec;
		player->seek_pending = false;
		pthread_mutex_unlock(&player->mutex);

		if (seek) {
			player_begin(player, seek_time_usec);
			continue;
		}

		if (player_skip_due(player, target_usec)) {
			player_skip_ahead(player, target_usec);
		}

		if (!player_decode_one(player)) {
			/* Nothing buffered ahead of the cursor (yet); wait a little
			 * instead of spinning. Playback stops when the panel sees
			 * REPLAY_PLAYBACK_END and has shown the last frame. */
			os_sleep_ms(4);
		}
	}

	return NULL;
}

replay_buffer_player_t *replay_buffer_player_create(obs_encoder_t *video_encoder, replay_buffer_cache_t *cache)
{
	if (!video_encoder || !cache) {
		return NULL;
	}

	const char *codec_name = obs_encoder_get_codec(video_encoder);
	if (!find_decoder_for_codec(codec_name)) {
		blog(LOG_WARNING, "[replay] playback decoder for codec '%s' is not available",
		     codec_name ? codec_name : "(null)");
		return NULL;
	}

	replay_buffer_player_t *player = bzalloc(sizeof(*player));
	if (!player) {
		return NULL;
	}

	player->encoder = obs_encoder_get_ref(video_encoder);
	if (!player->encoder) {
		bfree(player);
		return NULL;
	}

	player->cache = cache;
	player->paused = true;
	player->at_end = true;
	player->playback_target_usec = INT64_MIN;

	if (pthread_mutex_init(&player->mutex, NULL) != 0) {
		goto fail_encoder;
	}
	if (pthread_cond_init(&player->cond, NULL) != 0) {
		goto fail_mutex;
	}
	if (pthread_create(&player->thread, NULL, player_thread, player) != 0) {
		goto fail_cond;
	}

	player->thread_started = true;
	return player;

fail_cond:
	pthread_cond_destroy(&player->cond);
fail_mutex:
	pthread_mutex_destroy(&player->mutex);
fail_encoder:
	obs_encoder_release(player->encoder);
	bfree(player);
	return NULL;
}

bool replay_buffer_player_start(replay_buffer_player_t *player, int64_t start_usec)
{
	if (!player) {
		return false;
	}

	bool accepted = false;
	pthread_mutex_lock(&player->mutex);
	if (!player->stopping) {
		/* Discard frames from the old position immediately. Otherwise a full
		 * queue keeps the worker asleep before it can consume seek_pending. */
		player_clear_queue_locked(player);
		player->paused = false;
		player->seek_pending = true;
		player->seek_time_usec = start_usec;
		player->at_end = false;
		accepted = true;
		pthread_cond_broadcast(&player->cond);
	}
	pthread_mutex_unlock(&player->mutex);

	return accepted;
}

void replay_buffer_player_stop(replay_buffer_player_t *player)
{
	if (!player) {
		return;
	}

	pthread_mutex_lock(&player->mutex);
	player->paused = true;
	player->seek_pending = false;
	player->playback_target_usec = INT64_MIN;
	player_clear_queue_locked(player);
	player->at_end = true;
	/* Released under the same lock the seek takes its pin with, so a seek that
	 * lost the race cannot leave the cache pinned afterwards. */
	replay_buffer_cache_clear_playback_pin(player->cache);
	pthread_cond_broadcast(&player->cond);
	pthread_mutex_unlock(&player->mutex);
}

int replay_buffer_player_next_frame(replay_buffer_player_t *player, uint8_t *dst, size_t capacity,
				    int64_t target_usec, uint32_t *width, uint32_t *height, size_t *size,
				    int64_t *dts_usec)
{
	if (!player || !width || !height || !size || !dts_usec) {
		return REPLAY_PLAYBACK_FAILED;
	}

	*width = 0;
	*height = 0;
	*size = 0;
	*dts_usec = 0;

	int status = REPLAY_PLAYBACK_PENDING;

	pthread_mutex_lock(&player->mutex);
	player->playback_target_usec = target_usec;

	/* Playback follows the wall clock, so above real time several frames become
	 * due between two ticks. Only the newest of them can still be shown; copying
	 * the others at full resolution is what makes fast-forward stutter and fall
	 * behind. Keep the newest due frame and discard the ones before it. */
	while (player->queue_count > 1 && target_usec != INT64_MIN) {
		const size_t next_slot = (player->queue_head + 1) % REPLAY_PLAYER_QUEUE_MAX;
		if (player->queue[next_slot].dts_usec > target_usec)
			break;

		struct replay_player_frame *stale = &player->queue[player->queue_head];
		bfree(stale->rgba);
		stale->rgba = NULL;
		player->queue_head = next_slot;
		player->queue_count--;
	}

	if (player->queue_count > 0) {
		struct replay_player_frame *frame = &player->queue[player->queue_head];
		*width = frame->width;
		*height = frame->height;
		*size = frame->size;
		*dts_usec = frame->dts_usec;
		status = REPLAY_PLAYBACK_READY;

		if (dst) {
			if (capacity >= frame->size) {
				memcpy(dst, frame->rgba, frame->size);
				bfree(frame->rgba);
				frame->rgba = NULL;
				player->queue_head = (player->queue_head + 1) % REPLAY_PLAYER_QUEUE_MAX;
				player->queue_count--;
				pthread_cond_broadcast(&player->cond);
			} else {
				status = REPLAY_PLAYBACK_FAILED;
			}
		}
	} else if (player->at_end) {
		status = REPLAY_PLAYBACK_END;
	}

	pthread_mutex_unlock(&player->mutex);
	return status;
}

void replay_buffer_player_destroy(replay_buffer_player_t *player)
{
	if (!player) {
		return;
	}

	pthread_mutex_lock(&player->mutex);
	player->stopping = true;
	player_clear_queue_locked(player);
	pthread_cond_broadcast(&player->cond);
	pthread_mutex_unlock(&player->mutex);

	if (player->thread_started) {
		pthread_join(player->thread, NULL);
	}

	replay_buffer_cache_clear_playback_pin(player->cache);
	replay_buffer_frame_decoder_free_decoder(&player->decoder);
	pthread_cond_destroy(&player->cond);
	pthread_mutex_destroy(&player->mutex);
	obs_encoder_release(player->encoder);
	bfree(player);
}

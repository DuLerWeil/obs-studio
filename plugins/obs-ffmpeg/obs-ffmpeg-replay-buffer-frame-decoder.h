#pragma once

#include "obs-ffmpeg-replay-buffer.h"

#include <obs-replay-interface.h>

typedef struct replay_buffer_frame_decoder replay_buffer_frame_decoder_t;

/* Starts a low-priority worker that decodes replay buffer keyframes into
 * full-resolution RGBA frames for the review canvas. Returns NULL when the codec
 * is unsupported or no decoder is available; the replay buffer keeps working
 * without frame preview in that case. */
replay_buffer_frame_decoder_t *replay_buffer_frame_decoder_create(obs_encoder_t *video_encoder,
								  replay_buffer_cache_t *cache);

/* Stops and joins the worker, then releases the decoder. Safe to call with
 * NULL. */
void replay_buffer_frame_decoder_destroy(replay_buffer_frame_decoder_t *frame_decoder);

/* Queues a full-resolution decode of the keyframe closest to time_usec. The
 * worker keeps only the newest request: a later request_id supersedes an older
 * one and the older result is discarded. request_id must be non-zero. Returns
 * false when the worker is stopping. */
bool replay_buffer_frame_decoder_request(replay_buffer_frame_decoder_t *frame_decoder, int64_t time_usec,
					 uint64_t request_id);

/* Queries or copies the result of request_id. status is one of
 * REPLAY_FRAME_PENDING/READY/FAILED. With dst == NULL and capacity == 0
 * only the dimensions and size are reported. A ready result is kept until the
 * next result is published or the decoder is destroyed. */
bool replay_buffer_frame_decoder_copy(replay_buffer_frame_decoder_t *frame_decoder, uint64_t request_id, uint8_t *dst,
				      size_t capacity, int *status, uint32_t *width, uint32_t *height, size_t *size);

typedef struct replay_buffer_player replay_buffer_player_t;

/* Sequential playback of the buffered packets. Unlike the preview decoder this
 * keeps the decoder state between frames and decodes every packet once, so it
 * can produce a continuous stream of RGBA frames. Video only: the replay panel
 * plays muted. The player also pins the cache from the start position, so the
 * frames it has not reached yet survive the rolling window. */
replay_buffer_player_t *replay_buffer_player_create(obs_encoder_t *video_encoder, replay_buffer_cache_t *cache);
void replay_buffer_player_destroy(replay_buffer_player_t *player);

/* Seeks back to the keyframe covering start_usec and starts (or resumes)
 * filling the frame queue. Returns false when the player is shutting down. */
bool replay_buffer_player_start(replay_buffer_player_t *player, int64_t start_usec);

/* Pauses the player, drops the queued frames and releases the cache pin. The
 * worker stays alive and can be restarted with another start. */
void replay_buffer_player_stop(replay_buffer_player_t *player);

/* Queries or copies the next decoded frame. With dst == NULL and capacity == 0
 * only the timestamp and dimensions are reported, leaving the frame queued, so
 * the caller can decide whether it is due yet. A frame is only removed from the
 * queue when it is copied. target_usec is the moment playback is due at; the
 * player skips ahead through the buffer when the decoder cannot produce frames
 * fast enough to reach it. Pass INT64_MIN when no moment is known. */
int replay_buffer_player_next_frame(replay_buffer_player_t *player, uint8_t *dst, size_t capacity,
				    int64_t target_usec, uint32_t *width, uint32_t *height, size_t *size,
				    int64_t *dts_usec);

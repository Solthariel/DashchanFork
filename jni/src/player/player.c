#include "player.h"
#include "util.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libavutil/opt.h>

#ifndef PLAYER_NO_LIBYUV
#include <libyuv.h>
#endif

// Bundled libraries are FFmpeg 8 (scripts/build-ffmpeg.sh), libraries of the "webm" extension are FFmpeg 4.3.
// Channel layouts, frame duration and stream side data have a new API since FFmpeg 5.1-6.1,
// the old one is removed in FFmpeg 7-8.
#define FFMPEG_NEW_API (LIBAVCODEC_VERSION_MAJOR >= 61)

#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#include <android/native_window_jni.h>

#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define POINTER_CAST(addr) (void *) (long) addr
#define UNLOCK_AND_GOTO(mutex, label) {pthread_mutex_unlock(mutex); goto label;}

#define ERROR_LOAD_IO 1
#define ERROR_LOAD_FORMAT 2
#define ERROR_START_THREAD 3
#define ERROR_FIND_STREAM_INFO 4
#define ERROR_FIND_STREAM 5
#define ERROR_FIND_CODEC 6
#define ERROR_OPEN_CODEC 7

#define BRIDGE_MESSAGE_PLAYBACK_COMPLETE 1
#define BRIDGE_MESSAGE_SIZE_CHANGED 2
#define BRIDGE_MESSAGE_START_SEEKING 3
#define BRIDGE_MESSAGE_END_SEEKING 4
#define BRIDGE_MESSAGE_DURATION_CHANGED 5

#define INDEX_NO_STREAM -1
// Decoded audio may run ahead of the last drawn video frame by this value before audio decoding waits for video.
// Smaller value is used before the first frame is drawn, so audio and video start together.
#define GAINING_THRESHOLD_START 100
#define GAINING_THRESHOLD 300
#define AUDIO_MAX_ENQUEUE_SIZE 256
// OpenSL output is always 16-bit stereo, the resampler converts any decoded layout to it
#define AUDIO_OUTPUT_CHANNELS 2
#define AUDIO_MAX_QUEUED_BUFFERS 5
#define WINDOW_FORMAT_YV12 0x32315659
#define MAX_FPS 60
// Frames of 60 FPS video often come every 16 ms (less than 1000 / 60 ms), so allow some jitter
#define MIN_DRAW_INTERVAL_US (1000000 / MAX_FPS * 3 / 4)
// Frames which are closer to the previous shown frame are not converted at all
#define HIGH_FPS_SKIP_INTERVAL_MS 10
// Skip decoding of non-reference frames while video is late to let it catch up with audio
#define LATE_SKIP_NONREF_MS 150
#define LATE_RESTORE_MS 40
// Declared container duration is replaced with a real one when they differ more than this value
#define DURATION_TOLERANCE_MS 1000
// Frames up to MAX_OUTPUT_PIXELS are converted to RGB as is: plain conversion is several times faster than scaling
// in libswscale. Larger frames are halved with a box filter when the half is still not smaller than a phone
// screen (4K video), and only the rest is scaled to MAX_OUTPUT_SIDE with libswscale.
#define MAX_OUTPUT_PIXELS 5000000
#define MAX_OUTPUT_TEXTURE_SIDE 4096
#define MIN_HALVED_SIDE 2000
#define MAX_OUTPUT_SIDE 1920
// A frame which is late for more than LATE_DROP_MS is dropped before conversion, so video catches up with audio
// instead of slowing it down. At least one frame is still shown per LATE_SHOW_INTERVAL_MS.
#define LATE_DROP_MS 40
#define LATE_SHOW_INTERVAL_MS 200
// Hardware decoder which produced no frames after this number of packets is replaced with software one
#define HARDWARE_DECODER_MAX_EMPTY_PACKETS 40
// Codecs with a real device decoder, the mask comes from VideoPlayer.getHardwareDecoders()
#define HARDWARE_DECODER_H264 1
#define HARDWARE_DECODER_HEVC 2
#define HARDWARE_DECODER_VP9 4
#define HARDWARE_DECODER_AV1 8
// Maximum length of MediaCodec error displayed in the metadata
#define HARDWARE_ERROR_LENGTH 160

#define HAS_STREAM(p, stream) ((p)->av.stream##StreamIndex != INDEX_NO_STREAM)
#define GET_STREAM(p, stream) ((p)->av.format->streams[(p)->av.stream##StreamIndex])
#define GET_CONTEXT(p, stream) ((p)->av.stream##Context)
// Every seek increments generation, all work started for older generations is dropped
#define WORK_OBSOLETE(p, workGeneration) ((p)->sync.generation != (workGeneration))

static JavaVM * loadJavaVM;
static SLEngineItf slEngine;

typedef struct Player Player;
typedef struct Bridge Bridge;
typedef struct PacketHolder PacketHolder;
typedef struct AudioBuffer AudioBuffer;
typedef struct VideoFrameExtra VideoFrameExtra;

struct Player {
	struct {
		int interrupt;
		int errorCode;
		int seekAnyFrame;
	} meta;

	struct {
		int fd;
		int64_t position;
		int64_t start;
		int64_t end;
		int64_t total;
		int cancelSeek;
		pthread_cond_t controlCond;
		pthread_mutex_t controlMutex;
	} file;

	struct {
		jobject native;
		SparseArray array;
		pthread_mutex_t mutex;
	} bridge;

	struct {
		AVFormatContext * format;
		int audioStreamIndex;
		int videoStreamIndex;
		AVCodecContext * audioContext;
		AVCodecContext * videoContext;
		int64_t startTimeMs;
		int64_t videoFrameDurationMs;
		int rotation;
		int displayWidth;
		int displayHeight;
		int initialized;
		int videoHardware;
		int videoMultithreaded;
		const AVCodec * videoSoftwareCodec;
		// Explains in the metadata why device decoder is or isn't used, guarded by hardwareLogMutex
		const char * videoHardwareStatus;
		char videoHardwareError[HARDWARE_ERROR_LENGTH];
		// Guarded by file.controlMutex
		int64_t durationMs;

		struct {
			int required;
			int started;
			int threadStarted;
			pthread_t thread;
		} durationProbe;
	} av;

	struct {
		struct {
			int finished;
			int threadStarted;
			pthread_t thread;
			pthread_mutex_t readMutex;
			pthread_cond_t flowCond;
			pthread_mutex_t flowMutex;
			int64_t maxPacketEndMs;
		} packets;

		struct {
			int threadStarted;
			pthread_t thread;
			pthread_mutex_t frameMutex;
		} audio;

		struct {
			int threadStarted;
			pthread_t thread;
			pthread_mutex_t frameMutex;
		} video;
	} decode;

	struct {
		int playing;
		pthread_cond_t finishCond;
		pthread_mutex_t finishMutex;
	} play;

	struct {
		struct {
			SLObjectItf outputMix;
			SLObjectItf player;
			SLPlayItf play;
			SLAndroidSimpleBufferQueueItf queue;
		} sl;

		BlockingQueue packetQueue;
		int finished;
		int outSampleRate;
		int bufferNeedEnqueueAfterDecode;
		BlockingQueue bufferQueue;
		AudioBuffer * buffer;
		pthread_cond_t sleepCond;
		pthread_cond_t bufferCond;
		pthread_mutex_t sleepBufferMutex;
	} audio;

	struct {
		BlockingQueue packetQueue;
		int finished;
		pthread_cond_t sleepCond;
		pthread_mutex_t sleepDrawMutex;
		pthread_cond_t queueCond;
		pthread_mutex_t queueMutex;
		BufferQueue * bufferQueue;
		int drawThreadStarted;
		pthread_t drawThread;
		ANativeWindow * window;
		int useLibyuv;
		int lastLibyuv;
		int format;
		int lateMs;
		int firstFrameDrawn;
		// Statistics for the metadata, written by video decoding thread
		int outputWidth;
		int outputHeight;
		int outputHalved;
		int convertedFrames;
		int droppedFrames;

		struct {
			uint8_t * data;
			int width;
			int height;
			int size;
		} lastBuffer;
	} video;

	struct {
		int64_t audioPosition;
		int64_t videoPosition;
		int audioPositionNotSync;
		int videoPositionNotSync;
		int64_t startTime;
		int64_t pausedPosition;
		int64_t lastDrawTimeUs;
		// Position where audio has ended, -1 while it is playing
		int64_t audioEndPosition;
		int generation;

		struct {
			int readFrame;
			int drawWorkFrame;
		} skip;
	} sync;
};

struct Bridge {
	JNIEnv * env;
	jmethodID methodOnSeek;
	jmethodID methodOnMessage;
};

struct PacketHolder {
	AVPacket * packet;
	int finish;
	int generation;
};

struct AudioBuffer {
	uint8_t * buffer;
	int size;
	int index;
	int64_t position;
	int64_t divider;
};

struct VideoFrameExtra {
	int width;
	int height;
	int64_t position;
};

static int getOutputSize(int width, int height, int * outWidth, int * outHeight);
static AVCodecContext * openVideoContext(const AVCodec * codec, AVStream * stream, int multithreaded);

// The last error logged by MediaCodec decoders of FFmpeg. Logcat is rarely available to a user,
// so the error is displayed in the metadata to explain why software decoder is used.
static pthread_mutex_t hardwareLogMutex = PTHREAD_MUTEX_INITIALIZER;
static char hardwareLogMessage[HARDWARE_ERROR_LENGTH];

static void logCallback(void * object, int level, const char * format, va_list arguments) {
	if (level > AV_LOG_ERROR || !object || !format) {
		return;
	}
	AVClass * objectClass = *(AVClass **) object;
	const char * name = objectClass && objectClass->item_name ? objectClass->item_name(object) : NULL;
	// Decoders are named like "h264_mediacodec", codec wrappers are "amediacodec" and "amediaformat"
	if (!name || (!strstr(name, "mediacodec") && !strstr(name, "amedia"))) {
		return;
	}
	char message[HARDWARE_ERROR_LENGTH];
	vsnprintf(message, sizeof(message), format, arguments);
	size_t length = strlen(message);
	while (length > 0 && (unsigned char) message[length - 1] <= ' ') {
		message[--length] = '\0';
	}
	if (length > 0) {
		pthread_mutex_lock(&hardwareLogMutex);
		memcpy(hardwareLogMessage, message, length + 1);
		pthread_mutex_unlock(&hardwareLogMutex);
	}
}

// Error is the last message logged by MediaCodec decoder since "clear" was requested
static void setHardwareStatus(Player * player, const char * status, int clear, int error) {
	pthread_mutex_lock(&hardwareLogMutex);
	player->av.videoHardwareStatus = status;
	player->av.videoHardwareError[0] = '\0';
	if (error) {
		memcpy(player->av.videoHardwareError, hardwareLogMessage, HARDWARE_ERROR_LENGTH);
	}
	if (clear) {
		hardwareLogMessage[0] = '\0';
	}
	pthread_mutex_unlock(&hardwareLogMutex);
}

static int freePackets(AVPacket ** packets, int count) {
	for (int i = 0; i < count; i++) {
		av_packet_free(&packets[i]);
	}
	return 0;
}

static Bridge * obtainBridge(Player * player, JNIEnv * env) {
	int index = (int) (intptr_t) pthread_self();
	// Bridges are created from different threads, so the array must be guarded
	pthread_mutex_lock(&player->bridge.mutex);
	Bridge * bridge = sparseArrayGet(&player->bridge.array, index);
	if (!bridge) {
		bridge = malloc(sizeof(Bridge));
		if (bridge) {
			jclass class = (*env)->GetObjectClass(env, player->bridge.native);
			bridge->env = env;
			bridge->methodOnSeek = (*env)->GetMethodID(env, class, "onSeek", "(J)V");
			bridge->methodOnMessage = (*env)->GetMethodID(env, class, "onMessage", "(I)V");
			(*env)->DeleteLocalRef(env, class);
			sparseArrayAdd(&player->bridge.array, index, bridge);
		}
	}
	pthread_mutex_unlock(&player->bridge.mutex);
	return bridge;
}

static Bridge * findBridge(Player * player) {
	int index = (int) (intptr_t) pthread_self();
	pthread_mutex_lock(&player->bridge.mutex);
	Bridge * bridge = sparseArrayGet(&player->bridge.array, index);
	pthread_mutex_unlock(&player->bridge.mutex);
	return bridge;
}

static void sendMessage(Player * player, JNIEnv * env, int what) {
	Bridge * bridge = env ? obtainBridge(player, env) : NULL;
	if (bridge && bridge->methodOnMessage) {
		(*env)->CallVoidMethod(env, player->bridge.native, bridge->methodOnMessage, what);
	}
}

static int getBytesPerPixel(int videoFormat) {
	switch (videoFormat) {
		case AV_PIX_FMT_YUV420P: return 1;
		case AV_PIX_FMT_RGBA: return 4;
		case AV_PIX_FMT_RGB565LE: return 2;
	}
	return 0;
}

static void packetQueueFreeCallback(void * data) {
	PacketHolder * packetHolder = (PacketHolder *) data;
	if (packetHolder) {
		if (packetHolder->packet) {
			av_packet_free(&packetHolder->packet);
		}
		free(packetHolder);
	}
}

static void audioBufferQueueFreeCallback(void * data) {
	AudioBuffer * audioBuffer = (AudioBuffer *) data;
	if (audioBuffer) {
		av_freep(&audioBuffer->buffer);
		free(audioBuffer);
	}
}

static void videoBufferQueueFreeCallback(BufferItem * bufferItem) {
	if (bufferItem->extra) {
		free(bufferItem->extra);
		bufferItem->extra = NULL;
	}
}

static int64_t timestampToMs(int64_t timestamp, AVRational timeBase) {
	AVRational msTimeBase = {1, 1000};
	return av_rescale_q(timestamp, timeBase, msTimeBase);
}

static int64_t getFramePosition(Player * player, AVFrame * frame, AVStream * stream) {
	// Packets of many containers (AVI, MPEG-4 part 2 with B-frames, some MKV) have no PTS,
	// so best effort timestamp is the only reliable value
	int64_t timestamp = frame->best_effort_timestamp;
	if (timestamp == AV_NOPTS_VALUE) {
		timestamp = frame->pts;
	}
	if (timestamp == AV_NOPTS_VALUE) {
		return -1;
	}
	return max64(timestampToMs(timestamp, stream->time_base) - player->av.startTimeMs, 0);
}

static void updateAudioPositionSurrogate(Player * player, int64_t position, int forceUpdate) {
	if (forceUpdate || player->sync.audioPositionNotSync) {
		player->sync.startTime = getTime() - position;
		if ((!HAS_STREAM(player, audio) || player->audio.finished) && !forceUpdate) {
			player->sync.audioPositionNotSync = 0;
		}
	}
}

static int64_t calculatePosition(Player * player, int mayCalculateStartTime) {
	if (!HAS_STREAM(player, audio) || player->audio.finished) {
		if (player->play.playing) {
			if (mayCalculateStartTime || !player->video.finished) {
				return getTime() - player->sync.startTime;
			} else {
				// Both streams have ended: audio is usually a bit longer than video
				return max64(player->sync.videoPosition, player->sync.audioEndPosition);
			}
		} else {
			return player->sync.pausedPosition;
		}
	} else {
		return player->sync.audioPosition;
	}
}

static void markStreamFinished(Player * player, int video) {
	if (video) {
		int decodedCount = player->video.bufferQueue ? bufferQueueCount(player->video.bufferQueue) : 0;
		if (decodedCount == 0 && blockingQueueCount(&player->video.packetQueue) == 0) {
			player->video.finished = 1;
			condBroadcastLocked(&player->play.finishCond, &player->play.finishMutex);
		}
	} else {
		if (!player->audio.buffer && blockingQueueCount(&player->audio.bufferQueue) == 0
				&& blockingQueueCount(&player->audio.packetQueue) == 0) {
			player->audio.finished = 1;
			condBroadcastLocked(&player->play.finishCond, &player->play.finishMutex);
		}
	}
}

static int64_t calculateFrameTime(int64_t waitTime) {
	return getTime() + waitTime - min64(max64(waitTime / 2, 25), 100);
}

// Sends the packet (NULL packet starts draining) if it was not sent yet and receives the next frame.
// Returns 1 when a frame is received and 0 when decoder needs more data or is drained.
static int decodeNextFrame(AVCodecContext * context, AVPacket * packet, int * packetSent, AVFrame * frame) {
	if (!*packetSent) {
		int result = avcodec_send_packet(context, packet);
		if (result != AVERROR(EAGAIN)) {
			// Broken packets are dropped, decoder remains usable for the next ones
			*packetSent = 1;
		}
	}
	int result = avcodec_receive_frame(context, frame);
	if (result == 0) {
		return 1;
	}
	if (result == AVERROR(EAGAIN) && !*packetSent) {
		// Must not happen according to the API, drop the packet to avoid infinite loop
		*packetSent = 1;
	}
	return 0;
}

static int enqueueAudioBuffer(Player * player) {
	if (!player->play.playing) {
		player->audio.bufferNeedEnqueueAfterDecode = 1;
		return 0;
	}
	int64_t endAudioPosition = -1;
	if (player->audio.buffer) {
		AudioBuffer * audioBuffer = player->audio.buffer;
		if (audioBuffer->index >= audioBuffer->size) {
			if (audioBuffer->position >= 0) {
				endAudioPosition = audioBuffer->position + audioBuffer->size * 1000LL / audioBuffer->divider;
			}
			player->audio.buffer = NULL;
			av_freep(&audioBuffer->buffer);
			free(audioBuffer);
		}
	}
	if (!player->audio.buffer) {
		player->audio.buffer = blockingQueueGet(&player->audio.bufferQueue, 0);
	}
	if (player->audio.buffer) {
		AudioBuffer * audioBuffer = player->audio.buffer;
		if (audioBuffer->position >= 0) {
			player->sync.audioPosition = audioBuffer->position + audioBuffer->index * 1000LL / audioBuffer->divider;
			player->sync.audioPositionNotSync = 0;
			LOG("play audio %" PRId64, player->sync.audioPosition);
		}
		int enqueueSize = min32(audioBuffer->size - audioBuffer->index, AUDIO_MAX_ENQUEUE_SIZE);
		(*player->audio.sl.queue)->Enqueue(player->audio.sl.queue,
				audioBuffer->buffer + audioBuffer->index, enqueueSize);
		audioBuffer->index += enqueueSize;
		player->audio.bufferNeedEnqueueAfterDecode = 0;
		return 1;
	} else {
		player->audio.bufferNeedEnqueueAfterDecode = 1;
		if (blockingQueueCount(&player->audio.packetQueue) == 0 && endAudioPosition >= 0) {
			updateAudioPositionSurrogate(player, endAudioPosition, 1);
			player->sync.audioEndPosition = endAudioPosition;
		}
		return 0;
	}
}

static void audioPlayerCallback(UNUSED SLAndroidSimpleBufferQueueItf slQueue, void * context) {
	Player * player = (Player *) context;
	if (player->meta.interrupt) {
		return;
	}
	LOG("audio callback");
	pthread_mutex_lock(&player->audio.sleepBufferMutex);
	int result = enqueueAudioBuffer(player);
	if (result) {
		pthread_cond_broadcast(&player->audio.bufferCond);
	}
	pthread_mutex_unlock(&player->audio.sleepBufferMutex);
	markStreamFinished(player, 0);
}

typedef struct AudioDecodeState AudioDecodeState;

struct AudioDecodeState {
	SwrContext * resampleContext;
#if FFMPEG_NEW_API
	AVChannelLayout resampleInLayout;
#else
	int64_t resampleInLayout;
#endif
	int resampleInRate;
	int resampleInFormat;
#if FFMPEG_NEW_API
	AVChannelLayout outLayout;
#else
	int64_t outLayout;
#endif
	int outRate;
	int64_t divider;
	int silentAudioLength;
	int positionGeneration;
	int64_t nextPosition;
};

static void handleAudioFrame(Player * player, AudioDecodeState * state, AVStream * stream,
		AVFrame * frame, int generation) {
	uint8_t * dstBuffer = NULL;
	if (state->positionGeneration != generation) {
		state->positionGeneration = generation;
		state->nextPosition = -1;
	}
	int64_t position = getFramePosition(player, frame, stream);
	if (position < 0) {
		// Interpolate missing timestamps
		position = state->nextPosition;
	}
	if (player->meta.seekAnyFrame && player->sync.audioPositionNotSync &&
			position >= 0 && position < player->sync.audioPosition) {
		return;
	}
#if FFMPEG_NEW_API
	// Layouts with native order have no allocated data, so they are copied as plain structures
	AVChannelLayout inLayout;
	memset(&inLayout, 0, sizeof(AVChannelLayout));
	if (frame->ch_layout.order == AV_CHANNEL_ORDER_NATIVE && frame->ch_layout.nb_channels > 0 &&
			av_channel_layout_check(&frame->ch_layout)) {
		inLayout = frame->ch_layout;
	} else if (frame->ch_layout.nb_channels > 0) {
		av_channel_layout_default(&inLayout, frame->ch_layout.nb_channels);
	}
	if (inLayout.nb_channels <= 0 || frame->sample_rate <= 0 || frame->nb_samples <= 0 || state->outRate <= 0) {
		return;
	}
	int layoutChanged = av_channel_layout_compare(&inLayout, &state->resampleInLayout) != 0;
#else
	int64_t inLayout = frame->channel_layout;
	if (inLayout == 0 || av_get_channel_layout_nb_channels(inLayout) != frame->channels) {
		inLayout = av_get_default_channel_layout(frame->channels);
	}
	if (inLayout == 0 || frame->sample_rate <= 0 || frame->nb_samples <= 0 || state->outRate <= 0) {
		return;
	}
	int layoutChanged = inLayout != state->resampleInLayout;
#endif
	if (!state->resampleContext || layoutChanged ||
			frame->sample_rate != state->resampleInRate || frame->format != state->resampleInFormat) {
		// Resampler keeps delayed samples between frames, so it must be initialized only when input changes.
		// Output always matches OpenSL configuration: stereo with fixed sample rate. Otherwise HE-AAC (SBR/PS)
		// or channel layout changes inside the stream break audio speed and A/V sync.
		swr_free(&state->resampleContext);
#if FFMPEG_NEW_API
		if (swr_alloc_set_opts2(&state->resampleContext, &state->outLayout, AV_SAMPLE_FMT_S16, state->outRate,
				&inLayout, frame->format, frame->sample_rate, 0, NULL) < 0) {
			swr_free(&state->resampleContext);
		}
#else
		state->resampleContext = swr_alloc_set_opts(NULL, state->outLayout, AV_SAMPLE_FMT_S16, state->outRate,
				inLayout, frame->format, frame->sample_rate, 0, NULL);
#endif
		if (!state->resampleContext || swr_init(state->resampleContext) < 0) {
			swr_free(&state->resampleContext);
			return;
		}
		state->resampleInLayout = inLayout;
		state->resampleInRate = frame->sample_rate;
		state->resampleInFormat = frame->format;
	}
	int dstSamples = (int) av_rescale_rnd(swr_get_delay(state->resampleContext, frame->sample_rate) +
			frame->nb_samples, state->outRate, frame->sample_rate, AV_ROUND_UP);
	if (dstSamples <= 0 || av_samples_alloc(&dstBuffer, NULL, AUDIO_OUTPUT_CHANNELS, dstSamples,
			AV_SAMPLE_FMT_S16, 0) < 0) {
		return;
	}
	int converted = swr_convert(state->resampleContext, &dstBuffer, dstSamples,
			(const uint8_t **) frame->extended_data, frame->nb_samples);
	if (converted <= 0 || WORK_OBSOLETE(player, generation)) {
		av_freep(&dstBuffer);
		return;
	}
	int size = converted * AUDIO_OUTPUT_CHANNELS * 2;
	if (position >= 0) {
		state->nextPosition = position + size * 1000LL / state->divider;
	}

	pthread_mutex_lock(&player->audio.sleepBufferMutex);
	while (!player->meta.interrupt && !WORK_OBSOLETE(player, generation) &&
			blockingQueueCount(&player->audio.bufferQueue) >= AUDIO_MAX_QUEUED_BUFFERS) {
		pthread_cond_wait(&player->audio.bufferCond, &player->audio.sleepBufferMutex);
	}
	if (player->meta.interrupt || WORK_OBSOLETE(player, generation)) {
		UNLOCK_AND_GOTO(&player->audio.sleepBufferMutex, SKIP_AUDIO_FRAME);
	}
	if (position >= 0 && player->audio.bufferNeedEnqueueAfterDecode) {
		player->sync.audioPosition = position;
		player->sync.audioPositionNotSync = 0;
	}
	while (!player->meta.interrupt && !WORK_OBSOLETE(player, generation) && player->sync.videoPositionNotSync) {
		pthread_cond_wait(&player->audio.sleepCond, &player->audio.sleepBufferMutex);
	}
	if (player->meta.interrupt || WORK_OBSOLETE(player, generation)) {
		UNLOCK_AND_GOTO(&player->audio.sleepBufferMutex, SKIP_AUDIO_FRAME);
	}
	int64_t gaining = player->video.finished || position < 0 ? 0 : position - player->sync.videoPosition;
	int64_t gainingThreshold = player->video.firstFrameDrawn ? GAINING_THRESHOLD : GAINING_THRESHOLD_START;
	if (gaining > gainingThreshold) {
		LOG("sleep audio %" PRId64 " %" PRId64, gaining, position);
		// Sleep only until audio is ahead of video no more than threshold,
		// longer sleep drains audio queue and produces audible gaps
		int64_t time = getTime() + gaining - gainingThreshold;
		while (!player->meta.interrupt && !WORK_OBSOLETE(player, generation)) {
			if (condSleepUntilMs(&player->audio.sleepCond, &player->audio.sleepBufferMutex, time)) {
				break;
			}
		}
	}
	if (player->meta.interrupt || WORK_OBSOLETE(player, generation)) {
		UNLOCK_AND_GOTO(&player->audio.sleepBufferMutex, SKIP_AUDIO_FRAME);
	}
	AudioBuffer * audioBuffer = malloc(sizeof(AudioBuffer));
	if (!audioBuffer) {
		UNLOCK_AND_GOTO(&player->audio.sleepBufferMutex, SKIP_AUDIO_FRAME);
	}
	audioBuffer->buffer = dstBuffer;
	audioBuffer->index = 0;
	audioBuffer->size = size;
	audioBuffer->position = position;
	audioBuffer->divider = state->divider;
	dstBuffer = NULL;
	// Fix loud click on video start even on low sound level by muting sound buffer for 40 milliseconds
	if (state->silentAudioLength < 0) {
		state->silentAudioLength = (int) (40 * audioBuffer->divider / 1000);
	}
	if (state->silentAudioLength > 0) {
		int count = state->silentAudioLength >= size ? size : state->silentAudioLength;
		memset(audioBuffer->buffer, 0, count);
		state->silentAudioLength -= count;
	}
	int needEnqueue = player->audio.bufferNeedEnqueueAfterDecode;
	blockingQueueAdd(&player->audio.bufferQueue, audioBuffer);
	if (needEnqueue) {
		enqueueAudioBuffer(player);
	}
	pthread_mutex_unlock(&player->audio.sleepBufferMutex);

	SKIP_AUDIO_FRAME:
	if (dstBuffer) {
		av_freep(&dstBuffer);
	}
}

static void * performDecodeAudio(void * data) {
	Player * player = (Player *) data;
	player->audio.bufferNeedEnqueueAfterDecode = 1;
	AVStream * stream = GET_STREAM(player, audio);
	AVCodecContext * context = GET_CONTEXT(player, audio);
	AVFrame * frame = av_frame_alloc();
	AudioDecodeState state;
	memset(&state, 0, sizeof(AudioDecodeState));
	state.resampleInFormat = -1;
#if FFMPEG_NEW_API
	av_channel_layout_default(&state.outLayout, AUDIO_OUTPUT_CHANNELS);
#else
	state.outLayout = av_get_default_channel_layout(AUDIO_OUTPUT_CHANNELS);
#endif
	state.outRate = player->audio.outSampleRate;
	state.divider = 2LL * AUDIO_OUTPUT_CHANNELS * state.outRate;
	state.silentAudioLength = -1;
	state.positionGeneration = -1;
	state.nextPosition = -1;
	PacketHolder * packetHolder = NULL;

	while (!player->meta.interrupt && frame && state.divider > 0) {
		packetHolder = (PacketHolder *) blockingQueueGet(&player->audio.packetQueue, 1);
		if (!packetHolder || player->meta.interrupt) {
			break;
		}
		int generation = packetHolder->generation;
		condBroadcastLocked(&player->decode.packets.flowCond, &player->decode.packets.flowMutex);

		pthread_mutex_lock(&player->play.finishMutex);
		while (!player->meta.interrupt && !player->play.playing) {
			pthread_cond_wait(&player->play.finishCond, &player->play.finishMutex);
		}
		pthread_mutex_unlock(&player->play.finishMutex);
		if (player->meta.interrupt) {
			break;
		}

		// Finish holder has no packet, sending NULL drains decoder and returns all delayed frames
		int packetSent = 0;
		while (!player->meta.interrupt && !WORK_OBSOLETE(player, generation)) {
			pthread_mutex_lock(&player->decode.audio.frameMutex);
			int ready = !WORK_OBSOLETE(player, generation) &&
					decodeNextFrame(context, packetHolder->packet, &packetSent, frame);
			pthread_mutex_unlock(&player->decode.audio.frameMutex);
			if (!ready) {
				break;
			}
			handleAudioFrame(player, &state, stream, frame, generation);
			av_frame_unref(frame);
		}
		if (packetHolder->finish && !WORK_OBSOLETE(player, generation)) {
			pthread_mutex_lock(&player->decode.audio.frameMutex);
			if (!WORK_OBSOLETE(player, generation)) {
				// Drained decoder must be flushed before it can accept packets again (e.g. after looping)
				avcodec_flush_buffers(context);
			}
			pthread_mutex_unlock(&player->decode.audio.frameMutex);
			// Audio has finished without OpenSL callbacks when no buffers left (e.g. seek to the end),
			// otherwise playback complete message would never be sent
			markStreamFinished(player, 0);
		}
		packetQueueFreeCallback(packetHolder);
		packetHolder = NULL;
	}
	if (packetHolder) {
		packetQueueFreeCallback(packetHolder);
	}
	swr_free(&state.resampleContext);
	av_frame_free(&frame);
	return NULL;
}

static void drawWindow(Player * player, uint8_t * buffer, int width, int height, int lastWidth, int lastHeight,
		JNIEnv * env) {
	if (player->video.window) {
		if (width != lastWidth || height != lastHeight) {
			ANativeWindow_setBuffersGeometry(player->video.window, width, height,
					ANativeWindow_getFormat(player->video.window));
			sendMessage(player, env, BRIDGE_MESSAGE_SIZE_CHANGED);
		}
		ANativeWindow_Buffer canvas;
		if (ANativeWindow_lock(player->video.window, &canvas, NULL) == 0) {
			if (canvas.width >= width && canvas.height >= height) {
				// Width and height can be smaller in the moment of surface changing and before it was handled
				uint8_t * to = canvas.bits;
				if (player->video.format == AV_PIX_FMT_YUV420P) {
					for (int i = 0; i < height; i++) {
						memcpy(to, buffer, width);
						to += canvas.stride;
						buffer += width;
					}
					memset(to, 127, canvas.stride * height / 2);
					for (int i = 0; i < height / 2; i++) {
						memcpy(to, buffer, width / 2);
						to += canvas.stride / 2;
						buffer += width / 2;
					}
					if (canvas.stride % 32 != 0) {
						to += height / 2 * 8; // Align to 16
					}
					for (int i = 0; i < height / 2; i++) {
						memcpy(to, buffer, width / 2);
						to += canvas.stride / 2;
						buffer += width / 2;
					}
				} else {
					int bytesPerPixel = getBytesPerPixel(player->video.format);
					if (bytesPerPixel > 0) {
						for (int i = 0; i < height; i++) {
							memcpy(to, buffer, bytesPerPixel * width);
							to += bytesPerPixel * canvas.stride;
							buffer += bytesPerPixel * width;
						}
					}
				}
			}
			ANativeWindow_unlockAndPost(player->video.window);
		}
	}
}

static void finishVideoSeeking(Player * player, JNIEnv * env) {
	// Called with sleepDrawMutex locked
	player->sync.videoPositionNotSync = 0;
	sendMessage(player, env, BRIDGE_MESSAGE_END_SEEKING);
}

static void * performDraw(void * data) {
	Player * player = (Player *) data;
	JNIEnv * env = NULL;
	(*loadJavaVM)->AttachCurrentThread(loadJavaVM, &env, NULL);
	AVCodecContext * context = GET_CONTEXT(player, video);
	int lastWidth;
	int lastHeight;
	getOutputSize(context->width, context->height, &lastWidth, &lastHeight);
	while (!player->meta.interrupt) {
		BufferItem * bufferItem = NULL;
		pthread_mutex_lock(&player->video.queueMutex);
		while (!player->meta.interrupt && !bufferItem) {
			if (player->video.bufferQueue) {
				bufferItem = bufferQueueSeize(player->video.bufferQueue);
			}
			if (!bufferItem) {
				pthread_cond_wait(&player->video.queueCond, &player->video.queueMutex);
			}
		}
		player->sync.skip.drawWorkFrame = 0;
		pthread_mutex_unlock(&player->video.queueMutex);
		if (player->meta.interrupt) {
			goto SKIP_DRAW_FRAME;
		}

		pthread_mutex_lock(&player->play.finishMutex);
		while (!player->meta.interrupt && !player->play.playing) {
			pthread_cond_wait(&player->play.finishCond, &player->play.finishMutex);
		}
		pthread_mutex_unlock(&player->play.finishMutex);
		if (player->meta.interrupt) {
			goto SKIP_DRAW_FRAME;
		}

		pthread_mutex_lock(&player->video.sleepDrawMutex);
		if (player->sync.skip.drawWorkFrame) {
			UNLOCK_AND_GOTO(&player->video.sleepDrawMutex, SKIP_DRAW_FRAME);
		}
		VideoFrameExtra * extra = bufferItem->extra;
		int64_t position = calculatePosition(player, 1);
		int64_t waitTime = 0;
		if (extra->position >= 0) {
			player->sync.videoPosition = extra->position;
			waitTime = extra->position - position;
			player->video.lateMs = waitTime < 0 ? (int) min64(-waitTime, 60000) : 0;
			if (player->sync.videoPositionNotSync) {
				finishVideoSeeking(player, env);
				pthread_mutex_unlock(&player->video.sleepDrawMutex);
				condBroadcastLocked(&player->audio.sleepCond, &player->audio.sleepBufferMutex);
				pthread_mutex_lock(&player->video.sleepDrawMutex);
				if (player->sync.skip.drawWorkFrame) {
					UNLOCK_AND_GOTO(&player->video.sleepDrawMutex, SKIP_DRAW_FRAME);
				}
			}
		}
		if (waitTime > 0) {
			LOG("sleep video %" PRId64 " %" PRId64 " %" PRId64, waitTime, player->sync.videoPosition, position);
			int64_t time = calculateFrameTime(waitTime);
			while (!player->meta.interrupt && !player->sync.skip.drawWorkFrame) {
				if (condSleepUntilMs(&player->video.sleepCond, &player->video.sleepDrawMutex, time)) {
					break;
				}
			}
			waitTime = 0;
		}
		if (player->sync.skip.drawWorkFrame) {
			UNLOCK_AND_GOTO(&player->video.sleepDrawMutex, SKIP_DRAW_FRAME);
		}
		if (player->sync.audioPositionNotSync) {
			updateAudioPositionSurrogate(player, position, 0);
		} else {
			int64_t gaining = -waitTime;
			if (!HAS_STREAM(player, audio) && gaining > GAINING_THRESHOLD_START) {
				player->sync.startTime += gaining;
			}
		}
		LOG("draw video %" PRId64, player->sync.videoPosition);
		int64_t nowUs = getTimeUs();
		if (player->sync.lastDrawTimeUs <= 0 || nowUs - player->sync.lastDrawTimeUs >= MIN_DRAW_INTERVAL_US) {
			// Avoid FPS > MAX_FPS
			drawWindow(player, bufferItem->buffer, extra->width, extra->height, lastWidth, lastHeight, env);
			lastWidth = extra->width;
			lastHeight = extra->height;
			player->sync.lastDrawTimeUs = nowUs;
			player->video.firstFrameDrawn = 1;
		}
		// The frame becomes the last one (it is drawn again when surface is recreated and used for screenshots).
		// Buffers are swapped: copying of every frame costs too much for large video.
		// The item gets the old buffer, bufferQueuePrepare reallocates it when it is too small.
		uint8_t * lastBufferData = player->video.lastBuffer.data;
		int lastBufferSize = player->video.lastBuffer.size;
		player->video.lastBuffer.data = bufferItem->buffer;
		player->video.lastBuffer.size = bufferItem->bufferSize;
		player->video.lastBuffer.width = extra->width;
		player->video.lastBuffer.height = extra->height;
		bufferItem->buffer = lastBufferData;
		bufferItem->bufferSize = lastBufferData ? lastBufferSize : 0;
		pthread_mutex_unlock(&player->video.sleepDrawMutex);

		SKIP_DRAW_FRAME:
		if (bufferItem) {
			free(bufferItem->extra);
			bufferItem->extra = NULL;
			pthread_mutex_lock(&player->video.queueMutex);
			bufferQueueRelease(player->video.bufferQueue, bufferItem);
			pthread_cond_broadcast(&player->video.queueCond);
			pthread_mutex_unlock(&player->video.queueMutex);
			markStreamFinished(player, 1);
		}
	}
	(*loadJavaVM)->DetachCurrentThread(loadJavaVM);
	return NULL;
}

static int getVideoBufferSize(int videoFormat, int width, int height) {
	switch (videoFormat) {
		case AV_PIX_FMT_RGBA: return width * height * 4;
		case AV_PIX_FMT_RGB565LE: return width * height * 2;
		case AV_PIX_FMT_YUV420P: return width * height * 3 / 2;
		default: return 0;
	}
}

// Returns 1 when the frame is halved exactly, such frames are processed with a fast box filter
static int getOutputSize(int width, int height, int * outWidth, int * outHeight) {
	int halved = 0;
	int maxSide = width > height ? width : height;
	int minSide = width > height ? height : width;
	if (minSide >= MIN_HALVED_SIDE) {
		int halfWidth = (width / 2) & ~1;
		int halfHeight = (height / 2) & ~1;
		if ((int64_t) halfWidth * halfHeight <= MAX_OUTPUT_PIXELS && maxSide / 2 <= MAX_OUTPUT_TEXTURE_SIDE) {
			width = halfWidth;
			height = halfHeight;
			halved = 1;
		}
	}
	if (!halved && ((int64_t) width * height > MAX_OUTPUT_PIXELS || maxSide > MAX_OUTPUT_TEXTURE_SIDE)) {
		width = (int) ((int64_t) width * MAX_OUTPUT_SIDE / maxSide) & ~1;
		height = (int) ((int64_t) height * MAX_OUTPUT_SIDE / maxSide) & ~1;
		if (width < 2) width = 2;
		if (height < 2) height = 2;
	}
	*outWidth = width;
	*outHeight = height;
	return halved;
}

// Planes of the canvas buffer: packed RGB or planar YV12 where V plane goes before U plane
static void fillOutputPlanes(int videoFormat, uint8_t * buffer, int width, int height,
		uint8_t * data[4], int linesize[4]) {
	data[0] = buffer;
	data[1] = NULL;
	data[2] = NULL;
	data[3] = NULL;
	linesize[0] = getBytesPerPixel(videoFormat) * width;
	linesize[1] = 0;
	linesize[2] = 0;
	linesize[3] = 0;
	if (videoFormat == AV_PIX_FMT_YUV420P) {
		data[1] = buffer + width * height + width * height / 4;
		data[2] = buffer + width * height;
		linesize[1] = width / 2;
		linesize[2] = width / 2;
	}
}

static int isPlanar420(int format) {
	return format == AV_PIX_FMT_YUV420P || format == AV_PIX_FMT_YUVJ420P;
}

static int isSemiPlanar420(int format) {
	// Frames of device decoders
	return format == AV_PIX_FMT_NV12 || format == AV_PIX_FMT_NV21;
}

// Halves a plane with 2x2 box filter. Loops are kept plain: compilers turn them into NEON or SSE code.
static void halvePlane(const uint8_t * src, int srcLinesize, uint8_t * dst, int dstLinesize, int width, int height) {
	for (int y = 0; y < height; y++) {
		const uint8_t * restrict row0 = src + (ptrdiff_t) 2 * y * srcLinesize;
		const uint8_t * restrict row1 = row0 + srcLinesize;
		uint8_t * restrict out = dst + (ptrdiff_t) y * dstLinesize;
		for (int x = 0; x < width; x++) {
			out[x] = (uint8_t) ((row0[2 * x] + row0[2 * x + 1] + row1[2 * x] + row1[2 * x + 1] + 2) >> 2);
		}
	}
}

// The same for interleaved chroma plane of NV12 and NV21, components are written to separate planes
static void halveInterleavedPlane(const uint8_t * src, int srcLinesize, uint8_t * dstFirst, uint8_t * dstSecond,
		int dstLinesize, int width, int height) {
	for (int y = 0; y < height; y++) {
		const uint8_t * restrict row0 = src + (ptrdiff_t) 2 * y * srcLinesize;
		const uint8_t * restrict row1 = row0 + srcLinesize;
		uint8_t * restrict outFirst = dstFirst + (ptrdiff_t) y * dstLinesize;
		uint8_t * restrict outSecond = dstSecond + (ptrdiff_t) y * dstLinesize;
		for (int x = 0; x < width; x++) {
			outFirst[x] = (uint8_t) ((row0[4 * x] + row0[4 * x + 2] + row1[4 * x] + row1[4 * x + 2] + 2) >> 2);
			outSecond[x] = (uint8_t) ((row0[4 * x + 1] + row0[4 * x + 3] + row1[4 * x + 1] + row1[4 * x + 3] + 2) >> 2);
		}
	}
}

// libswscale converts with BT.601 matrix by default, which is wrong for HD video
static void setScaleColorspace(struct SwsContext * context, const AVFrame * frame, int fullRange) {
	int colorspace;
	switch (frame->colorspace) {
		case AVCOL_SPC_BT709: colorspace = SWS_CS_ITU709; break;
		case AVCOL_SPC_FCC: colorspace = SWS_CS_FCC; break;
		case AVCOL_SPC_BT470BG: colorspace = SWS_CS_ITU601; break;
		case AVCOL_SPC_SMPTE170M: colorspace = SWS_CS_SMPTE170M; break;
		case AVCOL_SPC_SMPTE240M: colorspace = SWS_CS_SMPTE240M; break;
		case AVCOL_SPC_BT2020_NCL:
		case AVCOL_SPC_BT2020_CL: colorspace = SWS_CS_BT2020; break;
		// Streams without the flag: the same guess as in other players
		default: colorspace = frame->width >= 1280 || frame->height > 576 ? SWS_CS_ITU709 : SWS_CS_ITU601; break;
	}
	int * inverseTable = NULL;
	int * table = NULL;
	int srcRange = 0;
	int dstRange = 0;
	int brightness = 0;
	int contrast = 0;
	int saturation = 0;
	if (sws_getColorspaceDetails(context, &inverseTable, &srcRange, &table, &dstRange,
			&brightness, &contrast, &saturation) < 0 || !inverseTable || !table) {
		return;
	}
	const int * coefficients = sws_getCoefficients(colorspace);
	if (!!srcRange != !!fullRange || memcmp(inverseTable, coefficients, 4 * sizeof(int)) != 0) {
		int tableCopy[4];
		memcpy(tableCopy, table, sizeof(tableCopy));
		sws_setColorspaceDetails(context, coefficients, !!fullRange, tableCopy, dstRange,
				brightness, contrast, saturation);
	}
}

#define TOTAL_MEASUREMENTS 10

typedef struct VideoDecodeState VideoDecodeState;

struct VideoDecodeState {
	struct SwsContext * scaleContext;
	// Converts the right edge of frames which width is not a multiple of 16, see convertPlanes
	struct SwsContext * edgeContext;
	// Planar 4:2:0 frame of half size
	uint8_t * halfBuffer;
	int halfBufferSize;
	int currentMeasurement;
	int measurements[2 * TOTAL_MEASUREMENTS];
	int positionGeneration;
	int64_t nextPosition;
	// Position of the last frame passed to the draw thread, -1 after seeking
	int64_t lastConvertedPosition;
};

// Converts planes to the canvas format. Returns 0 when conversion is not possible.
static int convertPlanes(Player * player, VideoDecodeState * state, const AVFrame * frame, int srcFormat,
		const uint8_t * const srcData[4], const int srcLinesize[4], int srcWidth, int srcHeight,
		uint8_t * buffer, int outWidth, int outHeight) {
	uint8_t * dstData[4];
	int dstLinesize[4];
	fillOutputPlanes(player->video.format, buffer, outWidth, outHeight, dstData, dstLinesize);
	const AVPixFmtDescriptor * descriptor = av_pix_fmt_desc_get(srcFormat);
	int rgbCanvas = player->video.format != AV_PIX_FMT_YUV420P;
	int yuvSource = descriptor && !(descriptor->flags & AV_PIX_FMT_FLAG_RGB) && descriptor->nb_components >= 3;
	int fullRange = frame->color_range == AVCOL_RANGE_JPEG || frame->format == AV_PIX_FMT_YUVJ420P ||
			frame->format == AV_PIX_FMT_YUVJ422P || frame->format == AV_PIX_FMT_YUVJ444P;
	// NEON code of libswscale converts 4:2:0 frames to RGBA only when width is a multiple of 16, otherwise much
	// slower C code is used for the whole frame. Typical portrait video is 1080 pixels wide, so the frame
	// is converted in two parts: the main one with suitable width and the narrow right edge.
	int split = srcWidth == outWidth && srcHeight == outHeight && player->video.format == AV_PIX_FMT_RGBA &&
			(isPlanar420(srcFormat) || isSemiPlanar420(srcFormat)) &&
			!(srcWidth & 1) && !(srcHeight & 1) && (srcWidth & 15) && srcWidth > 16;
	int mainWidth = split ? srcWidth & ~15 : srcWidth;
	state->scaleContext = sws_getCachedContext(state->scaleContext, mainWidth, srcHeight, srcFormat,
			split ? mainWidth : outWidth, outHeight, player->video.format, SWS_FAST_BILINEAR, NULL, NULL, NULL);
	if (!state->scaleContext) {
		return 0;
	}
	if (rgbCanvas && yuvSource) {
		setScaleColorspace(state->scaleContext, frame, fullRange);
	}
	sws_scale(state->scaleContext, srcData, srcLinesize, 0, srcHeight, dstData, dstLinesize);
	if (split) {
		int edgeWidth = srcWidth - mainWidth;
		const uint8_t * edgeData[4] = {srcData[0] + mainWidth, NULL, NULL, NULL};
		if (isSemiPlanar420(srcFormat)) {
			edgeData[1] = srcData[1] + mainWidth;
		} else {
			edgeData[1] = srcData[1] + mainWidth / 2;
			edgeData[2] = srcData[2] + mainWidth / 2;
		}
		uint8_t * edgeDstData[4] = {dstData[0] + 4 * mainWidth, NULL, NULL, NULL};
		state->edgeContext = sws_getCachedContext(state->edgeContext, edgeWidth, srcHeight, srcFormat,
				edgeWidth, outHeight, player->video.format, SWS_FAST_BILINEAR, NULL, NULL, NULL);
		if (!state->edgeContext) {
			return 0;
		}
		setScaleColorspace(state->edgeContext, frame, fullRange);
		sws_scale(state->edgeContext, edgeData, srcLinesize, 0, srcHeight, edgeDstData, dstLinesize);
	}
	return 1;
}

// Converts decoded frame to the canvas format and size. Returns 0 when conversion is not possible.
static int convertVideoFrame(Player * player, VideoDecodeState * state, AVFrame * frame,
		uint8_t * buffer, int outWidth, int outHeight, int halved) {
	if (halved && (isPlanar420(frame->format) || isSemiPlanar420(frame->format))) {
		int chromaWidth = outWidth / 2;
		int chromaHeight = outHeight / 2;
		int halfBufferSize = outWidth * outHeight + 2 * chromaWidth * chromaHeight;
		if (halfBufferSize > state->halfBufferSize || !state->halfBuffer) {
			uint8_t * halfBuffer = av_malloc(halfBufferSize + AV_INPUT_BUFFER_PADDING_SIZE);
			if (halfBuffer) {
				av_free(state->halfBuffer);
				state->halfBuffer = halfBuffer;
				state->halfBufferSize = halfBufferSize;
			}
		}
		if (state->halfBuffer && state->halfBufferSize >= halfBufferSize) {
			uint8_t * planeY = state->halfBuffer;
			uint8_t * planeU = planeY + outWidth * outHeight;
			uint8_t * planeV = planeU + chromaWidth * chromaHeight;
			halvePlane(frame->data[0], frame->linesize[0], planeY, outWidth, outWidth, outHeight);
			if (isPlanar420(frame->format)) {
				halvePlane(frame->data[1], frame->linesize[1], planeU, chromaWidth, chromaWidth, chromaHeight);
				halvePlane(frame->data[2], frame->linesize[2], planeV, chromaWidth, chromaWidth, chromaHeight);
			} else {
				int nv12 = frame->format == AV_PIX_FMT_NV12;
				halveInterleavedPlane(frame->data[1], frame->linesize[1], nv12 ? planeU : planeV,
						nv12 ? planeV : planeU, chromaWidth, chromaWidth, chromaHeight);
			}
			const uint8_t * const halfData[4] = {planeY, planeU, planeV, NULL};
			const int halfLinesize[4] = {outWidth, chromaWidth, chromaWidth, 0};
			player->video.lastLibyuv = 0;
			return convertPlanes(player, state, frame, AV_PIX_FMT_YUV420P, halfData, halfLinesize,
					outWidth, outHeight, buffer, outWidth, outHeight);
		}
	}
#ifdef PLAYER_NO_LIBYUV
	int useLibyuv = 0;
#else
	int useLibyuv = frame->format == AV_PIX_FMT_YUV420P && player->video.format == AV_PIX_FMT_RGBA &&
			outWidth == frame->width && outHeight == frame->height;
#endif
	uint64_t startTime = 0;
	if (useLibyuv) {
		if (player->video.useLibyuv >= 0) {
			useLibyuv = player->video.useLibyuv;
		} else {
			if (state->currentMeasurement < TOTAL_MEASUREMENTS) {
				useLibyuv = 0;
			}
			if (state->currentMeasurement < 2 * TOTAL_MEASUREMENTS) {
				startTime = getTimeUs();
			}
		}
	}
	player->video.lastLibyuv = useLibyuv;
	int success = 1;
	if (useLibyuv) {
#ifndef PLAYER_NO_LIBYUV
		I420ToABGR(frame->data[0], frame->linesize[0], frame->data[1], frame->linesize[1],
				frame->data[2], frame->linesize[2], buffer, 4 * frame->width, frame->width, frame->height);
#endif
	} else {
		success = convertPlanes(player, state, frame, frame->format, (const uint8_t * const *) frame->data,
				frame->linesize, frame->width, frame->height, buffer, outWidth, outHeight);
	}
	if (startTime != 0 && success) {
		state->measurements[state->currentMeasurement++] = (int) (getTimeUs() - startTime);
		if (state->currentMeasurement == 2 * TOTAL_MEASUREMENTS) {
			int avg1 = 0;
			int avg2 = 0;
			for (int i = 0; i < TOTAL_MEASUREMENTS; i++) {
				avg1 += state->measurements[i];
			}
			for (int i = TOTAL_MEASUREMENTS; i < 2 * TOTAL_MEASUREMENTS; i++) {
				avg2 += state->measurements[i];
			}
			player->video.useLibyuv = avg2 <= avg1 ? 1 : 0;
		}
	}
	return success;
}

static void handleVideoFrame(Player * player, VideoDecodeState * state, AVStream * stream,
		AVFrame * frame, int generation) {
	if (frame->width <= 0 || frame->height <= 0) {
		return;
	}
	if (state->positionGeneration != generation) {
		state->positionGeneration = generation;
		state->nextPosition = -1;
		state->lastConvertedPosition = -1;
	}
	int outWidth;
	int outHeight;
	int halved = getOutputSize(frame->width, frame->height, &outWidth, &outHeight);
	VideoFrameExtra * extra = malloc(sizeof(VideoFrameExtra));
	if (!extra) {
		return;
	}
	extra->width = outWidth;
	extra->height = outHeight;
	extra->position = getFramePosition(player, frame, stream);
	if (extra->position < 0) {
		// Frames without timestamps would be drawn as fast as they are decoded, use frame rate instead
		extra->position = state->nextPosition;
	}
	if (extra->position >= 0) {
#if FFMPEG_NEW_API
		int64_t packetDuration = frame->duration;
#else
		int64_t packetDuration = frame->pkt_duration;
#endif
		int64_t frameDuration = packetDuration > 0 ? timestampToMs(packetDuration, stream->time_base) : 0;
		state->nextPosition = extra->position + (frameDuration > 0 ? frameDuration
				: player->av.videoFrameDurationMs);
	}
	if (player->meta.seekAnyFrame && player->sync.videoPositionNotSync &&
			extra->position >= 0 && extra->position < player->sync.videoPosition) {
		free(extra);
		return;
	}
	// The first frame after start or seeking is always shown: it finishes seeking state
	if (extra->position >= 0 && state->lastConvertedPosition >= 0 && !player->sync.videoPositionNotSync &&
			extra->position > state->lastConvertedPosition) {
		int64_t sinceLast = extra->position - state->lastConvertedPosition;
		if (sinceLast < HIGH_FPS_SKIP_INTERVAL_MS) {
			// Frame rate is much higher than MAX_FPS (e.g. 120 FPS video): this frame would not be drawn anyway,
			// so don't waste time for conversion
			player->video.droppedFrames++;
			free(extra);
			return;
		}
		int64_t late = calculatePosition(player, 1) - extra->position;
		if (late > LATE_DROP_MS && sinceLast < LATE_SHOW_INTERVAL_MS) {
			// Decoder is behind the clock. Conversion takes a large part of the time, so the frame is dropped
			// here. Video position is moved forward: audio must not wait for the frames which are never shown.
			if (extra->position > player->sync.videoPosition) {
				player->sync.videoPosition = extra->position;
			}
			player->video.droppedFrames++;
			free(extra);
			return;
		}
	}

	// The frame is converted directly to a buffer of the queue. Decoding waits here when the queue is full.
	int bufferSize = getVideoBufferSize(player->video.format, outWidth, outHeight);
	BufferItem * bufferItem = NULL;
	pthread_mutex_lock(&player->video.queueMutex);
	if (!WORK_OBSOLETE(player, generation)) {
		bufferQueueExtend(player->video.bufferQueue, bufferSize);
		while (!player->meta.interrupt && !WORK_OBSOLETE(player, generation) && !bufferItem) {
			bufferItem = bufferQueuePrepare(player->video.bufferQueue);
			if (!bufferItem) {
				pthread_cond_wait(&player->video.queueCond, &player->video.queueMutex);
			}
		}
		if (bufferItem && (bufferItem->bufferSize < bufferSize || bufferSize <= 0)) {
			// Not enough memory for frame of this size, drop it
			bufferQueueRelease(player->video.bufferQueue, bufferItem);
			pthread_cond_broadcast(&player->video.queueCond);
			bufferItem = NULL;
		}
	}
	pthread_mutex_unlock(&player->video.queueMutex);
	if (!bufferItem) {
		free(extra);
		return;
	}
	// The draw thread owns and frees the extra as soon as the item is in the queue, so it must not be read after that
	int64_t framePosition = extra->position;
	int converted = convertVideoFrame(player, state, frame, bufferItem->buffer, outWidth, outHeight, halved);
	int success = 0;
	pthread_mutex_lock(&player->video.queueMutex);
	if (converted && !WORK_OBSOLETE(player, generation)) {
		bufferItem->extra = extra;
		bufferQueueAdd(player->video.bufferQueue, bufferItem);
		success = 1;
	} else {
		bufferQueueRelease(player->video.bufferQueue, bufferItem);
	}
	pthread_cond_broadcast(&player->video.queueCond);
	pthread_mutex_unlock(&player->video.queueMutex);
	if (success) {
		if (framePosition >= 0) {
			state->lastConvertedPosition = framePosition;
		}
		player->video.outputWidth = outWidth;
		player->video.outputHeight = outHeight;
		player->video.outputHalved = halved && (isPlanar420(frame->format) || isSemiPlanar420(frame->format));
		player->video.convertedFrames++;
	} else {
		free(extra);
	}
}

static void updateVideoSkipMode(Player * player, AVCodecContext * context, int * skipNonRef) {
	// Called with decode.video.frameMutex locked
	int lateMs = player->video.lateMs;
	if (!*skipNonRef && lateMs > LATE_SKIP_NONREF_MS) {
		context->skip_frame = AVDISCARD_NONREF;
		*skipNonRef = 1;
	} else if (*skipNonRef && lateMs < LATE_RESTORE_MS) {
		context->skip_frame = AVDISCARD_DEFAULT;
		*skipNonRef = 0;
	}
}

// Decodes the packet (NULL packet drains the decoder) and handles all frames which are ready after it.
// Returns the number of these frames.
static int decodeVideoPacket(Player * player, AVCodecContext * context, AVPacket * packet, VideoDecodeState * state,
		AVStream * stream, AVFrame * frame, int generation, int * skipNonRef) {
	int frames = 0;
	int packetSent = 0;
	while (!player->meta.interrupt && !WORK_OBSOLETE(player, generation)) {
		pthread_mutex_lock(&player->decode.video.frameMutex);
		int ready = 0;
		if (!WORK_OBSOLETE(player, generation)) {
			if (!packetSent) {
				updateVideoSkipMode(player, context, skipNonRef);
			}
			ready = decodeNextFrame(context, packet, &packetSent, frame);
		}
		pthread_mutex_unlock(&player->decode.video.frameMutex);
		if (!ready) {
			break;
		}
		frames++;
		handleVideoFrame(player, state, stream, frame, generation);
		av_frame_unref(frame);
	}
	return frames;
}

static void * performDecodeVideo(void * data) {
	Player * player = (Player *) data;
	JNIEnv * env = NULL;
	(*loadJavaVM)->AttachCurrentThread(loadJavaVM, &env, NULL);
	AVStream * stream = GET_STREAM(player, video);
	AVCodecContext * context = GET_CONTEXT(player, video);
	pthread_mutex_lock(&player->video.sleepDrawMutex);
	while (!player->meta.interrupt && !player->video.bufferQueue) {
		pthread_cond_wait(&player->video.sleepCond, &player->video.sleepDrawMutex);
	}
	pthread_mutex_unlock(&player->video.sleepDrawMutex);
	if (player->meta.interrupt) {
		(*loadJavaVM)->DetachCurrentThread(loadJavaVM);
		return NULL;
	}

	AVFrame * frame = av_frame_alloc();
	VideoDecodeState state;
	memset(&state, 0, sizeof(VideoDecodeState));
	state.positionGeneration = -1;
	state.nextPosition = -1;
	state.lastConvertedPosition = -1;
	int skipNonRef = 0;
	int hardwareFramesReceived = 0;
	int hardwareEmptyPackets = 0;
	// Packets sent to device decoder before its first frame, software decoder needs them after fallback
	AVPacket * hardwarePackets[HARDWARE_DECODER_MAX_EMPTY_PACKETS];
	int hardwarePacketsCount = 0;
	int hardwarePacketsGeneration = -1;
	PacketHolder * packetHolder = NULL;

	while (!player->meta.interrupt && frame) {
		packetHolder = (PacketHolder *) blockingQueueGet(&player->video.packetQueue, 1);
		if (!packetHolder || player->meta.interrupt) {
			break;
		}
		int generation = packetHolder->generation;
		condBroadcastLocked(&player->decode.packets.flowCond, &player->decode.packets.flowMutex);

		pthread_mutex_lock(&player->play.finishMutex);
		while (!player->meta.interrupt && !player->play.playing) {
			pthread_cond_wait(&player->play.finishCond, &player->play.finishMutex);
		}
		pthread_mutex_unlock(&player->play.finishMutex);
		if (player->meta.interrupt) {
			break;
		}

		// Finish holder has no packet, sending NULL drains decoder and returns all delayed frames
		int frames = decodeVideoPacket(player, context, packetHolder->packet, &state, stream, frame,
				generation, &skipNonRef);
		if (player->av.videoHardware && !hardwareFramesReceived) {
			if (frames > 0) {
				hardwareFramesReceived = 1;
				hardwarePacketsCount = freePackets(hardwarePackets, hardwarePacketsCount);
				setHardwareStatus(player, "active", 0, 0);
			} else if (!player->meta.interrupt && !WORK_OBSOLETE(player, generation)) {
				if (hardwarePacketsGeneration != generation) {
					// Packets sent before seeking are useless
					hardwarePacketsCount = freePackets(hardwarePackets, hardwarePacketsCount);
					hardwareEmptyPackets = 0;
					hardwarePacketsGeneration = generation;
				}
				if (packetHolder->packet) {
					hardwareEmptyPackets++;
					AVPacket * packet = hardwarePacketsCount < HARDWARE_DECODER_MAX_EMPTY_PACKETS
							? av_packet_clone(packetHolder->packet) : NULL;
					if (packet) {
						hardwarePackets[hardwarePacketsCount++] = packet;
					}
				}
				if (hardwareEmptyPackets >= HARDWARE_DECODER_MAX_EMPTY_PACKETS ||
						(!packetHolder->packet && hardwareEmptyPackets > 0)) {
					// Device decoder accepts the stream but doesn't decode it, switch to software decoder
					pthread_mutex_lock(&player->decode.video.frameMutex);
					AVCodecContext * softwareContext = player->av.videoSoftwareCodec ? openVideoContext
							(player->av.videoSoftwareCodec, stream, player->av.videoMultithreaded) : NULL;
					if (softwareContext) {
						AVCodecContext * hardwareContext = player->av.videoContext;
						player->av.videoContext = softwareContext;
						context = softwareContext;
						avcodec_free_context(&hardwareContext);
						skipNonRef = 0;
						LOGP("hardware decoder produced no frames, switched to software");
					}
					player->av.videoHardware = 0;
					pthread_mutex_unlock(&player->decode.video.frameMutex);
					setHardwareStatus(player, "no frames from device decoder", 0, 1);
					if (softwareContext) {
						// Software decoder starts from the packets consumed by device decoder, so nothing is lost
						for (int i = 0; i < hardwarePacketsCount; i++) {
							decodeVideoPacket(player, context, hardwarePackets[i], &state, stream, frame,
									generation, &skipNonRef);
						}
						if (!packetHolder->packet) {
							decodeVideoPacket(player, context, NULL, &state, stream, frame, generation, &skipNonRef);
						}
					}
					hardwarePacketsCount = freePackets(hardwarePackets, hardwarePacketsCount);
				}
			}
		}
		if (packetHolder->finish && !WORK_OBSOLETE(player, generation)) {
			pthread_mutex_lock(&player->decode.video.frameMutex);
			if (!WORK_OBSOLETE(player, generation)) {
				// Drained decoder must be flushed before it can accept packets again (e.g. after looping)
				avcodec_flush_buffers(context);
			}
			pthread_mutex_unlock(&player->decode.video.frameMutex);
			int decodedCount;
			pthread_mutex_lock(&player->video.queueMutex);
			decodedCount = bufferQueueCount(player->video.bufferQueue);
			pthread_mutex_unlock(&player->video.queueMutex);
			if (decodedCount == 0) {
				// Seeking after the last frame (e.g. at the end of truncated file) doesn't produce frames,
				// so seeking state must be finished here, otherwise audio and UI wait for it forever
				pthread_mutex_lock(&player->video.sleepDrawMutex);
				int notify = player->sync.videoPositionNotSync && !WORK_OBSOLETE(player, generation);
				if (notify) {
					finishVideoSeeking(player, env);
				}
				pthread_mutex_unlock(&player->video.sleepDrawMutex);
				if (notify) {
					condBroadcastLocked(&player->audio.sleepCond, &player->audio.sleepBufferMutex);
				}
			}
		}
		markStreamFinished(player, 1);
		packetQueueFreeCallback(packetHolder);
		packetHolder = NULL;
	}
	if (packetHolder) {
		packetQueueFreeCallback(packetHolder);
	}
	freePackets(hardwarePackets, hardwarePacketsCount);
	sws_freeContext(state.scaleContext);
	sws_freeContext(state.edgeContext);
	av_free(state.halfBuffer);
	av_frame_free(&frame);
	(*loadJavaVM)->DetachCurrentThread(loadJavaVM);
	return NULL;
}

static PacketHolder * createPacketHolder(AVPacket * packet, int finish, int generation) {
	PacketHolder * packetHolder = malloc(sizeof(PacketHolder));
	if (!packetHolder) {
		return NULL;
	}
	packetHolder->packet = NULL;
	packetHolder->finish = finish;
	packetHolder->generation = generation;
	if (packet) {
		packetHolder->packet = av_packet_alloc();
		if (!packetHolder->packet || av_packet_ref(packetHolder->packet, packet) < 0) {
			packetQueueFreeCallback(packetHolder);
			return NULL;
		}
	}
	return packetHolder;
}

static int isFileCompleteLocked(Player * player) {
	return player->file.total > 0 && player->file.start <= 0 && player->file.end >= player->file.total;
}

static void updateDuration(Player * player, JNIEnv * env, int64_t duration) {
	int changed = 0;
	pthread_mutex_lock(&player->file.controlMutex);
	if (duration > 0 && llabs(player->av.durationMs - duration) > DURATION_TOLERANCE_MS) {
		LOGP("duration changed from %" PRId64 " to %" PRId64, player->av.durationMs, duration);
		player->av.durationMs = duration;
		changed = 1;
	}
	pthread_mutex_unlock(&player->file.controlMutex);
	if (changed) {
		sendMessage(player, env, BRIDGE_MESSAGE_DURATION_CHANGED);
	}
}

static void trackPacketEnd(Player * player, AVPacket * packet) {
	int64_t timestamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
	if (timestamp != AV_NOPTS_VALUE) {
		AVStream * stream = player->av.format->streams[packet->stream_index];
		int64_t end = timestampToMs(timestamp + max64(packet->duration, 0), stream->time_base)
				- player->av.startTimeMs;
		if (end > player->decode.packets.maxPacketEndMs) {
			player->decode.packets.maxPacketEndMs = end;
		}
	}
}

static void * performDecodePackets(void * data) {
	Player * player = (Player *) data;
	JNIEnv * env = NULL;
	(*loadJavaVM)->AttachCurrentThread(loadJavaVM, &env, NULL);
	// Bridge is required to request ranges from this thread
	obtainBridge(player, env);
	AVPacket * packet = av_packet_alloc();
	while (!player->meta.interrupt && packet) {
		int readResult = 0;
		int readGeneration = player->sync.generation;
		while (!player->meta.interrupt) {
			player->sync.skip.readFrame = 0;
			pthread_mutex_lock(&player->decode.packets.readMutex);
			readGeneration = player->sync.generation;
			readResult = av_read_frame(player->av.format, packet);
			pthread_mutex_unlock(&player->decode.packets.readMutex);
			if (readResult < 0) {
				break;
			}
			pthread_mutex_lock(&player->decode.packets.flowMutex);
			if (player->sync.skip.readFrame) {
				goto SKIP_FRAME;
			}
			while (!player->meta.interrupt &&
					(!HAS_STREAM(player, video) || blockingQueueCount(&player->video.packetQueue) >= 10) &&
					(!HAS_STREAM(player, audio) || blockingQueueCount(&player->audio.packetQueue) >= 20)) {
				pthread_cond_wait(&player->decode.packets.flowCond, &player->decode.packets.flowMutex);
			}
			if (player->sync.skip.readFrame) {
				goto SKIP_FRAME;
			}
			int isAudio = packet->stream_index == player->av.audioStreamIndex;
			int isVideo = packet->stream_index == player->av.videoStreamIndex;
			if (isAudio || isVideo) {
				trackPacketEnd(player, packet);
				PacketHolder * packetHolder = createPacketHolder(packet, 0, player->sync.generation);
				if (packetHolder && isAudio) {
					blockingQueueAdd(&player->audio.packetQueue, packetHolder);
					player->audio.finished = 0;
					LOG("enqueue audio %" PRId64, packet->pts);
				} else if (packetHolder && isVideo) {
					blockingQueueAdd(&player->video.packetQueue, packetHolder);
					player->video.finished = 0;
					LOG("enqueue video %" PRId64, packet->pts);
				}
			}
			SKIP_FRAME:
			av_packet_unref(packet);
			pthread_mutex_unlock(&player->decode.packets.flowMutex);
		}
		if (player->meta.interrupt) {
			break;
		}
		pthread_mutex_lock(&player->decode.packets.flowMutex);
		// Reading can be interrupted by seeking, in this case it must be continued from the new position
		int reachedEnd = !player->sync.skip.readFrame && !WORK_OBSOLETE(player, readGeneration);
		if (reachedEnd) {
			if (HAS_STREAM(player, audio)) {
				PacketHolder * packetHolder = createPacketHolder(NULL, 1, player->sync.generation);
				if (packetHolder) {
					blockingQueueAdd(&player->audio.packetQueue, packetHolder);
					player->audio.finished = 0;
				}
			}
			if (HAS_STREAM(player, video)) {
				PacketHolder * packetHolder = createPacketHolder(NULL, 1, player->sync.generation);
				if (packetHolder) {
					blockingQueueAdd(&player->video.packetQueue, packetHolder);
					player->video.finished = 0;
				}
			}
		}
		pthread_mutex_unlock(&player->decode.packets.flowMutex);
		if (reachedEnd && readResult == AVERROR_EOF) {
			pthread_mutex_lock(&player->file.controlMutex);
			int complete = isFileCompleteLocked(player);
			pthread_mutex_unlock(&player->file.controlMutex);
			if (complete && player->decode.packets.maxPacketEndMs > 0) {
				// The whole file is read, so the last packet defines a real duration.
				// It fixes truncated files (e.g. WebM) with longer declared duration.
				updateDuration(player, env, player->decode.packets.maxPacketEndMs);
			}
		}
		pthread_mutex_lock(&player->play.finishMutex);
		if (WORK_OBSOLETE(player, readGeneration)) {
			// Seek happened after reading had stopped, don't mark packets as finished
			pthread_mutex_unlock(&player->play.finishMutex);
			continue;
		}
		player->decode.packets.finished = 1;
		int needSendFinishMessage = 1;
		while (!player->meta.interrupt && player->decode.packets.finished) {
			if (needSendFinishMessage &&
					(player->audio.finished || !HAS_STREAM(player, audio)) &&
					(player->video.finished || !HAS_STREAM(player, video))) {
				needSendFinishMessage = 0;
				sendMessage(player, env, BRIDGE_MESSAGE_PLAYBACK_COMPLETE);
			}
			pthread_cond_wait(&player->play.finishCond, &player->play.finishMutex);
		}
		pthread_mutex_unlock(&player->play.finishMutex);
	}
	av_packet_free(&packet);
	(*loadJavaVM)->DetachCurrentThread(loadJavaVM);
	return NULL;
}

typedef struct ProbeData ProbeData;

struct ProbeData {
	Player * player;
	int64_t position;
	int64_t total;
};

static int probeReadData(void * opaque, uint8_t * buf, int bufSize) {
	ProbeData * probeData = opaque;
	if (probeData->player->meta.interrupt) {
		return AVERROR_EXIT;
	}
	if (probeData->position >= probeData->total) {
		return AVERROR_EOF;
	}
	int64_t available = probeData->total - probeData->position;
	int count = bufSize > available ? (int) available : bufSize;
	ssize_t result = pread64(probeData->player->file.fd, buf, count, probeData->position);
	if (result > 0) {
		probeData->position += result;
		return (int) result;
	}
	return result == 0 ? AVERROR_EOF : AVERROR(errno);
}

static int64_t probeSeekData(void * opaque, int64_t offset, int whence) {
	ProbeData * probeData = opaque;
	whence &= ~AVSEEK_FORCE;
	if (whence == AVSEEK_SIZE) {
		return probeData->total;
	}
	int64_t position = whence == SEEK_SET ? offset : whence == SEEK_CUR ? probeData->position + offset
			: whence == SEEK_END ? probeData->total + offset : -1;
	if (position < 0) {
		return -1;
	}
	probeData->position = position;
	return position;
}

static void * performDurationProbe(void * data) {
	// Reads all packets of the complete file in a separate context to find out a real duration.
	// Some files (truncated WebM, files with broken headers) declare wrong duration, so seek bar
	// shows wrong length and playback seems to stop or hang before the end.
	Player * player = (Player *) data;
	JNIEnv * env = NULL;
	(*loadJavaVM)->AttachCurrentThread(loadJavaVM, &env, NULL);
	ProbeData probeData;
	probeData.player = player;
	probeData.position = 0;
	pthread_mutex_lock(&player->file.controlMutex);
	probeData.total = player->file.total;
	pthread_mutex_unlock(&player->file.controlMutex);
	int64_t maxEnd = -1;
	int completed = 0;
	int contextBufferSize = 32 * 1024;
	uint8_t * contextBuffer = av_malloc(contextBufferSize);
	AVIOContext * ioContext = contextBuffer ? avio_alloc_context(contextBuffer, contextBufferSize, 0,
			&probeData, &probeReadData, NULL, &probeSeekData) : NULL;
	AVFormatContext * formatContext = ioContext ? avformat_alloc_context() : NULL;
	AVPacket * packet = av_packet_alloc();
	if (!ioContext) {
		av_free(contextBuffer);
	}
	if (formatContext && packet) {
		formatContext->pb = ioContext;
		if (avformat_open_input(&formatContext, "", player->av.format->iformat, NULL) == 0) {
			while (!player->meta.interrupt) {
				int result = av_read_frame(formatContext, packet);
				if (result < 0) {
					completed = result == AVERROR_EOF;
					break;
				}
				if ((packet->stream_index == player->av.audioStreamIndex ||
						packet->stream_index == player->av.videoStreamIndex) &&
						packet->stream_index < (int) formatContext->nb_streams) {
					int64_t timestamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
					if (timestamp != AV_NOPTS_VALUE) {
						AVStream * stream = formatContext->streams[packet->stream_index];
						int64_t end = timestampToMs(timestamp + max64(packet->duration, 0), stream->time_base)
								- player->av.startTimeMs;
						maxEnd = max64(maxEnd, end);
					}
				}
				av_packet_unref(packet);
			}
			avformat_close_input(&formatContext);
		} else {
			formatContext = NULL;
		}
	}
	if (formatContext) {
		avformat_free_context(formatContext);
	}
	if (ioContext) {
		av_freep(&ioContext->buffer);
		avio_context_free(&ioContext);
	}
	av_packet_free(&packet);
	if (completed && !player->meta.interrupt && maxEnd > 0) {
		updateDuration(player, env, maxEnd);
	}
	(*loadJavaVM)->DetachCurrentThread(loadJavaVM);
	return NULL;
}

static void maybeStartDurationProbeLocked(Player * player) {
	// Called with file.controlMutex locked
	if (player->av.initialized && player->av.durationProbe.required && !player->av.durationProbe.started &&
			!player->meta.interrupt && isFileCompleteLocked(player)) {
		player->av.durationProbe.started = 1;
		if (pthread_create(&player->av.durationProbe.thread, NULL, &performDurationProbe, player) == 0) {
			player->av.durationProbe.threadStarted = 1;
		}
	}
}

static void releasePlayerSurface(Player * player) {
	if (player->video.window) {
		ANativeWindow_release(player->video.window);
		player->video.window = NULL;
	}
}

static void setPlayerSurfaceLocked(JNIEnv * env, Player * player, jobject surface) {
	if (surface) {
		player->video.window = ANativeWindow_fromSurface(env, surface);
		if (!player->video.window) {
			return;
		}
		int format = ANativeWindow_getFormat(player->video.window);
		AVCodecContext * context = GET_CONTEXT(player, video);
		int width;
		int height;
		getOutputSize(context->width, context->height, &width, &height);
		if (!player->video.bufferQueue) {
			int videoFormat = -1;
			switch (format) {
				case WINDOW_FORMAT_RGBA_8888:
				case WINDOW_FORMAT_RGBX_8888: {
					videoFormat = AV_PIX_FMT_RGBA;
					break;
				}
				case WINDOW_FORMAT_RGB_565: {
					videoFormat = AV_PIX_FMT_RGB565LE;
					break;
				}
				case WINDOW_FORMAT_YV12: {
					videoFormat = AV_PIX_FMT_YUV420P;
					break;
				}
			}
			if (videoFormat >= 0) {
				int videoBufferSize = getVideoBufferSize(videoFormat, width, height);
				BufferQueue * bufferQueue = malloc(sizeof(BufferQueue));
				uint8_t * lastBufferData = malloc(videoBufferSize > 0 ? videoBufferSize : 1);
				if (bufferQueue && lastBufferData) {
					player->video.format = videoFormat;
					bufferQueueInit(bufferQueue, videoBufferSize, 3);
					pthread_mutex_lock(&player->video.queueMutex);
					player->video.bufferQueue = bufferQueue;
					pthread_mutex_unlock(&player->video.queueMutex);
					player->video.lastBuffer.data = lastBufferData;
					player->video.lastBuffer.size = videoBufferSize;
					if (videoFormat == AV_PIX_FMT_RGBA) {
						// RGBA_8888 "black" buffer
						int count = 4 * width * height;
						memset(player->video.lastBuffer.data, 0x00, count);
						for (int i = 3; i < count; i += 4) {
							player->video.lastBuffer.data[i] = 0xff;
						}
					} else if (videoFormat == AV_PIX_FMT_RGB565LE) {
						// RGB_565 "black" buffer
						memset(player->video.lastBuffer.data, 0x00, 2 * width * height);
					} else if (videoFormat == AV_PIX_FMT_YUV420P) {
						// YV12 "black" buffer
						memset(player->video.lastBuffer.data, 0, width * height);
						memset(player->video.lastBuffer.data + width * height, 0x7f, width * height / 2);
					}
					pthread_cond_broadcast(&player->video.sleepCond);
				} else {
					free(bufferQueue);
					free(lastBufferData);
				}
			}
		}
		if (player->video.lastBuffer.width >= 0) {
			width = player->video.lastBuffer.width;
		}
		if (player->video.lastBuffer.height >= 0) {
			height = player->video.lastBuffer.height;
		}
		ANativeWindow_setBuffersGeometry(player->video.window, width, height, format);
		if (player->video.lastBuffer.data) {
			drawWindow(player, player->video.lastBuffer.data, width, height, width, height, env);
		}
	}
}

static int bufferReadData(void * opaque, uint8_t * buf, int bufSize) {
	int result = AVERROR_EOF;
	Player * player = opaque;
	pthread_mutex_lock(&player->file.controlMutex);
	// Own position is used instead of file descriptor offset: the descriptor is shared with duration probe
	int64_t offset = player->file.position;
	LOG("read data from=%" PRId64 " size=%d range=[%" PRId64 "-%" PRId64 "/%" PRId64 "]",
		offset, bufSize, player->file.start, player->file.end, player->file.total);
	int request = 1;
	while (1) {
		if (player->meta.interrupt || player->file.cancelSeek) {
			result = AVERROR_EXIT;
			break;
		}
		if (player->file.total >= 0 && offset >= player->file.total) {
			result = AVERROR_EOF;
			break;
		}
		if (offset >= player->file.start && offset < player->file.end) {
			int64_t maxCount64 = player->file.end - offset;
			int maxCount = bufSize > maxCount64 ? (int) maxCount64 : bufSize;
			ssize_t count = pread64(player->file.fd, buf, maxCount, offset);
			if (count > 0) {
				player->file.position = offset + count;
				result = (int) count;
			} else {
				result = count == 0 ? AVERROR_EOF : AVERROR(errno);
			}
			break;
		}
		if (request) {
			request = 0;
			Bridge * bridge = findBridge(player);
			if (bridge) {
				LOG("read data request");
				(*bridge->env)->CallVoidMethod(bridge->env, player->bridge.native, bridge->methodOnSeek, offset);
			}
		}
		LOG("read data wait");
		pthread_cond_wait(&player->file.controlCond, &player->file.controlMutex);
	}
	LOG("read data result size=%d", result);
	pthread_mutex_unlock(&player->file.controlMutex);
	return result;
}

static int64_t bufferSeekData(void * opaque, int64_t offset, int whence) {
	int64_t result = -1;
	LOG("seek data offset=%" PRId64 " whence=%d", offset, whence);
	Player * player = opaque;
	pthread_mutex_lock(&player->file.controlMutex);
	whence &= ~AVSEEK_FORCE;
	if (whence == AVSEEK_SIZE) {
		result = player->file.total >= 0 ? player->file.total : -1;
	} else {
		int64_t position = -1;
		if (whence == SEEK_SET) {
			position = offset;
		} else if (whence == SEEK_CUR) {
			position = player->file.position + offset;
		} else if (whence == SEEK_END && player->file.total >= 0) {
			position = player->file.total + offset;
		}
		if (position >= 0) {
			player->file.position = position;
			result = position;
		}
	}
	LOG("seek data result offset=%" PRId64, result);
	pthread_mutex_unlock(&player->file.controlMutex);
	return result;
}

static Player * createPlayer() {
	Player * player = malloc(sizeof(Player));
	if (!player) {
		return NULL;
	}
	memset(player, 0, sizeof(Player));
	player->file.fd = -1;
	player->file.total = -1;
	player->av.audioStreamIndex = INDEX_NO_STREAM;
	player->av.videoStreamIndex = INDEX_NO_STREAM;
	player->av.videoFrameDurationMs = 40;
	player->video.useLibyuv = -1;
	player->video.lastLibyuv = -1;
	player->video.lastBuffer.width = -1;
	player->video.lastBuffer.height = -1;
	player->sync.audioEndPosition = -1;
	sparseArrayInit(&player->bridge.array, 4);
	pthread_mutex_init(&player->bridge.mutex, NULL);
	pthread_mutex_init(&player->file.controlMutex, NULL);
	pthread_cond_init(&player->file.controlCond, NULL);
	pthread_mutex_init(&player->decode.packets.readMutex, NULL);
	pthread_cond_init(&player->decode.packets.flowCond, NULL);
	pthread_mutex_init(&player->decode.packets.flowMutex, NULL);
	pthread_mutex_init(&player->decode.audio.frameMutex, NULL);
	pthread_mutex_init(&player->decode.video.frameMutex, NULL);
	pthread_cond_init(&player->play.finishCond, NULL);
	pthread_mutex_init(&player->play.finishMutex, NULL);
	pthread_cond_init(&player->audio.sleepCond, NULL);
	pthread_cond_init(&player->audio.bufferCond, NULL);
	pthread_mutex_init(&player->audio.sleepBufferMutex, NULL);
	pthread_cond_init(&player->video.sleepCond, NULL);
	pthread_mutex_init(&player->video.sleepDrawMutex, NULL);
	pthread_cond_init(&player->video.queueCond, NULL);
	pthread_mutex_init(&player->video.queueMutex, NULL);
	blockingQueueInit(&player->audio.packetQueue);
	blockingQueueInit(&player->video.packetQueue);
	blockingQueueInit(&player->audio.bufferQueue);
	return player;
}

#define NEED_RESAMPLE_NO 0
#define NEED_RESAMPLE_MAY_48000 1
#define NEED_RESAMPLE_FORCE_44100 2

jlong preInit(UNUSED JNIEnv * env, jint fd) {
	Player * player = createPlayer();
	if (!player) {
		close(fd);
		return 0;
	}
	player->file.fd = fd;
	return (jlong) (long) player;
}

static const AVCodec * findSoftwareDecoder(enum AVCodecID id) {
	// Device (MediaCodec) decoders are selected explicitly, a software one is required here
	const AVCodec * codec = avcodec_find_decoder(id);
	if (codec && (codec->capabilities & AV_CODEC_CAP_HARDWARE)) {
		codec = NULL;
		void * iterator = NULL;
		const AVCodec * next;
		while ((next = av_codec_iterate(&iterator))) {
			if (next->id == id && av_codec_is_decoder(next) && !(next->capabilities & AV_CODEC_CAP_HARDWARE)) {
				codec = next;
				break;
			}
		}
	}
	return codec;
}

static int findBestStream(AVFormatContext * formatContext, enum AVMediaType type, const AVCodec ** outCodec) {
	// The first suitable stream is preferred: not a cover picture, has a decoder, marked as default.
	// Otherwise MP4/MKV files with cover art or with unsupported first audio track play without picture or sound.
	int bestIndex = INDEX_NO_STREAM;
	int bestScore = -1;
	const AVCodec * bestCodec = NULL;
	for (int i = 0; i < (int) formatContext->nb_streams; i++) {
		AVStream * stream = formatContext->streams[i];
		if (stream->codecpar->codec_type != type || (stream->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
			continue;
		}
		const AVCodec * codec = findSoftwareDecoder(stream->codecpar->codec_id);
		int score = (codec ? 4 : 0) + (stream->disposition & AV_DISPOSITION_DEFAULT ? 2 : 0) +
				(type != AVMEDIA_TYPE_VIDEO || stream->codecpar->width > 0 ? 1 : 0);
		if (score > bestScore) {
			bestIndex = i;
			bestScore = score;
			bestCodec = codec;
		}
	}
	*outCodec = bestCodec;
	return bestIndex;
}

static int normalizeRotation(double clockwise) {
	if (isnan(clockwise) || isinf(clockwise)) {
		return 0;
	}
	double angle = fmod(clockwise, 360.0);
	long quarters = lround(angle / 90.0);
	if (fabs(angle - quarters * 90.0) > 1.0) {
		// Not a rotation by right angle, ignore it
		return 0;
	}
	return (int) (((quarters % 4) + 4) % 4) * 90;
}

static const int32_t * getDisplayMatrix(AVStream * stream) {
#if FFMPEG_NEW_API
	const AVPacketSideData * sideData = av_packet_side_data_get(stream->codecpar->coded_side_data,
			stream->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
	return sideData && sideData->size >= 9 * sizeof(int32_t) ? (const int32_t *) sideData->data : NULL;
#else
	int size = 0;
	const int32_t * displayMatrix = (const int32_t *) av_stream_get_side_data(stream,
			AV_PKT_DATA_DISPLAYMATRIX, &size);
	return displayMatrix && size >= 9 * (int) sizeof(int32_t) ? displayMatrix : NULL;
#endif
}

static int getStreamRotation(AVStream * stream) {
	const int32_t * displayMatrix = getDisplayMatrix(stream);
	if (displayMatrix) {
		double determinant = (double) displayMatrix[0] * displayMatrix[4] -
				(double) displayMatrix[1] * displayMatrix[3];
		if (determinant <= 0) {
			// Mirrored video, rotation can't be applied correctly
			return 0;
		}
		// FFmpeg returns counterclockwise angle
		return normalizeRotation(-av_display_rotation_get(displayMatrix));
	}
	AVDictionaryEntry * entry = av_dict_get(stream->metadata, "rotate", NULL, 0);
	if (entry && entry->value) {
		char * end = NULL;
		double angle = strtod(entry->value, &end);
		if (end != entry->value) {
			return normalizeRotation(angle);
		}
	}
	return 0;
}

static int64_t getStreamDurationMs(AVStream * stream) {
	if (stream && stream->duration != AV_NOPTS_VALUE && stream->duration > 0) {
		return timestampToMs(stream->duration, stream->time_base);
	}
	return -1;
}

static AVCodecContext * openVideoContext(const AVCodec * codec, AVStream * stream, int multithreaded) {
	AVCodecContext * context = avcodec_alloc_context3(codec);
	if (!context || avcodec_parameters_to_context(context, stream->codecpar) < 0) {
		avcodec_free_context(&context);
		return NULL;
	}
	context->pkt_timebase = stream->time_base;
	if (multithreaded && av_codec_is_decoder(codec) && !(codec->capabilities & AV_CODEC_CAP_HARDWARE)) {
		int blacklistedCodec = strcmp(codec->name, "vp9") == 0; // image artifacts when use multithreading with this codec
		if (!blacklistedCodec) {
			context->thread_count = 0;
			if (codec->capabilities & AV_CODEC_CAP_FRAME_THREADS)
				context->thread_type = FF_THREAD_FRAME;
			else if (codec->capabilities & AV_CODEC_CAP_SLICE_THREADS)
				context->thread_type = FF_THREAD_SLICE;
			else
				context->thread_count = 1;
		}
	}
	if (avcodec_open2(context, codec, NULL) < 0) {
		avcodec_free_context(&context);
		return NULL;
	}
	return context;
}

// Returns NULL and the reason when device decoder can't or shouldn't be used
static const AVCodec * findHardwareVideoDecoder(AVCodecParameters * parameters, int hardwareDecoders,
		const char ** reason) {
	// MediaCodec decoders exist only in bundled FFmpeg build (scripts/build-ffmpeg.sh)
	const char * name = NULL;
	int decoder = 0;
	switch (parameters->codec_id) {
		case AV_CODEC_ID_H264: name = "h264_mediacodec"; decoder = HARDWARE_DECODER_H264; break;
		case AV_CODEC_ID_HEVC: name = "hevc_mediacodec"; decoder = HARDWARE_DECODER_HEVC; break;
		case AV_CODEC_ID_VP9: name = "vp9_mediacodec"; decoder = HARDWARE_DECODER_VP9; break;
		case AV_CODEC_ID_AV1: name = "av1_mediacodec"; decoder = HARDWARE_DECODER_AV1; break;
		default: *reason = "not used for this codec"; return NULL;
	}
	if (!(hardwareDecoders & decoder)) {
		// MediaCodec would pick a software decoder (c2.android.*) which is slower than FFmpeg one
		*reason = "no device decoder for this codec";
		return NULL;
	}
	int format = parameters->format;
	if (format != AV_PIX_FMT_NONE && format != AV_PIX_FMT_YUV420P && format != AV_PIX_FMT_YUVJ420P) {
		// 10-bit and 4:2:2/4:4:4 streams are usually not supported by device decoders
		*reason = "not used for this pixel format";
		return NULL;
	}
	int64_t area = (int64_t) parameters->width * parameters->height;
	if (parameters->codec_id != AV_CODEC_ID_HEVC && parameters->codec_id != AV_CODEC_ID_AV1 && area < 1280 * 720) {
		// Software decoding is fast enough here and works with any stream
		*reason = "not needed for small video";
		return NULL;
	}
	const AVCodec * codec = avcodec_find_decoder_by_name(name);
	if (!codec) {
		*reason = "not supported by decoding libraries";
	}
	return codec;
}

void init(JNIEnv * env, jlong pointer, jobject nativeBridge, jboolean seekAnyFrame,
		  jboolean videoMultithreadedDecoding, jint hardwareDecoders) {
	Player * player = POINTER_CAST(pointer);
	player->meta.seekAnyFrame = !!seekAnyFrame;
	player->bridge.native = (*env)->NewGlobalRef(env, nativeBridge);
	obtainBridge(player, env);
	int contextBufferSize = 8 * 1024;
	uint8_t * contextBuffer = av_malloc(contextBufferSize);
	if (!contextBuffer) {
		player->meta.errorCode = ERROR_LOAD_IO;
		return;
	}
	AVIOContext * ioContext = avio_alloc_context(contextBuffer, contextBufferSize, 0, player,
			&bufferReadData, NULL, &bufferSeekData);
	if (!ioContext) {
		av_free(contextBuffer);
		player->meta.errorCode = ERROR_LOAD_IO;
		return;
	}
	AVFormatContext * formatContext = avformat_alloc_context();
	if (!formatContext) {
		av_free(ioContext->buffer);
		av_free(ioContext);
		player->meta.errorCode = ERROR_LOAD_FORMAT;
		return;
	}
	formatContext->pb = ioContext;
	LOG("start avformat_open_input");
	if (avformat_open_input(&formatContext, "", NULL, NULL) != 0) {
		avformat_close_input(&formatContext);
		av_free(ioContext->buffer);
		av_free(ioContext);
		player->meta.errorCode = ERROR_LOAD_FORMAT;
		return;
	}
	LOG("end avformat_open_input");
	player->av.format = formatContext;
	LOG("start avformat_find_stream_info");
	if (avformat_find_stream_info(formatContext, NULL) < 0) {
		player->meta.errorCode = ERROR_FIND_STREAM_INFO;
		return;
	}
	LOG("end avformat_find_stream_info");
	if (formatContext->start_time != AV_NOPTS_VALUE && formatContext->start_time > 0) {
		// Timestamps of some containers don't start from zero (MPEG-TS, cut files),
		// positions must be relative to the start to match duration and seek bar
		player->av.startTimeMs = formatContext->start_time / 1000;
	}
	const AVCodec * audioCodec = NULL;
	const AVCodec * videoCodec = NULL;
	int audioStreamIndex = findBestStream(formatContext, AVMEDIA_TYPE_AUDIO, &audioCodec);
	int videoStreamIndex = findBestStream(formatContext, AVMEDIA_TYPE_VIDEO, &videoCodec);
	if (videoStreamIndex == INDEX_NO_STREAM) {
		player->meta.errorCode = ERROR_FIND_STREAM;
		return;
	}
	AVStream * audioStream = audioStreamIndex != INDEX_NO_STREAM ? formatContext->streams[audioStreamIndex] : NULL;
	AVStream * videoStream = formatContext->streams[videoStreamIndex];
	if (!audioCodec) {
		audioStreamIndex = INDEX_NO_STREAM;
		audioStream = NULL;
	}
	const char * hardwareReason = NULL;
	const AVCodec * hardwareVideoCodec = findHardwareVideoDecoder(videoStream->codecpar, hardwareDecoders,
			&hardwareReason);
	if (!videoCodec && !hardwareVideoCodec) {
		player->meta.errorCode = ERROR_FIND_CODEC;
		return;
	}
	if (audioCodec) {
		AVCodecContext * audioContext = avcodec_alloc_context3(audioCodec);
		if (!audioContext || avcodec_parameters_to_context(audioContext, audioStream->codecpar) < 0) {
			avcodec_free_context(&audioContext);
			player->meta.errorCode = ERROR_OPEN_CODEC;
			return;
		}
		audioContext->pkt_timebase = audioStream->time_base;
		if (avcodec_open2(audioContext, audioCodec, NULL) < 0) {
			avcodec_free_context(&audioContext);
			player->meta.errorCode = ERROR_OPEN_CODEC;
			return;
		}
		player->av.audioStreamIndex = audioStreamIndex;
		player->av.audioContext = audioContext;
	}
	{
		int multithreaded = !!videoMultithreadedDecoding;
		AVCodecContext * videoContext = NULL;
		if (hardwareVideoCodec) {
			setHardwareStatus(player, NULL, 1, 0);
			videoContext = openVideoContext(hardwareVideoCodec, videoStream, 0);
			player->av.videoHardware = videoContext != NULL;
			setHardwareStatus(player, videoContext ? "waiting for the first frame"
					: "device decoder can't be opened", 0, !videoContext);
			LOGP("hardware decoder %s: %s", hardwareVideoCodec->name, videoContext ? "opened" : "failed");
		} else {
			setHardwareStatus(player, hardwareReason, 0, 0);
		}
		if (!videoContext && videoCodec) {
			videoContext = openVideoContext(videoCodec, videoStream, multithreaded);
		}
		if (!videoContext) {
			player->meta.errorCode = ERROR_OPEN_CODEC;
			return;
		}
		player->av.videoSoftwareCodec = videoCodec;
		player->av.videoMultithreaded = multithreaded;
		player->av.videoStreamIndex = videoStreamIndex;
		player->av.videoContext = videoContext;
	}
	{
		AVCodecContext * videoContext = player->av.videoContext;
		player->av.rotation = getStreamRotation(videoStream);
		int displayWidth = videoContext->width;
		int displayHeight = videoContext->height;
		AVRational sampleAspectRatio = av_guess_sample_aspect_ratio(formatContext, videoStream, NULL);
		if (displayWidth > 0 && sampleAspectRatio.num > 0 && sampleAspectRatio.den > 0 &&
				sampleAspectRatio.num != sampleAspectRatio.den) {
			// Anamorphic video, e.g. DVD rips
			int64_t width = av_rescale(displayWidth, sampleAspectRatio.num, sampleAspectRatio.den);
			if (width > 0 && width <= 8 * displayWidth) {
				displayWidth = (int) width;
			}
		}
		player->av.displayWidth = displayWidth;
		player->av.displayHeight = displayHeight;
		AVRational frameRate = av_guess_frame_rate(formatContext, videoStream, NULL);
		if (frameRate.num > 0 && frameRate.den > 0) {
			player->av.videoFrameDurationMs = max64(1000LL * frameRate.den / frameRate.num, 1);
		}
	}
	{
		int64_t declaredDuration = formatContext->duration != AV_NOPTS_VALUE && formatContext->duration > 0
				? formatContext->duration / 1000 : -1;
		int64_t streamDuration = max64(getStreamDurationMs(audioStream), getStreamDurationMs(videoStream));
		player->av.durationMs = declaredDuration > 0 ? declaredDuration : max64(streamDuration, 0);
		// Matroska/WebM streams usually have no own duration, so declared duration can't be verified
		// until the whole file is read
		player->av.durationProbe.required = streamDuration <= 0 || declaredDuration <= 0 ||
				llabs(declaredDuration - streamDuration) > DURATION_TOLERANCE_MS;
	}
	if (audioStream) {
		SLresult result;
		int success = 0;
		int channels = AUDIO_OUTPUT_CHANNELS;
		int channelMask = SL_SPEAKER_FRONT_LEFT | SL_SPEAKER_FRONT_RIGHT;
		const SLInterfaceID volumeIds[] = {SL_IID_VOLUME};
		const SLboolean volumeRequired[] = {SL_BOOLEAN_FALSE};
		result = (*slEngine)->CreateOutputMix(slEngine, &player->audio.sl.outputMix, 1, volumeIds, volumeRequired);
		if (result != SL_RESULT_SUCCESS) {
			LOGP("SLES CreateOutputMix: result=%d", (int) result);
			goto HANDLE_SL_INIT_ERROR;
		}
		result = (*player->audio.sl.outputMix)->Realize(player->audio.sl.outputMix, SL_BOOLEAN_FALSE);
		if (result != SL_RESULT_SUCCESS) {
			LOGP("SLES outputMix.Realize: result=%d", (int) result);
			goto HANDLE_SL_INIT_ERROR;
		}
		SLDataLocator_AndroidSimpleBufferQueue locatorQueue = {SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, 2};
		SLDataFormat_PCM formatPCM = {SL_DATAFORMAT_PCM, channels, 0, SL_PCMSAMPLEFORMAT_FIXED_16,
				SL_PCMSAMPLEFORMAT_FIXED_16, channelMask, SL_BYTEORDER_LITTLEENDIAN};
		SLDataSource dataSource = {&locatorQueue, &formatPCM};
		SLDataLocator_OutputMix locatorOutputMix = {SL_DATALOCATOR_OUTPUTMIX, player->audio.sl.outputMix};
		SLDataSink dataSink = {&locatorOutputMix, NULL};
		const SLInterfaceID queueIds[] = {SL_IID_ANDROIDSIMPLEBUFFERQUEUE};
		const SLboolean queueRequired[] = {SL_BOOLEAN_TRUE};
		int needResampleSR = NEED_RESAMPLE_NO;
		int slSampleRate = 0;
		int sampleRate = player->av.audioContext->sample_rate;
		// HE-AAC with implicit SBR reports its core rate (e.g. 22050) after the decoder is opened,
		// while decoded frames have the doubled rate already probed by avformat_find_stream_info
		if (audioStream->codecpar->sample_rate > sampleRate) {
			sampleRate = audioStream->codecpar->sample_rate;
		}
		switch (sampleRate) {
			case 8000: slSampleRate = SL_SAMPLINGRATE_8; break;
			case 11025: slSampleRate = SL_SAMPLINGRATE_11_025; break;
			case 12000: slSampleRate = SL_SAMPLINGRATE_12; break;
			case 16000: slSampleRate = SL_SAMPLINGRATE_16; break;
			case 22050: slSampleRate = SL_SAMPLINGRATE_22_05; break;
			case 24000: slSampleRate = SL_SAMPLINGRATE_24; break;
			case 32000: slSampleRate = SL_SAMPLINGRATE_32; break;
			case 44100: slSampleRate = SL_SAMPLINGRATE_44_1; break;
			case 48000: slSampleRate = SL_SAMPLINGRATE_48; break;
			case 64000: slSampleRate = SL_SAMPLINGRATE_64; break;
			case 88200: slSampleRate = SL_SAMPLINGRATE_88_2; break;
			case 96000: slSampleRate = SL_SAMPLINGRATE_96; break;
			case 192000: slSampleRate = SL_SAMPLINGRATE_192; break;
			default: needResampleSR = NEED_RESAMPLE_MAY_48000;
		}
		while (1) {
			int mayRepeat = 1;
			if (needResampleSR == NEED_RESAMPLE_MAY_48000 && sampleRate > 0 && sampleRate % 48000 == 0) {
				slSampleRate = SL_SAMPLINGRATE_48;
			} else if (needResampleSR == NEED_RESAMPLE_MAY_48000 || needResampleSR == NEED_RESAMPLE_FORCE_44100) {
				slSampleRate = SL_SAMPLINGRATE_44_1;
				mayRepeat = 0;
			}
			formatPCM.samplesPerSec = slSampleRate;
			result = (*slEngine)->CreateAudioPlayer(slEngine, &player->audio.sl.player,
					&dataSource, &dataSink, 1, queueIds, queueRequired);
			LOGP("SLES CreateAudioPlayer: result=%d, sampleRate=%d", (int) result, slSampleRate / 1000);
			if (result == SL_RESULT_CONTENT_UNSUPPORTED && mayRepeat) {
				if (needResampleSR == NEED_RESAMPLE_NO) {
					needResampleSR = NEED_RESAMPLE_MAY_48000;
				} else if (needResampleSR == NEED_RESAMPLE_MAY_48000) {
					needResampleSR = NEED_RESAMPLE_FORCE_44100;
				}
			} else {
				break;
			}
		}
		if (result != SL_RESULT_SUCCESS) {
			player->audio.sl.player = NULL;
			goto HANDLE_SL_INIT_ERROR;
		}
		// Decoded audio is always resampled to the OpenSL rate, even if the decoder reports
		// different rate in frames (e.g. implicit HE-AAC signaling), so audio clock is always valid
		player->audio.outSampleRate = slSampleRate / 1000;
		result = (*player->audio.sl.player)->Realize(player->audio.sl.player, SL_BOOLEAN_FALSE);
		if (result != SL_RESULT_SUCCESS) {
			LOGP("SLES player.Realize: result=%d", (int) result);
			goto HANDLE_SL_INIT_ERROR;
		}
		result = (*player->audio.sl.player)->GetInterface(player->audio.sl.player,
				SL_IID_BUFFERQUEUE, &player->audio.sl.queue);
		if (result != SL_RESULT_SUCCESS) {
			LOGP("SLES player.GetInterface(SL_IID_BUFFERQUEUE): result=%d", (int) result);
			goto HANDLE_SL_INIT_ERROR;
		}
		result = (*player->audio.sl.player)->GetInterface(player->audio.sl.player,
				SL_IID_PLAY, &player->audio.sl.play);
		if (result != SL_RESULT_SUCCESS) {
			LOGP("SLES player.GetInterface(SL_IID_PLAY): result=%d", (int) result);
			goto HANDLE_SL_INIT_ERROR;
		}
		result = (*player->audio.sl.queue)->RegisterCallback(player->audio.sl.queue, audioPlayerCallback, player);
		if (result != SL_RESULT_SUCCESS) {
			LOGP("SLES player.RegisterCallback: result=%d", (int) result);
			goto HANDLE_SL_INIT_ERROR;
		}
		result = (*player->audio.sl.play)->SetPlayState(player->audio.sl.play, SL_PLAYSTATE_PLAYING);
		if (result != SL_RESULT_SUCCESS) {
			LOGP("SLES player.SetPlayState: result=%d", (int) result);
			goto HANDLE_SL_INIT_ERROR;
		}
		success = 1;
		HANDLE_SL_INIT_ERROR:
		if (!success) {
			if (player->audio.sl.player) {
				(*player->audio.sl.player)->Destroy(player->audio.sl.player);
				player->audio.sl.player = NULL;
			}
			player->audio.sl.queue = NULL;
			player->audio.sl.play = NULL;
			avcodec_free_context(&player->av.audioContext);
			player->av.audioContext = NULL;
			audioStreamIndex = INDEX_NO_STREAM;
			player->av.audioStreamIndex = INDEX_NO_STREAM;
			audioStream = NULL;
			audioCodec = NULL;
		}
	}
	if (pthread_create(&player->video.drawThread, NULL, &performDraw, player) != 0) {
		player->meta.errorCode = ERROR_START_THREAD;
		return;
	}
	player->video.drawThreadStarted = 1;
	if (audioStream) {
		if (pthread_create(&player->decode.audio.thread, NULL, &performDecodeAudio, player) != 0) {
			player->meta.errorCode = ERROR_START_THREAD;
			return;
		}
		player->decode.audio.threadStarted = 1;
	}
	if (pthread_create(&player->decode.video.thread, NULL, &performDecodeVideo, player) != 0) {
		player->meta.errorCode = ERROR_START_THREAD;
		return;
	}
	player->decode.video.threadStarted = 1;
	if (pthread_create(&player->decode.packets.thread, NULL, &performDecodePackets, player) != 0) {
		player->meta.errorCode = ERROR_START_THREAD;
		return;
	}
	player->decode.packets.threadStarted = 1;
	pthread_mutex_lock(&player->file.controlMutex);
	player->av.initialized = 1;
	maybeStartDurationProbeLocked(player);
	pthread_mutex_unlock(&player->file.controlMutex);
}

void destroy(JNIEnv * env, jlong pointer, jboolean initOnly) {
	Player * player = POINTER_CAST(pointer);
	if (!player) {
		return;
	}
	player->meta.interrupt = 1;
	condBroadcastLocked(&player->file.controlCond, &player->file.controlMutex);
	if (!!initOnly) {
		return;
	}

	blockingQueueInterrupt(&player->audio.packetQueue);
	blockingQueueInterrupt(&player->video.packetQueue);
	blockingQueueInterrupt(&player->audio.bufferQueue);

	condBroadcastLocked(&player->audio.sleepCond, &player->audio.sleepBufferMutex);
	condBroadcastLocked(&player->audio.bufferCond, &player->audio.sleepBufferMutex);
	condBroadcastLocked(&player->video.sleepCond, &player->video.sleepDrawMutex);
	condBroadcastLocked(&player->video.queueCond, &player->video.queueMutex);
	condBroadcastLocked(&player->play.finishCond, &player->play.finishMutex);
	condBroadcastLocked(&player->decode.packets.flowCond, &player->decode.packets.flowMutex);

	// Every started thread is joined here, even if initialization has failed in the middle
	if (player->decode.packets.threadStarted) {
		pthread_join(player->decode.packets.thread, NULL);
	}
	if (player->decode.audio.threadStarted) {
		pthread_join(player->decode.audio.thread, NULL);
	}
	if (player->decode.video.threadStarted) {
		pthread_join(player->decode.video.thread, NULL);
	}
	if (player->video.drawThreadStarted) {
		pthread_join(player->video.drawThread, NULL);
	}
	if (player->av.durationProbe.threadStarted) {
		pthread_join(player->av.durationProbe.thread, NULL);
	}
	// OpenSL callback may still use player state, so audio player must be destroyed
	// before mutexes and queues
	if (player->audio.sl.player) {
		(*player->audio.sl.player)->Destroy(player->audio.sl.player);
		player->audio.sl.player = NULL;
		player->audio.sl.queue = NULL;
		player->audio.sl.play = NULL;
	}
	if (player->audio.sl.outputMix) {
		(*player->audio.sl.outputMix)->Destroy(player->audio.sl.outputMix);
		player->audio.sl.outputMix = NULL;
	}

	pthread_mutex_destroy(&player->decode.packets.readMutex);
	pthread_mutex_destroy(&player->decode.packets.flowMutex);
	pthread_mutex_destroy(&player->decode.audio.frameMutex);
	pthread_mutex_destroy(&player->decode.video.frameMutex);
	pthread_mutex_destroy(&player->play.finishMutex);
	pthread_mutex_destroy(&player->audio.sleepBufferMutex);
	pthread_mutex_destroy(&player->video.sleepDrawMutex);
	pthread_mutex_destroy(&player->video.queueMutex);
	pthread_mutex_destroy(&player->file.controlMutex);
	pthread_cond_destroy(&player->decode.packets.flowCond);
	pthread_cond_destroy(&player->play.finishCond);
	pthread_cond_destroy(&player->audio.sleepCond);
	pthread_cond_destroy(&player->audio.bufferCond);
	pthread_cond_destroy(&player->video.sleepCond);
	pthread_cond_destroy(&player->video.queueCond);
	pthread_cond_destroy(&player->file.controlCond);

	blockingQueueDestroy(&player->audio.packetQueue, packetQueueFreeCallback);
	blockingQueueDestroy(&player->video.packetQueue, packetQueueFreeCallback);
	blockingQueueDestroy(&player->audio.bufferQueue, audioBufferQueueFreeCallback);
	if (player->video.bufferQueue) {
		bufferQueueDestroy(player->video.bufferQueue, videoBufferQueueFreeCallback);
		free(player->video.bufferQueue);
	}
	free(player->video.lastBuffer.data);

	// avcodec_free_context closes codecs, avcodec_close is removed in FFmpeg 8
	if (player->av.audioContext) {
		avcodec_free_context(&player->av.audioContext);
	}
	if (player->av.videoContext) {
		avcodec_free_context(&player->av.videoContext);
	}
	if (player->av.format) {
		AVIOContext * ioContext = player->av.format->pb;
		avformat_close_input(&player->av.format);
		if (ioContext) {
			av_free(ioContext->buffer);
			av_free(ioContext);
		}
	}
	if (player->audio.buffer) {
		audioBufferQueueFreeCallback(player->audio.buffer);
		player->audio.buffer = NULL;
	}
	releasePlayerSurface(player);
	sparseArrayDestroy(&player->bridge.array, free);
	pthread_mutex_destroy(&player->bridge.mutex);
	if (player->bridge.native) {
		(*env)->DeleteGlobalRef(env, player->bridge.native);
	}
	if (player->file.fd >= 0) {
		close(player->file.fd);
	}
	free(player);
}

jint getErrorCode(jlong pointer) {
	Player * player = POINTER_CAST(pointer);
	return player ? player->meta.errorCode : ERROR_LOAD_IO;
}

void getSummary(JNIEnv * env, jlong pointer, jintArray output) {
	Player * player = POINTER_CAST(pointer);
	// Coded width, coded height, audio, rotation (clockwise), display width, display height
	jint result[6];
	AVCodecContext * context = GET_CONTEXT(player, video);
	result[0] = context ? context->width : 0;
	result[1] = context ? context->height : 0;
	result[2] = HAS_STREAM(player, audio);
	result[3] = player->av.rotation;
	result[4] = player->av.displayWidth > 0 ? player->av.displayWidth : result[0];
	result[5] = player->av.displayHeight > 0 ? player->av.displayHeight : result[1];
	jsize length = (*env)->GetArrayLength(env, output);
	(*env)->SetIntArrayRegion(env, output, 0, length < 6 ? length : 6, result);
}

jlong getDuration(jlong pointer) {
	Player * player = POINTER_CAST(pointer);
	pthread_mutex_lock(&player->file.controlMutex);
	int64_t duration = player->av.durationMs;
	pthread_mutex_unlock(&player->file.controlMutex);
	return max64(duration, 0);
}

jlong getPosition(jlong pointer) {
	Player * player = POINTER_CAST(pointer);
	return max64(calculatePosition(player, 0), 0);
}

static int64_t getPacketPositionMs(Player * player, AVPacket * packet) {
	AVRational timeBase = player->av.format->streams[packet->stream_index]->time_base;
	return timestampToMs(packet->pts, timeBase) - player->av.startTimeMs;
}

void setPosition(JNIEnv * env, jlong pointer, jlong position) {
	Player * player = POINTER_CAST(pointer);
	if (position >= 0) {
		pthread_mutex_lock(&player->file.controlMutex);
		int64_t duration = player->av.durationMs;
		pthread_mutex_unlock(&player->file.controlMutex);
		if (duration > 0 && position > duration) {
			position = duration;
		}
		// Leave the call below even without variable declaration to init a bridge here
		obtainBridge(player, env);
		pthread_mutex_lock(&player->play.finishMutex);
		pthread_mutex_lock(&player->decode.packets.readMutex);
		pthread_mutex_lock(&player->decode.packets.flowMutex);
		pthread_mutex_lock(&player->decode.audio.frameMutex);
		pthread_mutex_lock(&player->decode.video.frameMutex);
		pthread_mutex_lock(&player->audio.sleepBufferMutex);
		pthread_mutex_lock(&player->video.sleepDrawMutex);
		pthread_mutex_lock(&player->video.queueMutex);
		player->sync.generation++;
		blockingQueueClear(&player->audio.packetQueue, packetQueueFreeCallback);
		blockingQueueClear(&player->video.packetQueue, packetQueueFreeCallback);
		blockingQueueClear(&player->audio.bufferQueue, audioBufferQueueFreeCallback);
		audioBufferQueueFreeCallback(player->audio.buffer);
		if (player->audio.sl.queue) {
			(*player->audio.sl.queue)->Clear(player->audio.sl.queue);
			player->audio.bufferNeedEnqueueAfterDecode = 1;
		}
		player->audio.buffer = NULL;
		if (player->video.bufferQueue) {
			bufferQueueClear(player->video.bufferQueue, videoBufferQueueFreeCallback);
		}
		if (HAS_STREAM(player, audio)) {
			avcodec_flush_buffers(GET_CONTEXT(player, audio));
		}
		if (HAS_STREAM(player, video)) {
			avcodec_flush_buffers(GET_CONTEXT(player, video));
		}
		if (player->meta.seekAnyFrame) {
			int64_t audioPosition = HAS_STREAM(player, audio) ? -1 : position;
			int64_t videoPosition = HAS_STREAM(player, video) ? -1 : position;
			AVPacket * packet = av_packet_alloc();
			for (int i = 1; packet && (audioPosition == -1 || videoPosition == -1); i++) {
				int64_t seekPosition = max64(position - i * i * 1000, 0);
				int64_t maxPosition = max64(position - (i - 1) * (i - 1) * 1000, 0);
				av_seek_frame(player->av.format, -1, (seekPosition + player->av.startTimeMs) * 1000,
						AVSEEK_FLAG_BACKWARD | AVSEEK_FLAG_ANY);
				while (1) {
					if (av_read_frame(player->av.format, packet) < 0) {
						break;
					}
					if (packet->pts != AV_NOPTS_VALUE) {
						int64_t * outPosition = NULL;
						if (packet->stream_index == player->av.audioStreamIndex) {
							outPosition = &audioPosition;
						} else if (packet->stream_index == player->av.videoStreamIndex) {
							outPosition = &videoPosition;
						}
						if (outPosition) {
							int64_t timestamp = getPacketPositionMs(player, packet);
							if (timestamp > maxPosition) {
								av_packet_unref(packet);
								break;
							}
							if (timestamp > *outPosition) {
								*outPosition = timestamp;
							}
						}
					}
					av_packet_unref(packet);
				}
				if (seekPosition <= 0) {
					break;
				}
			}
			av_packet_free(&packet);
			if (audioPosition == -1) {
				audioPosition = position;
			}
			if (videoPosition == -1) {
				videoPosition = position;
			}
			position = max64(min64(audioPosition, videoPosition), 0);
		}
		int64_t seekTimestamp = (position + player->av.startTimeMs) * 1000;
		if (av_seek_frame(player->av.format, -1, seekTimestamp, AVSEEK_FLAG_BACKWARD) < 0) {
			av_seek_frame(player->av.format, -1, seekTimestamp, 0);
		}
		player->decode.packets.finished = 0;
		player->audio.finished = 0;
		player->video.finished = 0;
		updateAudioPositionSurrogate(player, position, 1);
		player->sync.audioPosition = position;
		player->sync.videoPosition = position;
		player->sync.pausedPosition = position;
		player->sync.audioEndPosition = -1;
		player->sync.audioPositionNotSync = 1;
		player->sync.videoPositionNotSync = 1;
		player->sync.skip.readFrame = 1;
		player->sync.skip.drawWorkFrame = 1;
		player->sync.lastDrawTimeUs = 0;
		player->video.lateMs = 0;
		if (HAS_STREAM(player, video)) {
			sendMessage(player, env, BRIDGE_MESSAGE_START_SEEKING);
		}
		pthread_cond_broadcast(&player->play.finishCond);
		pthread_cond_broadcast(&player->decode.packets.flowCond);
		pthread_cond_broadcast(&player->audio.sleepCond);
		pthread_cond_broadcast(&player->audio.bufferCond);
		pthread_cond_broadcast(&player->video.sleepCond);
		pthread_cond_broadcast(&player->video.queueCond);
		pthread_mutex_unlock(&player->video.queueMutex);
		pthread_mutex_unlock(&player->video.sleepDrawMutex);
		pthread_mutex_unlock(&player->audio.sleepBufferMutex);
		pthread_mutex_unlock(&player->decode.video.frameMutex);
		pthread_mutex_unlock(&player->decode.audio.frameMutex);
		pthread_mutex_unlock(&player->decode.packets.flowMutex);
		pthread_mutex_unlock(&player->decode.packets.readMutex);
		pthread_mutex_unlock(&player->play.finishMutex);
	}
}

void setRange(jlong pointer, jlong start, jlong end, jlong total) {
	Player * player = POINTER_CAST(pointer);
	pthread_mutex_lock(&player->file.controlMutex);
	player->file.start = start;
	player->file.end = end;
	player->file.total = total;
	LOG("set range range=[%" PRId64 "-%" PRId64 "/%" PRId64 "]", player->file.start, player->file.end, player->file.total);
	pthread_cond_broadcast(&player->file.controlCond);
	maybeStartDurationProbeLocked(player);
	pthread_mutex_unlock(&player->file.controlMutex);
}

void setCancelSeek(jlong pointer, jboolean cancelSeek) {
	Player * player = POINTER_CAST(pointer);
	pthread_mutex_lock(&player->file.controlMutex);
	player->file.cancelSeek = !!cancelSeek;
	pthread_cond_broadcast(&player->file.controlCond);
	pthread_mutex_unlock(&player->file.controlMutex);
}

void setPlaying(jlong pointer, jboolean playing) {
	Player * player = POINTER_CAST(pointer);
	playing = !!playing;
	if (player->play.playing != playing) {
		LOG("switch playing %d", playing);
		pthread_mutex_lock(&player->play.finishMutex);
		if (playing) {
			updateAudioPositionSurrogate(player, player->sync.pausedPosition, 1);
		} else {
			player->sync.pausedPosition = calculatePosition(player, 1);
		}
		player->play.playing = playing;
		pthread_cond_broadcast(&player->play.finishCond);
		pthread_mutex_unlock(&player->play.finishMutex);
		if (HAS_STREAM(player, audio)) {
			pthread_mutex_lock(&player->audio.sleepBufferMutex);
			(*player->audio.sl.play)->SetPlayState(player->audio.sl.play,
					playing ? SL_PLAYSTATE_PLAYING : SL_PLAYSTATE_PAUSED);
			if (playing && player->audio.bufferNeedEnqueueAfterDecode
					&& blockingQueueCount(&player->audio.bufferQueue) > 0) {
				// Queue count checked to free from obligation to handle audio finish flag
				enqueueAudioBuffer(player);
			}
			pthread_mutex_unlock(&player->audio.sleepBufferMutex);
		}
	}
}

void setSurface(JNIEnv * env, jlong pointer, jobject surface) {
	Player * player = POINTER_CAST(pointer);
	pthread_mutex_lock(&player->video.sleepDrawMutex);
	releasePlayerSurface(player);
	setPlayerSurfaceLocked(env, player, surface);
	pthread_mutex_unlock(&player->video.sleepDrawMutex);
}
jintArray getCurrentFrame(JNIEnv * env, jlong pointer, jintArray dimensions) {
	Player * player = POINTER_CAST(pointer);
	pthread_mutex_lock(&player->video.sleepDrawMutex);
	uint8_t * buffer = player->video.lastBuffer.data;
	int sourceWidth = player->video.lastBuffer.width;
	int sourceHeight = player->video.lastBuffer.height;
	int destWidth = sourceWidth;
	int destHeight = sourceHeight;
	int maxDimension = 1000;
	if (destWidth > maxDimension || destHeight > maxDimension) {
		int sampleHorizontal = (destWidth + maxDimension - 1) / maxDimension;
		int sampleVertical = (destHeight + maxDimension - 1) / maxDimension;
		int sample = sampleHorizontal > sampleVertical ? sampleHorizontal : sampleVertical;
		if (sample >= 2) {
			destWidth = (destWidth + sample - 1) / sample;
			destHeight = (destHeight + sample - 1) / sample;
		}
	}
	(*env)->SetIntArrayRegion(env, dimensions, 0, 1, &destWidth);
	(*env)->SetIntArrayRegion(env, dimensions, 1, 1, &destHeight);
	jintArray result = 0;
	int success = 0;
	if (buffer != 0 && destWidth > 0 && destHeight > 0) {
		if (player->video.format != AV_PIX_FMT_RGB565LE && player->video.format != AV_PIX_FMT_YUV420P
				&& player->video.format != AV_PIX_FMT_RGBA) {
			goto RESULT;
		}
		result = (*env)->NewIntArray(env, destWidth * destHeight);
		if (!result) {
			goto RESULT;
		}
		struct SwsContext * scaleContext = sws_getContext(sourceWidth, sourceHeight, player->video.format,
				destWidth, destHeight, AV_PIX_FMT_BGRA, SWS_FAST_BILINEAR, NULL, NULL, NULL);
		if (!scaleContext) {
			goto RESULT;
		}
		uint8_t * newBuffer = (*env)->GetPrimitiveArrayCritical(env, result, NULL);
		if (!newBuffer) {
			goto SWS_FREE_CONTEXT;
		}
		uint8_t * newData[4] = {newBuffer, 0, 0, 0};
		int newLinesize[4] = {4 * destWidth, 0, 0, 0};
		if (player->video.format == AV_PIX_FMT_RGBA) {
			if (player->video.lastBuffer.size < 4 * sourceWidth * sourceHeight) {
				goto RELEASE_PRIMITIVE_ARRAY;
			}
			const uint8_t * const oldData[4] = {buffer, 0, 0, 0};
			int oldLinesize[4] = {4 * sourceWidth, 0, 0, 0};
			sws_scale(scaleContext, oldData, oldLinesize, 0, sourceHeight, newData, newLinesize);
		} else if (player->video.format == AV_PIX_FMT_RGB565LE) {
			if (player->video.lastBuffer.size < 2 * sourceWidth * sourceHeight) {
				goto RELEASE_PRIMITIVE_ARRAY;
			}
			const uint8_t * const oldData[4] = {buffer, 0, 0, 0};
			int oldLinesize[4] = {2 * sourceWidth, 0, 0, 0};
			sws_scale(scaleContext, oldData, oldLinesize, 0, sourceHeight, newData, newLinesize);
		} else if (player->video.format == AV_PIX_FMT_YUV420P) {
			if (player->video.lastBuffer.size < sourceWidth * sourceHeight * 3 / 2) {
				goto RELEASE_PRIMITIVE_ARRAY;
			}
			const uint8_t * const oldData[4] = {buffer, buffer + sourceWidth * sourceHeight +
					sourceWidth * sourceHeight / 4, buffer + sourceWidth * sourceHeight, 0};
			int oldLinesize[4] = {sourceWidth, sourceWidth / 2, sourceWidth / 2, 0};
			sws_scale(scaleContext, oldData, oldLinesize, 0, sourceHeight, newData, newLinesize);
		}
		success = 1;
		RELEASE_PRIMITIVE_ARRAY:
		(*env)->ReleasePrimitiveArrayCritical(env, result, newBuffer, 0);
		SWS_FREE_CONTEXT:
		sws_freeContext(scaleContext);
	}
	RESULT:
	pthread_mutex_unlock(&player->video.sleepDrawMutex);
	if (!success && result) {
		(*env)->DeleteLocalRef(env, result);
		result = 0;
	}
	return result;
}

static jstring newUtfStringSafe(JNIEnv * env, char * string) {
    // Fixes "input is not valid Modified UTF-8" error
    if (string) {
        int length = strlen(string);
        jbyteArray array = (*env)->NewByteArray(env, length);
        (*env)->SetByteArrayRegion(env, array, 0, length, (void *) string);
        jclass class = (*env)->FindClass(env, "java/lang/String");
        jmethodID constructor = (*env)->GetMethodID(env, class, "<init>", "([B)V");
        jstring result = (*env)->NewObject(env, class, constructor, array);
        (*env)->DeleteLocalRef(env, array);
        return result;
    }
    return 0;
}

jobjectArray getMetadata(JNIEnv * env, jlong pointer) {
	char buffer[24];
	Player * player = POINTER_CAST(pointer);
	int entries = av_dict_count(player->av.format->metadata);
	if (HAS_STREAM(player, video)) {
		// Format, decoder, codec, width, height, frame rate, pixel format, canvas format, libyuv, rotation,
		// hardware decoding
		entries += 11;
	}
	if (HAS_STREAM(player, audio)) {
		// Format, codec, channels, sample rate
		entries += 4;
	}
	jobjectArray result = (*env)->NewObjectArray(env, 2 * entries, (*env)->FindClass(env, "java/lang/String"), NULL);
	int index = 0;
	if (HAS_STREAM(player, video)) {
		AVStream * videoStream = GET_STREAM(player, video);
		AVCodecContext * videoContext = GET_CONTEXT(player, video);
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "video_format"));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env,
				videoContext->codec->long_name));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "video_decoder"));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, videoContext->codec->name));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "video_codec"));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env,
				avcodec_get_name(videoContext->codec_id)));
		sprintf(buffer, "%d", player->av.rotation);
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "rotation"));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, buffer));
		sprintf(buffer, "%d", videoContext->width);
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "width"));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, buffer));
		sprintf(buffer, "%d", videoContext->height);
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "height"));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, buffer));
		AVRational frameRate = av_guess_frame_rate(player->av.format, videoStream, NULL);
		sprintf(buffer, "%.3lf", frameRate.num > 0 && frameRate.den > 0 ? av_q2d(frameRate) : 0.0);
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "frame_rate"));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, buffer));
		const AVPixFmtDescriptor * pixFmtDesctiptor = av_pix_fmt_desc_get(videoContext->pix_fmt);
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "pixel_format"));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env,
				pixFmtDesctiptor ? pixFmtDesctiptor->name : "Unknown"));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "surface_format"));
		int format = player->video.window ? ANativeWindow_getFormat(player->video.window) : -1;
		switch (format) {
			case WINDOW_FORMAT_RGBA_8888: {
				(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "RGBA 8888"));
				break;
			}
			case WINDOW_FORMAT_RGBX_8888: {
				(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "RGBX 8888"));
				break;
			}
			case WINDOW_FORMAT_RGB_565: {
				(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "RGB 565"));
				break;
			}
			case WINDOW_FORMAT_YV12: {
				(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "YV12"));
				break;
			}
			default: {
				(*env)->SetObjectArrayElement(env, result, index++, NULL);
				break;
			}
		}
		// Converter is chosen by measurement only when frames are not scaled, otherwise the last used one is shown
		int useLibyuv = player->video.useLibyuv >= 0 ? player->video.useLibyuv : player->video.lastLibyuv;
		char conversion[128];
		int convertedFrames = player->video.convertedFrames;
		int droppedFrames = player->video.droppedFrames;
		if (convertedFrames > 0) {
			// Output size and the number of frames which were not shown explain how heavy video is played
			snprintf(conversion, sizeof(conversion), "%s%s, %dx%d, skipped %d of %d",
					useLibyuv == 1 ? "libyuv" : "libswscale", player->video.outputHalved ? " + box 1/2" : "",
					player->video.outputWidth, player->video.outputHeight,
					droppedFrames, convertedFrames + droppedFrames);
		} else {
			snprintf(conversion, sizeof(conversion), "%s",
					useLibyuv == 1 ? "libyuv" : useLibyuv == 0 ? "libswscale" : "Unknown");
		}
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "frame_conversion"));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, conversion));
		char hardware[2 * HARDWARE_ERROR_LENGTH];
		pthread_mutex_lock(&hardwareLogMutex);
		const char * status = player->av.videoHardwareStatus;
		snprintf(hardware, sizeof(hardware), "%s%s%s", status ? status : "Unknown",
				player->av.videoHardwareError[0] ? ": " : "", player->av.videoHardwareError);
		pthread_mutex_unlock(&hardwareLogMutex);
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "hardware_decoding"));
		(*env)->SetObjectArrayElement(env, result, index++, newUtfStringSafe(env, hardware));
	}
	if (HAS_STREAM(player, audio)) {
		AVCodecContext * audioContext = GET_CONTEXT(player, audio);
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "audio_format"));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env,
				audioContext->codec->long_name));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "audio_codec"));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env,
				avcodec_get_name(audioContext->codec_id)));
#if FFMPEG_NEW_API
		sprintf(buffer, "%d", audioContext->ch_layout.nb_channels);
#else
		sprintf(buffer, "%d", audioContext->channels);
#endif
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "channels"));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, buffer));
		sprintf(buffer, "%d", audioContext->sample_rate);
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, "sample_rate"));
		(*env)->SetObjectArrayElement(env, result, index++, (*env)->NewStringUTF(env, buffer));
	}
	AVDictionaryEntry * entry = NULL;
	while ((entry = av_dict_get(player->av.format->metadata, "", entry, AV_DICT_IGNORE_SUFFIX))) {
		(*env)->SetObjectArrayElement(env, result, index++, newUtfStringSafe(env, entry->key));
		(*env)->SetObjectArrayElement(env, result, index++, newUtfStringSafe(env, entry->value));
	}
	return result;
}

void initLibs(JavaVM * javaVM) {
	loadJavaVM = javaVM;
	// MediaCodec decoders of FFmpeg require Java VM. Symbol exists only in FFmpeg built with --enable-jni,
	// so it's resolved dynamically to keep compatibility with libraries from the extension.
	void * avcodec = dlopen("libavcodec.so", RTLD_NOW);
	if (avcodec) {
		void * symbol = dlsym(avcodec, "av_jni_set_java_vm");
		int (* setJavaVM)(void *, void *) = NULL;
		// Copying avoids object to function pointer cast which is not allowed in ISO C
		memcpy(&setJavaVM, &symbol, sizeof(setJavaVM));
		if (setJavaVM) {
			setJavaVM(javaVM, NULL);
		}
	}
	av_log_set_callback(logCallback);
	SLObjectItf engineObject;
	slCreateEngine(&engineObject, 0, NULL, 0, NULL, NULL);
	(*engineObject)->Realize(engineObject, SL_BOOLEAN_FALSE);
	(*engineObject)->GetInterface(engineObject, SL_IID_ENGINE, &slEngine);
}

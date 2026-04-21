// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include "video-decoder.h"

#include <jni.h>

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <android/native_window_jni.h>

#include <string.h>

#include <android/log.h>
#include <pthread.h>
#include <inttypes.h>

#define DLOG(...) __android_log_print(ANDROID_LOG_INFO, "ChiakiDbg", __VA_ARGS__)
#define INPUT_BUFFER_TIMEOUT_MS 10

static void *android_chiaki_video_decoder_output_thread_func(void *user);

ChiakiErrorCode android_chiaki_video_decoder_init(AndroidChiakiVideoDecoder *decoder, ChiakiLog *log, int32_t target_width, int32_t target_height, ChiakiCodec codec)
{
	decoder->log = log;
	decoder->codec = NULL;
	decoder->window = NULL;
	decoder->timestamp_cur = 0;
	decoder->target_width = target_width;
	decoder->target_height = target_height;
	decoder->target_codec = codec;
	decoder->shutdown_output = false;

	DLOG("init enter decoder=%p log=%p target=%dx%d codec=%d tid=%lu",
		(void *)decoder, (void *)log, (int)target_width, (int)target_height, (int)codec,
		(unsigned long)pthread_self());

	ChiakiErrorCode err = chiaki_mutex_init(&decoder->codec_mutex, false);

	DLOG("init exit decoder=%p mutex=%p err=%d tid=%lu",
		(void *)decoder, (void *)&decoder->codec_mutex, (int)err,
		(unsigned long)pthread_self());

	return err;
}

static void kill_decoder(AndroidChiakiVideoDecoder *decoder)
{
	chiaki_mutex_lock(&decoder->codec_mutex);
	decoder->shutdown_output = true;
	ssize_t codec_buf_index = AMediaCodec_dequeueInputBuffer(decoder->codec, 1000);
	if(codec_buf_index >= 0)
	{
		CHIAKI_LOGI(decoder->log, "Video Decoder sending EOS buffer");
		AMediaCodec_queueInputBuffer(decoder->codec, (size_t)codec_buf_index, 0, 0, decoder->timestamp_cur++, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
		AMediaCodec_stop(decoder->codec);
		chiaki_mutex_unlock(&decoder->codec_mutex);
		chiaki_thread_join(&decoder->output_thread, NULL);
	}
	else
	{
		CHIAKI_LOGE(decoder->log, "Failed to get input buffer for shutting down Video Decoder!");
		AMediaCodec_stop(decoder->codec);
		chiaki_mutex_unlock(&decoder->codec_mutex);
	}
	AMediaCodec_delete(decoder->codec);
	decoder->codec = NULL;
	decoder->shutdown_output = false;
}
void android_chiaki_video_decoder_fini(AndroidChiakiVideoDecoder *decoder)
{
	DLOG("fini enter decoder=%p mutex=%p codec=%p window=%p shutdown=%d tid=%lu",
		(void *)decoder,
		(void *)&decoder->codec_mutex,
		(void *)decoder->codec,
		(void *)decoder->window,
		(int)decoder->shutdown_output,
		(unsigned long)pthread_self());

	if(decoder->codec)
		kill_decoder(decoder);

	DLOG("fini before mutex_fini decoder=%p mutex=%p codec=%p window=%p tid=%lu",
		(void *)decoder,
		(void *)&decoder->codec_mutex,
		(void *)decoder->codec,
		(void *)decoder->window,
		(unsigned long)pthread_self());

	chiaki_mutex_fini(&decoder->codec_mutex);

	DLOG("fini exit decoder=%p tid=%lu",
		(void *)decoder,
		(unsigned long)pthread_self());
}


void android_chiaki_video_decoder_set_surface(AndroidChiakiVideoDecoder *decoder, JNIEnv *env, jobject surface)
{
	DLOG("set_surface enter decoder=%p mutex=%p codec=%p window=%p surface=%p shutdown=%d tid=%lu",
		(void *)decoder,
		(void *)&decoder->codec_mutex,
		(void *)decoder->codec,
		(void *)decoder->window,
		(void *)surface,
		(int)decoder->shutdown_output,
		(unsigned long)pthread_self());

	chiaki_mutex_lock(&decoder->codec_mutex);

	DLOG("set_surface locked decoder=%p codec=%p window=%p surface=%p tid=%lu",
		(void *)decoder,
		(void *)decoder->codec,
		(void *)decoder->window,
		(void *)surface,
		(unsigned long)pthread_self());

	if(!surface)
	{
		DLOG("set_surface null surface decoder=%p codec=%p window=%p tid=%lu",
			(void *)decoder,
			(void *)decoder->codec,
			(void *)decoder->window,
			(unsigned long)pthread_self());

		if(decoder->codec)
		{
			DLOG("set_surface null surface -> kill_decoder decoder=%p codec=%p tid=%lu",
				(void *)decoder,
				(void *)decoder->codec,
				(unsigned long)pthread_self());
			kill_decoder(decoder);
			CHIAKI_LOGI(decoder->log, "Decoder shut down after surface was removed");
		}

		DLOG("set_surface null surface unlock decoder=%p tid=%lu",
			(void *)decoder,
			(unsigned long)pthread_self());
		chiaki_mutex_unlock(&decoder->codec_mutex);
		return;
	}

	if(decoder->codec)
	{
#if __ANDROID_API__ >= 23
		DLOG("set_surface swap existing decoder=%p codec=%p old_window=%p tid=%lu",
			(void *)decoder,
			(void *)decoder->codec,
			(void *)decoder->window,
			(unsigned long)pthread_self());

		CHIAKI_LOGI(decoder->log, "Video decoder already initialized, swapping surface");
		ANativeWindow *new_window = ANativeWindow_fromSurface(env, surface);

		DLOG("set_surface new_window=%p decoder=%p tid=%lu",
			(void *)new_window,
			(void *)decoder,
			(unsigned long)pthread_self());

		AMediaCodec_setOutputSurface(decoder->codec, new_window);
		ANativeWindow_release(decoder->window);
		decoder->window = new_window;
#else
		CHIAKI_LOGE(decoder->log, "Video Decoder already initialized");
#endif
		goto beach;
	}

	decoder->window = ANativeWindow_fromSurface(env, surface);

	DLOG("set_surface created window decoder=%p window=%p tid=%lu",
		(void *)decoder,
		(void *)decoder->window,
		(unsigned long)pthread_self());

	const char *mime = chiaki_codec_is_h265(decoder->target_codec) ? "video/hevc" : "video/avc";
	CHIAKI_LOGI(decoder->log, "Initializing decoder with mime %s", mime);

	decoder->codec = AMediaCodec_createDecoderByType(mime);

	DLOG("set_surface created codec decoder=%p codec=%p mime=%s tid=%lu",
		(void *)decoder,
		(void *)decoder->codec,
		mime,
		(unsigned long)pthread_self());

	if(!decoder->codec)
	{
		CHIAKI_LOGE(decoder->log, "Failed to create AMediaCodec for mime type %s", mime);
		goto error_surface;
	}

	AMediaFormat *format = AMediaFormat_new();
	AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, mime);
	AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, decoder->target_width);
	AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, decoder->target_height);

	DLOG("set_surface configure codec=%p window=%p w=%d h=%d tid=%lu",
		(void *)decoder->codec,
		(void *)decoder->window,
		(int)decoder->target_width,
		(int)decoder->target_height,
		(unsigned long)pthread_self());

	media_status_t r = AMediaCodec_configure(decoder->codec, format, decoder->window, NULL, 0);
	if(r != AMEDIA_OK)
	{
		CHIAKI_LOGE(decoder->log, "AMediaCodec_configure() failed: %d", (int)r);
		AMediaFormat_delete(format);
		goto error_codec;
	}

	DLOG("set_surface start codec=%p tid=%lu",
		(void *)decoder->codec,
		(unsigned long)pthread_self());

	r = AMediaCodec_start(decoder->codec);
	AMediaFormat_delete(format);
	if(r != AMEDIA_OK)
	{
		CHIAKI_LOGE(decoder->log, "AMediaCodec_start() failed: %d", (int)r);
		goto error_codec;
	}

	ChiakiErrorCode err = chiaki_thread_create(&decoder->output_thread, android_chiaki_video_decoder_output_thread_func, decoder);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		CHIAKI_LOGE(decoder->log, "Failed to create output thread for AMediaCodec");
		goto error_codec;
	}

	DLOG("set_surface output thread created decoder=%p codec=%p thread=%p tid=%lu",
		(void *)decoder,
		(void *)decoder->codec,
		(void *)&decoder->output_thread,
		(unsigned long)pthread_self());

	goto beach;

error_codec:
	DLOG("set_surface error_codec decoder=%p codec=%p window=%p tid=%lu",
		(void *)decoder,
		(void *)decoder->codec,
		(void *)decoder->window,
		(unsigned long)pthread_self());
	AMediaCodec_delete(decoder->codec);
	decoder->codec = NULL;

error_surface:
	DLOG("set_surface error_surface decoder=%p window=%p tid=%lu",
		(void *)decoder,
		(void *)decoder->window,
		(unsigned long)pthread_self());
	ANativeWindow_release(decoder->window);
	decoder->window = NULL;

beach:
	DLOG("set_surface unlock decoder=%p codec=%p window=%p tid=%lu",
		(void *)decoder,
		(void *)decoder->codec,
		(void *)decoder->window,
		(unsigned long)pthread_self());
	chiaki_mutex_unlock(&decoder->codec_mutex);
}

bool android_chiaki_video_decoder_video_sample(
    uint8_t *buf,
    size_t buf_size,
    int32_t frames_lost,
    bool frame_recovered,
    void *user)
{
	(void)frames_lost;
	(void)frame_recovered;

	bool r = true;
	if(!user)
	{
		DLOG("video_sample NULL user buf_size=%zu tid=%lu",
			buf_size, (unsigned long)pthread_self());
		return false;
	}
	AndroidChiakiVideoDecoder *decoder = user;

	DLOG("video_sample enter user=%p decoder=%p mutex=%p codec=%p window=%p buf=%p buf_size=%zu shutdown=%d tid=%lu",
		user,
		(void *)decoder,
		decoder ? (void *)&decoder->codec_mutex : NULL,
		decoder ? (void *)decoder->codec : NULL,
		decoder ? (void *)decoder->window : NULL,
		(void *)buf,
		buf_size,
		decoder ? (int)decoder->shutdown_output : -1,
		(unsigned long)pthread_self());

	chiaki_mutex_lock(&decoder->codec_mutex);

	DLOG("video_sample locked decoder=%p codec=%p window=%p ts=%" PRIu64 " tid=%lu",
		(void *)decoder,
		(void *)decoder->codec,
		(void *)decoder->window,
		decoder->timestamp_cur,
		(unsigned long)pthread_self());

	if(!decoder->codec)
	{
		CHIAKI_LOGE(decoder->log, "Received video data, but decoder is not initialized!");
		goto beach;
	}

	while(buf_size > 0)
	{
		DLOG("video_sample dequeue decoder=%p codec=%p remaining=%zu tid=%lu",
			(void *)decoder,
			(void *)decoder->codec,
			buf_size,
			(unsigned long)pthread_self());

		ssize_t codec_buf_index = AMediaCodec_dequeueInputBuffer(decoder->codec, INPUT_BUFFER_TIMEOUT_MS * 1000);
		if(codec_buf_index < 0)
		{
			CHIAKI_LOGE(decoder->log, "Failed to get input buffer");
			r = false;
			goto beach;
		}

		size_t codec_buf_size;
		uint8_t *codec_buf = AMediaCodec_getInputBuffer(decoder->codec, (size_t)codec_buf_index, &codec_buf_size);
		size_t codec_sample_size = buf_size;
		if(codec_sample_size > codec_buf_size)
			codec_sample_size = codec_buf_size;

		memcpy(codec_buf, buf, codec_sample_size);
		media_status_t codec_r = AMediaCodec_queueInputBuffer(decoder->codec, (size_t)codec_buf_index, 0, codec_sample_size, decoder->timestamp_cur++, 0);
		if(codec_r != AMEDIA_OK)
			CHIAKI_LOGE(decoder->log, "AMediaCodec_queueInputBuffer() failed: %d", (int)codec_r);

		buf += codec_sample_size;
		buf_size -= codec_sample_size;
	}

beach:
	DLOG("video_sample exit decoder=%p codec=%p r=%d tid=%lu",
		(void *)decoder,
		(void *)decoder->codec,
		(int)r,
		(unsigned long)pthread_self());
	chiaki_mutex_unlock(&decoder->codec_mutex);
	return r;
}

static void *android_chiaki_video_decoder_output_thread_func(void *user)
{
	AndroidChiakiVideoDecoder *decoder = user;

	while(1)
	{
		AMediaCodecBufferInfo info;
		ssize_t status = AMediaCodec_dequeueOutputBuffer(decoder->codec, &info, -1);
		if(status >= 0)
		{
			AMediaCodec_releaseOutputBuffer(decoder->codec, (size_t)status, info.size != 0);
			if(info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM)
			{
				CHIAKI_LOGI(decoder->log, "AMediaCodec reported EOS");
				break;
			}
		}
		else
		{
			chiaki_mutex_lock(&decoder->codec_mutex);
			bool shutdown = decoder->shutdown_output;
			chiaki_mutex_unlock(&decoder->codec_mutex);
			if(shutdown)
			{
				CHIAKI_LOGI(decoder->log, "Video Decoder Output Thread detected shutdown after reported error");
				break;
			}
		}
	}

	CHIAKI_LOGI(decoder->log, "Video Decoder Output Thread exiting");

	return NULL;
}
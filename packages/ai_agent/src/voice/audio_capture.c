/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* audio_capture.c — Audio capture via the board-verified NxRecorder path.
 *
 * Gemini-S1 can record MICIN through:
 *   nxrecorder> device /dev/audio/pcm0c
 *   nxrecorder> recordraw /data/test_mic.pcm 1 16 16000 1
 *
 * The media_recorder source path fails at open time on this board image, so
 * AI Agent capture uses nxrecorder_recordinternal() and bridges its PCM output
 * through a FIFO to the simple open/start/read/close API. */

#include "voice/audio_capture.h"
#include "agent_config.h"

#include <errno.h>
#include <fcntl.h>
#include <nuttx/audio/audio.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <system/nxrecorder.h>
#include <unistd.h>

static const char* TAG = "audio_cap";

#define CAP_FIFO_PATH "/dev/voice_cap.pcm"
#define CAP_FIFO_OPEN_RETRY_US 20000
#define CAP_FIFO_OPEN_RETRIES 100

/* Audio gain multiplier to compensate for multi-channel DMIC mixing.
 * When board configures 6 DMIC channels but only 1 has a physical mic,
 * the mono mix dilutes the signal by ~6x. Set gain to compensate.
 * Configurable via CONFIG_AI_AGENT_AUDIO_CAPTURE_GAIN in Kconfig. */
#ifdef CONFIG_AI_AGENT_AUDIO_CAPTURE_GAIN
#define AGENT_AUDIO_CAPTURE_GAIN CONFIG_AI_AGENT_AUDIO_CAPTURE_GAIN
#else
#define AGENT_AUDIO_CAPTURE_GAIN 6
#endif

struct audio_capture {
    FAR struct nxrecorder_s* recorder;
    int fifo_fd;
    char fifo_path[96];
    const char* dev_path;
    unsigned int sample_rate;
    unsigned int channels;
    unsigned int bits_per_sample;
    int started;
};

static pthread_mutex_t s_active_lock = PTHREAD_MUTEX_INITIALIZER;
static audio_capture_t* s_active_capture;

static void audio_capture_force_close_active(void)
{
    pthread_mutex_lock(&s_active_lock);
    audio_capture_t* stale = s_active_capture;
    s_active_capture = NULL;
    pthread_mutex_unlock(&s_active_lock);

    if (!stale) {
        return;
    }

    syslog(LOG_WARNING, "[%s] force closing stale capture\n", TAG);
    if (stale->recorder) {
        audio_capture_stop_writer(stale);
        nxrecorder_release(stale->recorder);
        stale->recorder = NULL;
    }
    if (stale->fifo_fd >= 0) {
        close(stale->fifo_fd);
        stale->fifo_fd = -1;
    }
    unlink(stale->fifo_path);
    free(stale);
    usleep(100000);
}

static int audio_capture_open_fifo_reader(audio_capture_t* cap)
{
    for (int i = 0; i < CAP_FIFO_OPEN_RETRIES; i++) {
        cap->fifo_fd = open(cap->fifo_path, O_RDONLY | O_NONBLOCK);
        if (cap->fifo_fd >= 0) {
            break;
        }
        usleep(CAP_FIFO_OPEN_RETRY_US);
    }

    if (cap->fifo_fd < 0) {
        int err = errno;
        syslog(LOG_ERR, "[%s] open fifo reader failed: %d\n", TAG, err);
        printf("Audio capture start failed: open fifo reader %d\n", err);
        return -err;
    }

    return 0;
}

audio_capture_t* audio_capture_open(const char* dev_path,
    unsigned int sample_rate, unsigned int channels,
    unsigned int bits_per_sample)
{
    audio_capture_force_close_active();

    audio_capture_t* cap = calloc(1, sizeof(*cap));
    if (!cap) {
        return NULL;
    }

    cap->fifo_fd = -1;
    cap->dev_path = dev_path ? dev_path : AGENT_AUDIO_CAPTURE_DEV;
    cap->sample_rate = sample_rate;
    cap->channels = channels;
    cap->bits_per_sample = bits_per_sample;
    snprintf(cap->fifo_path, sizeof(cap->fifo_path), "%s", CAP_FIFO_PATH);

    cap->recorder = nxrecorder_create();
    if (!cap->recorder) {
        printf("Audio capture open failed: nxrecorder_create\n");
        free(cap);
        return NULL;
    }

    unlink(cap->fifo_path);
    int ret = mkfifo(cap->fifo_path, 0666);
    if (ret < 0) {
        int err = errno;
        syslog(LOG_ERR, "[%s] mkfifo %s failed: %d\n",
            TAG, cap->fifo_path, err);
        printf("Audio capture open failed: mkfifo %s %d\n",
            cap->fifo_path, err);
        nxrecorder_release(cap->recorder);
        free(cap);
        return NULL;
    }

    ret = audio_capture_open_fifo_reader(cap);
    if (ret < 0) {
        unlink(cap->fifo_path);
        nxrecorder_release(cap->recorder);
        free(cap);
        return NULL;
    }

    ret = nxrecorder_setdevice(cap->recorder, cap->dev_path);
    if (ret != OK) {
        syslog(LOG_ERR, "[%s] setdevice %s failed: %d\n",
            TAG, cap->dev_path, ret);
        printf("Audio capture open failed: nxrecorder_setdevice %s %d\n",
            cap->dev_path, ret);
        close(cap->fifo_fd);
        cap->fifo_fd = -1;
        unlink(cap->fifo_path);
        nxrecorder_release(cap->recorder);
        free(cap);
        return NULL;
    }

    syslog(LOG_INFO,
        "[%s] opened nxrecorder %s (%uHz %uch %ubit)\n",
        TAG, cap->dev_path, sample_rate, channels, bits_per_sample);

    pthread_mutex_lock(&s_active_lock);
    s_active_capture = cap;
    pthread_mutex_unlock(&s_active_lock);

    return cap;
}

int audio_capture_start(audio_capture_t* cap)
{
    if (!cap || !cap->recorder) {
        return -EINVAL;
    }

    if (cap->started) {
        return -EBUSY;
    }

    /* The reader is already open before the consumer thread can run.
     * NxRecorder can safely open its blocking FIFO writer here. */
    int ret = nxrecorder_setdevice(cap->recorder, cap->dev_path);
    if (ret != OK) {
        syslog(LOG_ERR, "[%s] setdevice %s failed: %d\n",
            TAG, cap->dev_path, ret);
        printf("Audio capture start failed: nxrecorder_setdevice %s %d\n",
            cap->dev_path, ret);
        close(cap->fifo_fd);
        cap->fifo_fd = -1;
        return ret;
    }

    ret = nxrecorder_recordinternal(cap->recorder,
        cap->fifo_path,
        AUDIO_FMT_PCM,
        (uint8_t)cap->channels,
        (uint8_t)cap->bits_per_sample,
        cap->sample_rate,
        1);
    if (ret != OK) {
        syslog(LOG_ERR, "[%s] nxrecorder start failed: %d\n", TAG, ret);
        printf("Audio capture start failed: nxrecorder_recordinternal %d\n", ret);
        close(cap->fifo_fd);
        cap->fifo_fd = -1;
        return ret;
    }

    cap->started = 1;
    syslog(LOG_INFO, "[%s] capture started via nxrecorder\n", TAG);
    return 0;
}

int audio_capture_stop_writer(audio_capture_t* cap)
{
    if (!cap || !cap->recorder) {
        return -EINVAL;
    }

    if (!cap->started) {
        return 0;
    }

    int ret = nxrecorder_stop(cap->recorder);
    cap->started = 0;
    return ret;
}

int audio_capture_read(audio_capture_t* cap, void* buf, size_t len)
{
    if (!cap || cap->fifo_fd < 0 || !buf || len == 0) {
        return -EINVAL;
    }

    ssize_t n;
    do {
        n = read(cap->fifo_fd, buf, len);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        return -errno;
    }

    /* Apply gain to compensate for multi-channel DMIC mixing.
     * When 6 DMIC channels are configured but only 1 has a physical mic,
     * the mono downmix dilutes the signal. Amplify to restore level. */
#if AGENT_AUDIO_CAPTURE_GAIN > 1
    if (n > 0) {
        int16_t* samples = (int16_t*)buf;
        int sample_count = (int)n / 2;

        for (int i = 0; i < sample_count; i++) {
            int32_t amplified = (int32_t)samples[i] * AGENT_AUDIO_CAPTURE_GAIN;

            if (amplified > 32767) {
                amplified = 32767;
            } else if (amplified < -32768) {
                amplified = -32768;
            }

            samples[i] = (int16_t)amplified;
        }
    }
#endif

    return (int)n;
}

void audio_capture_close(audio_capture_t* cap)
{
    if (!cap) {
        return;
    }

    pthread_mutex_lock(&s_active_lock);
    if (s_active_capture == cap) {
        s_active_capture = NULL;
    }
    pthread_mutex_unlock(&s_active_lock);

    if (cap->recorder) {
        audio_capture_stop_writer(cap);
        nxrecorder_release(cap->recorder);
        cap->recorder = NULL;
    }

    if (cap->fifo_fd >= 0) {
        close(cap->fifo_fd);
        cap->fifo_fd = -1;
    }

    unlink(cap->fifo_path);
    free(cap);
}

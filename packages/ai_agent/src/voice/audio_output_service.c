/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include "voice/audio_output_service.h"

#include "agent_config.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <mqueue.h>
#include <syslog.h>
#include <nuttx/audio/audio.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <system/nxplayer.h>
#include <time.h>
#include <unistd.h>

#define AUDIO_CMD_QUEUE "/ai_audio_cmd"
#define AUDIO_REPLY_PREFIX "/ai_r_"
#define AUDIO_OUT_DIR AGENT_DATA_DIR "/audio_out"
#define AUDIO_CMD_DEPTH 4
#define AUDIO_REPLY_DEPTH 2
#define AUDIO_QUEUE_SEND_MS 200
#define AUDIO_SERVICE_READY_MS 3000
#define AUDIO_START_DEADLINE_MS 3000
#define AUDIO_STOP_DEADLINE_MS 5000
#define AUDIO_MAX_PLAY_MS 120000
#define AUDIO_PATH_SIZE 256
#define AUDIO_REPLY_NAME_SIZE 40
#define AUDIO_IPC_VERSION 1

enum audio_opcode_e {
    AUDIO_OP_PING = 1,
    AUDIO_OP_SUBMIT,
    AUDIO_OP_SUSPEND,
    AUDIO_OP_RESUME,
    AUDIO_OP_QUERY,
};

struct audio_command_s {
    uint16_t version;
    uint16_t opcode;
    uint32_t capture_generation;
    uint64_t request_id;
    char reply_queue[AUDIO_REPLY_NAME_SIZE];
    char pcm_path[AUDIO_PATH_SIZE];
};

struct audio_reply_s {
    uint16_t version;
    uint16_t opcode;
    int32_t rc;
    struct audio_output_status_s status;
};

enum audio_event_kind_e {
    AUDIO_EVENT_STARTED = 1,
    AUDIO_EVENT_FINISHED,
    AUDIO_EVENT_STOP_DONE,
};

struct audio_event_s {
    uint16_t kind;
    uint16_t reserved;
    uint32_t play_generation;
    int32_t rc;
};

struct audio_runtime_s {
    mqd_t command_mq;
    mqd_t event_mq;
    char event_queue[32];
    struct audio_output_status_s status;
    FAR struct nxplayer_s* player;
    uint32_t play_generation;
    uint64_t start_deadline_ms;
    uint64_t play_deadline_ms;
    uint64_t stop_deadline_ms;
    bool start_replied;
    bool stop_inflight;
    bool finished_seen;
    bool stop_done_seen;
    bool suspend_requested;
    int finished_rc;
    char current_path[AUDIO_PATH_SIZE];
    struct audio_command_s current_command;
    bool pending_valid;
    struct audio_command_s pending_command;
    bool suspend_reply_valid;
    struct audio_command_s suspend_command;
};

struct audio_stop_work_s {
    FAR struct nxplayer_s* player;
    mqd_t event_mq;
    uint32_t play_generation;
};

static pthread_mutex_t g_service_lock = PTHREAD_MUTEX_INITIALIZER;
static pid_t g_service_pid = -1;
static uint32_t g_service_generation;
static atomic_uint_fast64_t g_request_sequence = 1;
static atomic_uint g_generation_sequence = 1;

static uint64_t audio_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static bool audio_pid_alive(pid_t pid)
{
    if (pid < 0) {
        return false;
    }
    if (kill(pid, 0) == 0) {
        return true;
    }
    return errno != ESRCH;
}

const char* audio_output_state_name(enum audio_output_state_e state)
{
    switch (state) {
    case AUDIO_OUTPUT_STOPPED:
        return "stopped";
    case AUDIO_OUTPUT_STARTING:
        return "starting";
    case AUDIO_OUTPUT_IDLE:
        return "idle";
    case AUDIO_OUTPUT_STARTING_PLAYBACK:
        return "starting_playback";
    case AUDIO_OUTPUT_PLAYING:
        return "playing";
    case AUDIO_OUTPUT_SUSPENDING:
        return "suspending";
    case AUDIO_OUTPUT_SUSPENDED:
        return "suspended";
    case AUDIO_OUTPUT_UNHEALTHY:
        return "unhealthy";
    default:
        return "unknown";
    }
}

uint64_t audio_output_next_request_id(void)
{
    return atomic_fetch_add(&g_request_sequence, 1);
}

static void audio_set_error(struct audio_runtime_s* runtime,
    const char* stage, int rc)
{
    runtime->status.last_rc = rc;
    strlcpy(runtime->status.last_stage, stage,
        sizeof(runtime->status.last_stage));
}

static void audio_send_reply(const struct audio_command_s* command,
    int rc, const struct audio_output_status_s* status)
{
    struct audio_reply_s reply;
    mqd_t mq;

    if (!command || command->reply_queue[0] == '\0') {
        return;
    }

    mq = mq_open(command->reply_queue, O_WRONLY | O_NONBLOCK);
    if (mq == (mqd_t)-1) {
        return;
    }

    memset(&reply, 0, sizeof(reply));
    reply.version = AUDIO_IPC_VERSION;
    reply.opcode = command->opcode;
    reply.rc = rc;
    if (status) {
        reply.status = *status;
    }
    mq_send(mq, (FAR const char*)&reply, sizeof(reply), 0);
    mq_close(mq);
}

static bool audio_path_valid(const char* path, off_t* size_out)
{
    struct stat st;
    size_t prefix_len = strlen(AUDIO_OUT_DIR "/");

    if (!path || strncmp(path, AUDIO_OUT_DIR "/", prefix_len) != 0
        || strstr(path + prefix_len, "..") != NULL
        || stat(path, &st) < 0 || !S_ISREG(st.st_mode)
        || st.st_size <= 0 || (st.st_size & 1) != 0) {
        return false;
    }
    if (size_out) {
        *size_out = st.st_size;
    }
    return true;
}

static void audio_player_event(FAR struct nxplayer_s* player,
    enum nxplayer_event_e event, int result, FAR void* arg)
{
    struct audio_runtime_s* runtime = arg;
    struct audio_event_s item;
    int saved_errno;

    (void)player;
    memset(&item, 0, sizeof(item));
    item.kind = event == NXPLAYER_EVENT_STARTED
        ? AUDIO_EVENT_STARTED
        : AUDIO_EVENT_FINISHED;
    item.play_generation = runtime->play_generation;
    item.rc = result;
    do {
        saved_errno = mq_send(runtime->event_mq,
            (FAR const char*)&item, sizeof(item), 0);
    } while (saved_errno < 0 && errno == EINTR);
}

static void* audio_stop_worker(void* arg)
{
    struct audio_stop_work_s* work = arg;
    struct audio_event_s event;

    memset(&event, 0, sizeof(event));
    event.kind = AUDIO_EVENT_STOP_DONE;
    event.play_generation = work->play_generation;
#ifndef CONFIG_AUDIO_EXCLUDE_STOP
    event.rc = nxplayer_stop(work->player);
#else
    event.rc = -ENOSYS;
#endif
    while (mq_send(work->event_mq, (FAR const char*)&event,
               sizeof(event), 0)
        < 0 && errno == EINTR)
        ;
    free(work);
    return NULL;
}

static int audio_begin_stop(struct audio_runtime_s* runtime,
    const char* stage)
{
    struct audio_stop_work_s* work;
    pthread_attr_t attr;
    pthread_t thread;
    int ret;

    if (!runtime->player || runtime->stop_inflight) {
        return 0;
    }

    work = calloc(1, sizeof(*work));
    if (!work) {
        return -ENOMEM;
    }
    work->player = runtime->player;
    work->event_mq = runtime->event_mq;
    work->play_generation = runtime->play_generation;

    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 4096);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    ret = pthread_create(&thread, &attr, audio_stop_worker, work);
    pthread_attr_destroy(&attr);
    if (ret != 0) {
        free(work);
        return -ret;
    }

    runtime->stop_inflight = true;
    runtime->stop_deadline_ms = audio_now_ms() + AUDIO_STOP_DEADLINE_MS;
    strlcpy(runtime->status.last_stage, stage,
        sizeof(runtime->status.last_stage));
    return 0;
}

static int audio_start_playback(struct audio_runtime_s* runtime,
    const struct audio_command_s* command);

static void audio_drop_pending(struct audio_runtime_s* runtime, int rc)
{
    if (!runtime->pending_valid) {
        return;
    }
    unlink(runtime->pending_command.pcm_path);
    audio_send_reply(&runtime->pending_command, rc, &runtime->status);
    memset(&runtime->pending_command, 0, sizeof(runtime->pending_command));
    runtime->pending_valid = false;
}

static void audio_finish_current(struct audio_runtime_s* runtime)
{
    struct audio_command_s next;
    bool have_next = false;
    int rc = runtime->finished_rc;

    if (!runtime->start_replied) {
        audio_send_reply(&runtime->current_command,
            rc == 0 ? -EIO : rc, &runtime->status);
    }
    if (runtime->player) {
        nxplayer_release(runtime->player);
        runtime->player = NULL;
    }
    if (runtime->current_path[0]) {
        unlink(runtime->current_path);
    }

    memset(runtime->current_path, 0, sizeof(runtime->current_path));
    memset(&runtime->current_command, 0, sizeof(runtime->current_command));
    runtime->status.request_id = 0;
    runtime->start_replied = false;
    runtime->stop_inflight = false;
    runtime->finished_seen = false;
    runtime->stop_done_seen = false;
    runtime->finished_rc = 0;

    if (rc != 0 && rc != -ECANCELED) {
        audio_set_error(runtime, "play_complete", rc);
    }

    if (runtime->suspend_requested) {
        runtime->status.state = AUDIO_OUTPUT_SUSPENDED;
        runtime->suspend_requested = false;
        if (runtime->suspend_reply_valid) {
            audio_send_reply(&runtime->suspend_command, 0, &runtime->status);
            runtime->suspend_reply_valid = false;
        }
        return;
    }

    runtime->status.state = AUDIO_OUTPUT_IDLE;
    if (runtime->pending_valid) {
        next = runtime->pending_command;
        runtime->pending_valid = false;
        memset(&runtime->pending_command, 0, sizeof(runtime->pending_command));
        have_next = true;
    }
    if (have_next) {
        audio_start_playback(runtime, &next);
    }
}

static int audio_start_playback(struct audio_runtime_s* runtime,
    const struct audio_command_s* command)
{
    off_t bytes;
    int ret;
    uint64_t duration_ms;

    if (!audio_path_valid(command->pcm_path, &bytes)) {
        unlink(command->pcm_path);
        audio_set_error(runtime, "validate", -EINVAL);
        audio_send_reply(command, -EINVAL, &runtime->status);
        return -EINVAL;
    }

    runtime->player = nxplayer_create();
    if (!runtime->player) {
        unlink(command->pcm_path);
        audio_set_error(runtime, "player_create", -ENOMEM);
        audio_send_reply(command, -ENOMEM, &runtime->status);
        return -ENOMEM;
    }

    runtime->play_generation++;
    runtime->current_command = *command;
    strlcpy(runtime->current_path, command->pcm_path,
        sizeof(runtime->current_path));
    runtime->status.request_id = command->request_id;
    runtime->status.state = AUDIO_OUTPUT_STARTING_PLAYBACK;
    runtime->start_replied = false;
    runtime->finished_seen = false;
    runtime->stop_done_seen = false;
    runtime->stop_inflight = false;
    nxplayer_set_event_callback(runtime->player, audio_player_event, runtime);

    ret = nxplayer_setdevice(runtime->player, AGENT_AUDIO_PLAYBACK_DEV);
    if (ret != OK) {
        audio_set_error(runtime, "setdevice", ret);
        runtime->finished_rc = ret;
        runtime->finished_seen = true;
        audio_finish_current(runtime);
        return ret;
    }

    ret = nxplayer_playraw(runtime->player, command->pcm_path,
        AUDIO_FMT_PCM, 0, AGENT_VOICE_CHANNELS, AGENT_VOICE_BITS,
        AGENT_VOICE_SAMPLE_RATE, AGENT_VOICE_CHANNELS);
    if (ret != OK) {
        audio_set_error(runtime, "play_start", ret);
        runtime->finished_rc = ret;
        runtime->finished_seen = true;
        audio_finish_current(runtime);
        return ret;
    }

    runtime->start_deadline_ms = audio_now_ms() + AUDIO_START_DEADLINE_MS;
    duration_ms = (uint64_t)bytes * 1000 / 32000 + 5000;
    if (duration_ms > AUDIO_MAX_PLAY_MS) {
        duration_ms = AUDIO_MAX_PLAY_MS;
    }
    runtime->play_deadline_ms = audio_now_ms() + duration_ms;
    return 0;
}

static void audio_handle_event(struct audio_runtime_s* runtime,
    const struct audio_event_s* event)
{
    if (event->play_generation != runtime->play_generation) {
        return;
    }
    switch (event->kind) {
    case AUDIO_EVENT_STARTED:
        if (runtime->status.state == AUDIO_OUTPUT_STARTING_PLAYBACK) {
            runtime->status.state = AUDIO_OUTPUT_PLAYING;
            runtime->start_replied = true;
            audio_set_error(runtime, "play_start", 0);
            audio_send_reply(&runtime->current_command, 0, &runtime->status);
        }
        break;
    case AUDIO_EVENT_FINISHED:
        runtime->finished_seen = true;
        if (event->rc != 0 || runtime->finished_rc == 0) {
            runtime->finished_rc = event->rc;
        }
        if (event->rc != 0) {
            audio_set_error(runtime, "play_complete", event->rc);
        }
        if (!runtime->stop_inflight || runtime->stop_done_seen) {
            audio_finish_current(runtime);
        }
        break;
    case AUDIO_EVENT_STOP_DONE:
        runtime->stop_done_seen = true;
        if (event->rc != 0) {
            audio_set_error(runtime, "stop", event->rc);
        }
        if (runtime->finished_seen) {
            audio_finish_current(runtime);
        }
        break;
    default:
        break;
    }
}

static void audio_handle_submit(struct audio_runtime_s* runtime,
    const struct audio_command_s* command)
{
    if (runtime->status.state == AUDIO_OUTPUT_SUSPENDED
        || runtime->status.state == AUDIO_OUTPUT_SUSPENDING) {
        unlink(command->pcm_path);
        audio_send_reply(command, -EBUSY, &runtime->status);
        return;
    }
    if (!runtime->player) {
        audio_start_playback(runtime, command);
        return;
    }
    audio_drop_pending(runtime, -ECANCELED);
    runtime->pending_command = *command;
    runtime->pending_valid = true;
    runtime->finished_rc = -ECANCELED;
    audio_begin_stop(runtime, "superseded");
}

static void audio_handle_suspend(struct audio_runtime_s* runtime,
    const struct audio_command_s* command)
{
    if (runtime->status.state == AUDIO_OUTPUT_SUSPENDED) {
        int ret = runtime->status.suspended_by_generation
                == command->capture_generation
            ? 0
            : -EBUSY;
        audio_send_reply(command, ret, &runtime->status);
        return;
    }

    runtime->status.suspended_by_generation = command->capture_generation;
    audio_drop_pending(runtime, -ECANCELED);
    if (!runtime->player) {
        runtime->status.state = AUDIO_OUTPUT_SUSPENDED;
        audio_send_reply(command, 0, &runtime->status);
        return;
    }

    runtime->status.state = AUDIO_OUTPUT_SUSPENDING;
    runtime->suspend_requested = true;
    runtime->finished_rc = -ECANCELED;
    runtime->suspend_command = *command;
    runtime->suspend_reply_valid = true;
    if (audio_begin_stop(runtime, "ptt_suspend") != 0) {
        runtime->suspend_requested = false;
        runtime->suspend_reply_valid = false;
        audio_send_reply(command, -EIO, &runtime->status);
    }
}

static void audio_handle_command(struct audio_runtime_s* runtime,
    const struct audio_command_s* command)
{
    if (command->version != AUDIO_IPC_VERSION) {
        audio_send_reply(command, -EPROTO, &runtime->status);
        return;
    }
    switch (command->opcode) {
    case AUDIO_OP_PING:
    case AUDIO_OP_QUERY:
        audio_send_reply(command, 0, &runtime->status);
        break;
    case AUDIO_OP_SUBMIT:
        audio_handle_submit(runtime, command);
        break;
    case AUDIO_OP_SUSPEND:
        audio_handle_suspend(runtime, command);
        break;
    case AUDIO_OP_RESUME:
        if (runtime->status.state != AUDIO_OUTPUT_SUSPENDED
            || runtime->status.suspended_by_generation
                != command->capture_generation) {
            audio_send_reply(command, -EPERM, &runtime->status);
        } else {
            runtime->status.suspended_by_generation = 0;
            runtime->status.state = AUDIO_OUTPUT_IDLE;
            audio_send_reply(command, 0, &runtime->status);
        }
        break;
    default:
        audio_send_reply(command, -ENOSYS, &runtime->status);
        break;
    }
}

/* Delete leftover TTS PCM/tmp files under AUDIO_OUT_DIR. Called once when a
 * fresh service task starts: files named tts_<gen>_<id>.pcm/.tmp from a prior
 * process/generation that crashed or was killed are orphaned (their owners are
 * gone), so a startup sweep prevents unbounded accumulation on flash. */
static void audio_output_sweep_residual(void)
{
    DIR* dir;
    struct dirent* ent;
    char path[128];
    int removed = 0;

    dir = opendir(AUDIO_OUT_DIR);
    if (!dir) {
        return; /* dir absent on first boot — nothing to sweep */
    }

    while ((ent = readdir(dir)) != NULL) {
        size_t len = strlen(ent->d_name);

        if (strncmp(ent->d_name, "tts_", 4) != 0) {
            continue;
        }
        if (len < 5 ||
            (strcmp(ent->d_name + len - 4, ".pcm") != 0 &&
             strcmp(ent->d_name + len - 4, ".tmp") != 0)) {
            continue;
        }

        snprintf(path, sizeof(path), AUDIO_OUT_DIR "/%s", ent->d_name);
        if (unlink(path) == 0) {
            removed++;
        }
    }

    closedir(dir);
    if (removed > 0) {
        syslog(LOG_INFO, "[ai_audio_out] swept %d residual PCM file(s)\n",
            removed);
    }
}

static int audio_output_task_main(int argc, char* argv[])
{
    struct audio_runtime_s runtime;
    struct mq_attr command_attr;
    struct mq_attr event_attr;
    struct audio_command_s command;
    struct audio_event_s event;
    unsigned int priority;

    (void)argc;
    (void)argv;
    memset(&runtime, 0, sizeof(runtime));
    runtime.command_mq = (mqd_t)-1;
    runtime.event_mq = (mqd_t)-1;
    runtime.status.state = AUDIO_OUTPUT_STARTING;
    runtime.status.service_pid = getpid();
    runtime.status.service_generation =
        atomic_fetch_add(&g_generation_sequence, 1);

    memset(&command_attr, 0, sizeof(command_attr));
    command_attr.mq_maxmsg = AUDIO_CMD_DEPTH;
    command_attr.mq_msgsize = sizeof(command);
    runtime.command_mq = mq_open(AUDIO_CMD_QUEUE,
        O_RDONLY | O_CREAT | O_EXCL | O_NONBLOCK, 0600, &command_attr);
    if (runtime.command_mq == (mqd_t)-1) {
        pthread_mutex_lock(&g_service_lock);
        if (g_service_pid == getpid()) {
            g_service_pid = -1;
        }
        pthread_mutex_unlock(&g_service_lock);
        return ERROR;
    }

    snprintf(runtime.event_queue, sizeof(runtime.event_queue),
        "/ai_ae_%d", getpid());
    mq_unlink(runtime.event_queue);
    memset(&event_attr, 0, sizeof(event_attr));
    event_attr.mq_maxmsg = AUDIO_CMD_DEPTH + 2;
    event_attr.mq_msgsize = sizeof(event);
    runtime.event_mq = mq_open(runtime.event_queue,
        O_RDWR | O_CREAT | O_EXCL | O_NONBLOCK, 0600, &event_attr);
    if (runtime.event_mq == (mqd_t)-1) {
        mq_close(runtime.command_mq);
        mq_unlink(AUDIO_CMD_QUEUE);
        pthread_mutex_lock(&g_service_lock);
        if (g_service_pid == getpid()) {
            g_service_pid = -1;
        }
        pthread_mutex_unlock(&g_service_lock);
        return ERROR;
    }

    pthread_mutex_lock(&g_service_lock);
    g_service_pid = getpid();
    g_service_generation = runtime.status.service_generation;
    pthread_mutex_unlock(&g_service_lock);
    runtime.status.state = AUDIO_OUTPUT_IDLE;

    /* Purge orphaned PCM/tmp files left by a prior crashed/killed generation. */
    audio_output_sweep_residual();

    while (1) {
        while (mq_receive(runtime.event_mq, (FAR char*)&event,
                   sizeof(event), &priority)
            == sizeof(event)) {
            audio_handle_event(&runtime, &event);
        }
        while (mq_receive(runtime.command_mq, (FAR char*)&command,
                   sizeof(command), &priority)
            == sizeof(command)) {
            audio_handle_command(&runtime, &command);
        }

        uint64_t now = audio_now_ms();
        if (runtime.player
            && runtime.status.state == AUDIO_OUTPUT_STARTING_PLAYBACK
            && now >= runtime.start_deadline_ms) {
            audio_set_error(&runtime, "play_start", -ETIMEDOUT);
            runtime.finished_rc = -ETIMEDOUT;
            audio_begin_stop(&runtime, "play_start_timeout");
        } else if (runtime.player
            && runtime.status.state == AUDIO_OUTPUT_PLAYING
            && now >= runtime.play_deadline_ms) {
            audio_set_error(&runtime, "play_complete", -ETIMEDOUT);
            runtime.finished_rc = -ETIMEDOUT;
            audio_begin_stop(&runtime, "play_timeout");
        }
        if (runtime.stop_inflight && now >= runtime.stop_deadline_ms) {
            runtime.status.state = AUDIO_OUTPUT_UNHEALTHY;
            audio_set_error(&runtime, "stop", -ETIMEDOUT);
            break;
        }
        usleep(10000);
    }

    mq_close(runtime.event_mq);
    mq_unlink(runtime.event_queue);
    mq_close(runtime.command_mq);
    mq_unlink(AUDIO_CMD_QUEUE);
    pthread_mutex_lock(&g_service_lock);
    if (g_service_pid == getpid()) {
        g_service_pid = -1;
        g_service_generation = 0;
    }
    pthread_mutex_unlock(&g_service_lock);
    return ERROR;
}

static int audio_request_raw(struct audio_command_s* command,
    struct audio_reply_s* reply, int timeout_ms, bool* sent_out)
{
    struct mq_attr attr;
    mqd_t reply_mq = (mqd_t)-1;
    mqd_t command_mq = (mqd_t)-1;
    uint64_t deadline;
    unsigned int priority;
    int ret = -ETIMEDOUT;
    bool sent = false;

    snprintf(command->reply_queue, sizeof(command->reply_queue),
        AUDIO_REPLY_PREFIX "%d_%08" PRIx32, getpid(),
        (uint32_t)command->request_id);
    mq_unlink(command->reply_queue);
    memset(&attr, 0, sizeof(attr));
    attr.mq_maxmsg = AUDIO_REPLY_DEPTH;
    attr.mq_msgsize = sizeof(*reply);
    reply_mq = mq_open(command->reply_queue,
        O_RDONLY | O_CREAT | O_EXCL | O_NONBLOCK, 0600, &attr);
    if (reply_mq == (mqd_t)-1) {
        ret = -errno;
        goto out;
    }

    command_mq = mq_open(AUDIO_CMD_QUEUE, O_WRONLY | O_NONBLOCK);
    if (command_mq == (mqd_t)-1) {
        ret = -errno;
        goto out;
    }

    deadline = audio_now_ms() + AUDIO_QUEUE_SEND_MS;
    while (mq_send(command_mq, (FAR const char*)command,
               sizeof(*command), 0)
        < 0) {
        if (errno != EAGAIN || audio_now_ms() >= deadline) {
            ret = errno == EAGAIN ? -EAGAIN : -errno;
            goto out;
        }
        usleep(5000);
    }
    sent = true;

    deadline = audio_now_ms() + (uint64_t)timeout_ms;
    while (audio_now_ms() < deadline) {
        ssize_t n = mq_receive(reply_mq, (FAR char*)reply,
            sizeof(*reply), &priority);
        if (n == sizeof(*reply)) {
            ret = reply->version == AUDIO_IPC_VERSION ? reply->rc : -EPROTO;
            goto out;
        }
        if (errno != EAGAIN && errno != EINTR) {
            ret = -errno;
            goto out;
        }
        usleep(5000);
    }

out:
    if (command_mq != (mqd_t)-1) {
        mq_close(command_mq);
    }
    if (reply_mq != (mqd_t)-1) {
        mq_close(reply_mq);
    }
    mq_unlink(command->reply_queue);
    if (sent_out) {
        *sent_out = sent;
    }
    return ret;
}

int audio_output_service_ensure_started(void)
{
    struct audio_command_s command;
    struct audio_reply_s reply;
    static char* const argv[] = { "ai_audio_out", NULL };
    uint64_t deadline;
    bool sent;
    int ret = -EIO;

    pthread_mutex_lock(&g_service_lock);
    if (audio_pid_alive(g_service_pid)) {
        pthread_mutex_unlock(&g_service_lock);
        memset(&command, 0, sizeof(command));
        memset(&reply, 0, sizeof(reply));
        command.version = AUDIO_IPC_VERSION;
        command.opcode = AUDIO_OP_PING;
        command.request_id = audio_output_next_request_id();
        ret = audio_request_raw(&command, &reply, 300, &sent);
        return ret;
    }

    if (g_service_pid >= 0) {
        g_service_pid = -1;
        g_service_generation = 0;
    }

    mq_unlink(AUDIO_CMD_QUEUE);
    g_service_pid = task_create("ai_audio_out", AGENT_VOICE_PRIO,
        AGENT_VOICE_STACK,
        audio_output_task_main, argv);
    if (g_service_pid < 0) {
        ret = -errno;
        pthread_mutex_unlock(&g_service_lock);
        return ret;
    }
    pthread_mutex_unlock(&g_service_lock);

    deadline = audio_now_ms() + AUDIO_SERVICE_READY_MS;
    do {
        memset(&command, 0, sizeof(command));
        memset(&reply, 0, sizeof(reply));
        command.version = AUDIO_IPC_VERSION;
        command.opcode = AUDIO_OP_PING;
        command.request_id = audio_output_next_request_id();
        ret = audio_request_raw(&command, &reply, 200, &sent);
        if (ret == 0) {
            pthread_mutex_lock(&g_service_lock);
            g_service_pid = reply.status.service_pid;
            g_service_generation = reply.status.service_generation;
            pthread_mutex_unlock(&g_service_lock);
            return 0;
        }
        usleep(20000);
    } while (audio_now_ms() < deadline);

    return ret;
}

int audio_output_prepare_paths(uint64_t request_id,
    char* tmp_path, size_t tmp_size, char* pcm_path, size_t pcm_size)
{
    uint32_t generation;
    int ret;

    if (!tmp_path || !pcm_path || tmp_size == 0 || pcm_size == 0) {
        return -EINVAL;
    }

    ret = audio_output_service_ensure_started();
    if (ret != 0) {
        return ret;
    }
    mkdir(AGENT_DATA_DIR, 0755);
    mkdir(AUDIO_OUT_DIR, 0755);
    pthread_mutex_lock(&g_service_lock);
    generation = g_service_generation;
    pthread_mutex_unlock(&g_service_lock);
    snprintf(tmp_path, tmp_size, AUDIO_OUT_DIR "/tts_%" PRIu32
        "_%" PRIu64 ".tmp", generation, request_id);
    snprintf(pcm_path, pcm_size, AUDIO_OUT_DIR "/tts_%" PRIu32
        "_%" PRIu64 ".pcm", generation, request_id);
    return 0;
}

static int audio_request(enum audio_opcode_e opcode, const char* path,
    uint64_t request_id, uint32_t capture_generation, int timeout_ms,
    struct audio_output_status_s* status, bool submit_owns_path)
{
    struct audio_command_s command;
    struct audio_reply_s reply;
    bool sent = false;
    int ret;

    ret = audio_output_service_ensure_started();
    if (ret != 0) {
        if (submit_owns_path && path) {
            unlink(path);
        }
        return ret;
    }

    memset(&command, 0, sizeof(command));
    memset(&reply, 0, sizeof(reply));
    command.version = AUDIO_IPC_VERSION;
    command.opcode = opcode;
    command.request_id = request_id ? request_id : audio_output_next_request_id();
    command.capture_generation = capture_generation;
    if (path) {
        strlcpy(command.pcm_path, path, sizeof(command.pcm_path));
    }

    ret = audio_request_raw(&command, &reply, timeout_ms, &sent);
    if (submit_owns_path && path && !sent) {
        unlink(path);
    }
    if (status && reply.version == AUDIO_IPC_VERSION) {
        *status = reply.status;
    }
    return ret;
}

int audio_output_submit(const char* pcm_path, uint64_t request_id,
    int start_timeout_ms)
{
    if (!pcm_path || !pcm_path[0]) {
        return -EINVAL;
    }
    if (strlen(pcm_path) >= AUDIO_PATH_SIZE) {
        unlink(pcm_path);
        return -ENAMETOOLONG;
    }
    return audio_request(AUDIO_OP_SUBMIT, pcm_path, request_id, 0,
        start_timeout_ms, NULL, true);
}

int audio_output_suspend(uint32_t capture_generation, int timeout_ms)
{
    return audio_request(AUDIO_OP_SUSPEND, NULL, 0, capture_generation,
        timeout_ms, NULL, false);
}

int audio_output_resume(uint32_t capture_generation, int timeout_ms)
{
    return audio_request(AUDIO_OP_RESUME, NULL, 0, capture_generation,
        timeout_ms, NULL, false);
}

int audio_output_get_status(struct audio_output_status_s* status)
{
    if (!status) {
        return -EINVAL;
    }
    memset(status, 0, sizeof(*status));
    return audio_request(AUDIO_OP_QUERY, NULL, 0, 0, 1000,
        status, false);
}

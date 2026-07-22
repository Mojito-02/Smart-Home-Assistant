/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include "voice/voice_capture_service.h"

#include "agent_config.h"
#include "voice/voice_channel.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <mqueue.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CAPTURE_CMD_QUEUE "/ai_cap_cmd"
#define CAPTURE_REPLY_NAME_SIZE 32
#define CAPTURE_REPLY_TEXT_SIZE 512
#define CAPTURE_CMD_DEPTH 4
#define CAPTURE_REPLY_DEPTH 1
#define CAPTURE_IPC_VERSION 1
#define CAPTURE_READY_TIMEOUT_MS 3000
#define CAPTURE_SEND_TIMEOUT_MS 200

enum capture_opcode_e {
    CAPTURE_OP_PING = 1,
    CAPTURE_OP_START,
    CAPTURE_OP_STOP,
    CAPTURE_OP_QUERY,
};

struct capture_command_s {
    uint16_t version;
    uint16_t opcode;
    uint64_t request_id;
    char reply_queue[CAPTURE_REPLY_NAME_SIZE];
};

struct capture_reply_s {
    uint16_t version;
    uint16_t opcode;
    int32_t rc;
    uint8_t truncated;
    uint8_t reserved[3];
    struct voice_capture_service_status_s status;
    char text[512];
};

_Static_assert(sizeof(struct capture_command_s) <= 1024,
    "capture command exceeds CONFIG_MQ_MAXMSGSIZE");
_Static_assert(sizeof(struct capture_reply_s) <= 1024,
    "capture reply exceeds CONFIG_MQ_MAXMSGSIZE");

static pthread_mutex_t g_capture_service_lock = PTHREAD_MUTEX_INITIALIZER;
static pid_t g_capture_service_pid = -1;
static uint32_t g_capture_service_generation;
static atomic_uint_fast64_t g_capture_request_sequence = 1;
static atomic_uint g_capture_generation_sequence = 1;

/* Guards the service status shared between the command loop and the
 * asynchronous STOP worker thread. The heavy ASR network finish runs on the
 * worker so the single-threaded command loop stays responsive to
 * PING/QUERY/START while recognition is in flight. */
static pthread_mutex_t g_capture_status_lock = PTHREAD_MUTEX_INITIALIZER;

/* Service status lives at file scope (not on the task stack) so a detached
 * STOP worker can safely reference it even if the command loop exits on a
 * fatal error while recognition is still in flight. Only one capture service
 * task exists at a time, so a single instance is correct. */
static struct voice_capture_service_status_s g_capture_status;

/* Arguments handed to the detached STOP worker. Heap-allocated so the
 * command struct outlives the command-loop stack frame. */
struct capture_stop_work_s {
    struct capture_command_s command;
    struct voice_capture_service_status_s* status;
};

static uint64_t capture_now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL
        + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void capture_realtime_deadline(struct timespec* deadline,
    int timeout_ms)
{
    clock_gettime(CLOCK_REALTIME, deadline);
    deadline->tv_sec += timeout_ms / 1000;
    deadline->tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline->tv_nsec >= 1000000000L) {
        deadline->tv_sec++;
        deadline->tv_nsec -= 1000000000L;
    }
}

static bool capture_pid_alive(pid_t pid)
{
    if (pid < 0) {
        return false;
    }

    if (kill(pid, 0) == 0) {
        return true;
    }

    return errno != ESRCH;
}

static uint64_t capture_next_request_id(void)
{
    return atomic_fetch_add(&g_capture_request_sequence, 1);
}

const char* voice_capture_service_state_name(
    enum voice_capture_service_state_e state)
{
    switch (state) {
    case VOICE_CAPTURE_STOPPED:
        return "stopped";
    case VOICE_CAPTURE_STARTING:
        return "starting";
    case VOICE_CAPTURE_IDLE:
        return "idle";
    case VOICE_CAPTURE_RECORDING:
        return "recording";
    case VOICE_CAPTURE_STOPPING:
        return "stopping";
    case VOICE_CAPTURE_RECOGNIZING:
        return "recognizing";
    case VOICE_CAPTURE_ERROR:
        return "error";
    case VOICE_CAPTURE_UNHEALTHY:
        return "unhealthy";
    default:
        return "unknown";
    }
}

static void capture_set_result(struct voice_capture_service_status_s* status,
    const char* stage, int rc)
{
    status->last_rc = rc;
    strlcpy(status->last_stage, stage, sizeof(status->last_stage));
}

static void capture_send_reply(const struct capture_command_s* command,
    const struct capture_reply_s* reply)
{
    struct timespec deadline;
    mqd_t mq;

    if (!command || command->reply_queue[0] == '\0') {
        return;
    }

    mq = mq_open(command->reply_queue, O_WRONLY);
    if (mq == (mqd_t)-1) {
        return;
    }

    capture_realtime_deadline(&deadline, CAPTURE_SEND_TIMEOUT_MS);
    mq_timedsend(mq, (const char*)reply, sizeof(*reply), 0, &deadline);
    mq_close(mq);
}

/* STOP worker: runs the blocking capture-stop + ASR network finish OFF the
 * command loop, then replies to the original caller with the recognized text.
 * The command loop stays free to service PING/QUERY/START meanwhile. */
static void* capture_stop_worker(void* arg)
{
    struct capture_stop_work_s* work = arg;
    struct voice_capture_service_status_s* status = work->status;
    struct capture_reply_s reply;
    char text[CAPTURE_REPLY_TEXT_SIZE];
    int ret;

    text[0] = '\0';
    ret = voice_channel_stop_with_text(text, sizeof(text));
    if (ret == -ENODATA) {
        ret = 0;
        text[0] = '\0';
    }

    memset(&reply, 0, sizeof(reply));
    reply.version = CAPTURE_IPC_VERSION;
    reply.opcode = CAPTURE_OP_STOP;
    reply.rc = ret;

    pthread_mutex_lock(&g_capture_status_lock);
    if (ret == 0) {
        status->state = VOICE_CAPTURE_IDLE;
        capture_set_result(status, "asr", 0);
        strlcpy(reply.text, text, sizeof(reply.text));
        reply.truncated = strlen(text) >= sizeof(reply.text);
    } else {
        status->state = VOICE_CAPTURE_ERROR;
        capture_set_result(status, "asr", ret);
    }
    reply.status = *status;
    pthread_mutex_unlock(&g_capture_status_lock);

    capture_send_reply(&work->command, &reply);
    free(work);
    return NULL;
}

static void capture_handle_command(const struct capture_command_s* command,
    struct voice_capture_service_status_s* status)
{
    struct capture_reply_s reply;
    int ret = 0;

    memset(&reply, 0, sizeof(reply));
    reply.version = CAPTURE_IPC_VERSION;
    reply.opcode = command->opcode;

    if (command->version != CAPTURE_IPC_VERSION) {
        reply.rc = -EPROTO;
        pthread_mutex_lock(&g_capture_status_lock);
        reply.status = *status;
        pthread_mutex_unlock(&g_capture_status_lock);
        capture_send_reply(command, &reply);
        return;
    }

    pthread_mutex_lock(&g_capture_status_lock);
    status->request_id = command->request_id;
    switch (command->opcode) {
    case CAPTURE_OP_PING:
    case CAPTURE_OP_QUERY:
        break;

    case CAPTURE_OP_START:
        if (status->state != VOICE_CAPTURE_IDLE
            && status->state != VOICE_CAPTURE_ERROR) {
            ret = -EBUSY;
            break;
        }

        status->state = VOICE_CAPTURE_STARTING;
        capture_set_result(status, "capture_start", 0);
        pthread_mutex_unlock(&g_capture_status_lock);
        ret = voice_channel_start();
        pthread_mutex_lock(&g_capture_status_lock);
        if (ret == 0) {
            status->state = VOICE_CAPTURE_RECORDING;
            capture_set_result(status, "first_chunk", 0);
        } else {
            status->state = VOICE_CAPTURE_ERROR;
            capture_set_result(status, "capture_start", ret);
        }
        break;

    case CAPTURE_OP_STOP: {
        struct capture_stop_work_s* work;
        pthread_t worker;
        pthread_attr_t attr;
        int spawn_rc;

        if (status->state != VOICE_CAPTURE_RECORDING) {
            ret = -EINVAL;
            break;
        }

        /* Hand the blocking stop+ASR to a detached worker so the command
         * loop stays responsive. The worker sends the final reply. */
        work = malloc(sizeof(*work));
        if (!work) {
            ret = -ENOMEM;
            status->state = VOICE_CAPTURE_ERROR;
            capture_set_result(status, "capture_stop", ret);
            break;
        }

        work->command = *command;
        work->status = status;
        status->state = VOICE_CAPTURE_RECOGNIZING;
        capture_set_result(status, "capture_stop", 0);

        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, AGENT_VOICE_STACK);
        spawn_rc = pthread_create(&worker, &attr, capture_stop_worker, work);
        pthread_attr_destroy(&attr);
        if (spawn_rc != 0) {
            status->state = VOICE_CAPTURE_ERROR;
            capture_set_result(status, "capture_stop", -spawn_rc);
            reply.rc = -spawn_rc;
            reply.status = *status;
            pthread_mutex_unlock(&g_capture_status_lock);
            free(work);
            capture_send_reply(command, &reply);
            return;
        }

        pthread_detach(worker);
        /* Worker owns the reply for this command; do not reply here. */
        pthread_mutex_unlock(&g_capture_status_lock);
        return;
    }

    default:
        ret = -ENOTTY;
        break;
    }

    reply.rc = ret;
    reply.status = *status;
    pthread_mutex_unlock(&g_capture_status_lock);
    capture_send_reply(command, &reply);
}

static int voice_capture_task_main(int argc, char* argv[])
{
    struct voice_capture_service_status_s* status = &g_capture_status;
    struct capture_command_s command;
    struct mq_attr attr;
    struct timespec deadline;
    unsigned int priority;
    mqd_t command_mq;
    ssize_t received;

    (void)argc;
    (void)argv;

    pthread_mutex_lock(&g_capture_status_lock);
    memset(status, 0, sizeof(*status));
    status->state = VOICE_CAPTURE_STARTING;
    status->service_pid = getpid();
    status->service_generation =
        atomic_fetch_add(&g_capture_generation_sequence, 1);
    pthread_mutex_unlock(&g_capture_status_lock);

    mq_unlink(CAPTURE_CMD_QUEUE);
    memset(&attr, 0, sizeof(attr));
    attr.mq_maxmsg = CAPTURE_CMD_DEPTH;
    attr.mq_msgsize = sizeof(command);
    command_mq = mq_open(CAPTURE_CMD_QUEUE,
        O_RDONLY | O_CREAT | O_EXCL, 0600, &attr);
    if (command_mq == (mqd_t)-1) {
        return ERROR;
    }

    if (voice_channel_init() != 0) {
        mq_close(command_mq);
        mq_unlink(CAPTURE_CMD_QUEUE);
        return ERROR;
    }

    pthread_mutex_lock(&g_capture_service_lock);
    g_capture_service_pid = getpid();
    g_capture_service_generation = status->service_generation;
    pthread_mutex_unlock(&g_capture_service_lock);
    pthread_mutex_lock(&g_capture_status_lock);
    status->state = VOICE_CAPTURE_IDLE;
    pthread_mutex_unlock(&g_capture_status_lock);

    while (true) {
        capture_realtime_deadline(&deadline, 1000);
        received = mq_timedreceive(command_mq, (char*)&command,
            sizeof(command), &priority, &deadline);
        if (received == sizeof(command)) {
            capture_handle_command(&command, status);
        } else if (received < 0 && errno != ETIMEDOUT && errno != EINTR) {
            pthread_mutex_lock(&g_capture_status_lock);
            status->state = VOICE_CAPTURE_UNHEALTHY;
            capture_set_result(status, "command_receive", -errno);
            pthread_mutex_unlock(&g_capture_status_lock);
            break;
        }
    }

    mq_close(command_mq);
    mq_unlink(CAPTURE_CMD_QUEUE);
    pthread_mutex_lock(&g_capture_service_lock);
    if (g_capture_service_pid == getpid()) {
        g_capture_service_pid = -1;
        g_capture_service_generation = 0;
    }
    pthread_mutex_unlock(&g_capture_service_lock);
    return ERROR;
}

static int capture_request_raw(struct capture_command_s* command,
    struct capture_reply_s* reply, int timeout_ms)
{
    struct mq_attr attr;
    struct timespec deadline;
    unsigned int priority;
    mqd_t command_mq = (mqd_t)-1;
    mqd_t reply_mq = (mqd_t)-1;
    int ret = -ETIMEDOUT;

    snprintf(command->reply_queue, sizeof(command->reply_queue),
        "/ai_r_%d_%08" PRIx32, getpid(),
        (uint32_t)command->request_id);
    mq_unlink(command->reply_queue);
    memset(&attr, 0, sizeof(attr));
    attr.mq_maxmsg = CAPTURE_REPLY_DEPTH;
    attr.mq_msgsize = sizeof(*reply);
    reply_mq = mq_open(command->reply_queue,
        O_RDONLY | O_CREAT | O_EXCL, 0600, &attr);
    if (reply_mq == (mqd_t)-1) {
        ret = -errno;
        goto out;
    }

    command_mq = mq_open(CAPTURE_CMD_QUEUE, O_WRONLY);
    if (command_mq == (mqd_t)-1) {
        ret = -errno;
        goto out;
    }

    capture_realtime_deadline(&deadline, CAPTURE_SEND_TIMEOUT_MS);
    if (mq_timedsend(command_mq, (const char*)command,
            sizeof(*command), 0, &deadline)
        < 0) {
        ret = -errno;
        goto out;
    }

    capture_realtime_deadline(&deadline, timeout_ms);
    if (mq_timedreceive(reply_mq, (char*)reply, sizeof(*reply),
            &priority, &deadline)
        == sizeof(*reply)) {
        ret = reply->version == CAPTURE_IPC_VERSION ? reply->rc : -EPROTO;
    } else {
        ret = -errno;
    }

out:
    if (command_mq != (mqd_t)-1) {
        mq_close(command_mq);
    }
    if (reply_mq != (mqd_t)-1) {
        mq_close(reply_mq);
    }
    mq_unlink(command->reply_queue);
    return ret;
}

int voice_capture_service_ensure_started(void)
{
    struct capture_command_s command;
    struct capture_reply_s reply;
    static char* const argv[] = { "ai_voice_cap", NULL };
    uint64_t ready_deadline;
    int ret = -EIO;

    pthread_mutex_lock(&g_capture_service_lock);
    if (!capture_pid_alive(g_capture_service_pid)) {
        g_capture_service_pid = -1;
        g_capture_service_generation = 0;
        mq_unlink(CAPTURE_CMD_QUEUE);
        g_capture_service_pid = task_create("ai_voice_cap", AGENT_VOICE_PRIO,
            AGENT_VOICE_STACK, voice_capture_task_main, argv);
        if (g_capture_service_pid < 0) {
            ret = -errno;
            pthread_mutex_unlock(&g_capture_service_lock);
            return ret;
        }
    }
    pthread_mutex_unlock(&g_capture_service_lock);

    ready_deadline = capture_now_ms() + CAPTURE_READY_TIMEOUT_MS;
    do {
        memset(&command, 0, sizeof(command));
        memset(&reply, 0, sizeof(reply));
        command.version = CAPTURE_IPC_VERSION;
        command.opcode = CAPTURE_OP_PING;
        command.request_id = capture_next_request_id();
        ret = capture_request_raw(&command, &reply, 200);
        if (ret == 0) {
            pthread_mutex_lock(&g_capture_service_lock);
            g_capture_service_pid = reply.status.service_pid;
            g_capture_service_generation = reply.status.service_generation;
            pthread_mutex_unlock(&g_capture_service_lock);
            return 0;
        }
        usleep(20000);
    } while (capture_now_ms() < ready_deadline);

    return ret;
}

static int capture_request(uint16_t opcode, int timeout_ms,
    struct capture_reply_s* reply)
{
    struct capture_command_s command;
    int ret;

    ret = voice_capture_service_ensure_started();
    if (ret != 0) {
        return ret;
    }

    memset(&command, 0, sizeof(command));
    memset(reply, 0, sizeof(*reply));
    command.version = CAPTURE_IPC_VERSION;
    command.opcode = opcode;
    command.request_id = capture_next_request_id();
    return capture_request_raw(&command, reply, timeout_ms);
}

int voice_capture_service_start(int timeout_ms)
{
    struct capture_reply_s reply;

    return capture_request(CAPTURE_OP_START, timeout_ms, &reply);
}

int voice_capture_service_stop_with_text(char* text, size_t text_size,
    int timeout_ms)
{
    struct capture_reply_s reply;
    int ret;

    if (!text || text_size == 0) {
        return -EINVAL;
    }

    text[0] = '\0';
    ret = capture_request(CAPTURE_OP_STOP, timeout_ms, &reply);
    if (ret == 0) {
        strlcpy(text, reply.text, text_size);
    }
    return ret;
}

int voice_capture_service_get_status(
    struct voice_capture_service_status_s* status)
{
    struct capture_reply_s reply;
    int ret;

    if (!status) {
        return -EINVAL;
    }

    memset(status, 0, sizeof(*status));
    ret = capture_request(CAPTURE_OP_QUERY, 1000, &reply);
    if (ret == 0) {
        *status = reply.status;
    }
    return ret;
}

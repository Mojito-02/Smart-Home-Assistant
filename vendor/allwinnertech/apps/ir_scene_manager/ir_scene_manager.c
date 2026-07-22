/* SPDX-License-Identifier: Apache-2.0 */

#include <nuttx/config.h>
#include <nuttx/lirc.h>

#include "ir_scene_manager.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <mqueue.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define IR_DEVICE_PATH "/dev/lirc0"
#define IR_MOUNT_DIR "/data"
#define IR_DATA_DIR IR_MOUNT_DIR "/ir_scene_manager"
#define IR_SLOT_A IR_DATA_DIR "/scenes_a.bin"
#define IR_SLOT_B IR_DATA_DIR "/scenes_b.bin"
#define IR_SLOT_A_TMP IR_DATA_DIR "/scenes_a.bin.tmp"
#define IR_SLOT_B_TMP IR_DATA_DIR "/scenes_b.bin.tmp"

#define IR_COMMAND_QUEUE "/ir_scene_cmd"
#define IR_REPLY_PREFIX "/ir_sr_"
#define IR_REPLY_NAME_SIZE 40
#define IR_COMMAND_DEPTH 4
#define IR_REPLY_DEPTH 1
#define IR_SERVICE_READY_MS 3000
#define IR_REQUEST_TIMEOUT_MS 15000

#define IR_FILE_SCHEMA 1
#define IR_FILE_LIMIT (64 * 1024)
#define IR_FILE_HEADER_SIZE 48
#define IR_FILE_SCENE_HEADER_SIZE 56
#define IR_FILE_CRC_OFFSET 40

#define IR_CAPTURE_TIMEOUT_MS 10000
#define IR_MIN_FRAME_US 10000
#define IR_MAX_FRAME_US 500000
#define IR_DEFAULT_CARRIER_HZ 38000
#define IR_DEFAULT_DUTY_PERCENT 33
#define IR_DEDUP_COUNT 8

enum ir_opcode_e {
  IR_OP_PING = 1,
  IR_OP_GET_SNAPSHOT,
  IR_OP_LEARN_BEGIN,
  IR_OP_LEARN_CANCEL,
  IR_OP_SEND,
  IR_OP_SET_DEFAULT,
  IR_OP_SET_AUTO_COOL,
  IR_OP_DELETE,
};

struct ir_command_s {
  uint16_t version;
  uint16_t opcode;
  uint32_t service_generation;
  uint64_t request_id;
  char reply_queue[IR_REPLY_NAME_SIZE];
  uint32_t scene_id;
  uint8_t selector;
  uint8_t reserved[3];
  struct ir_scene_metadata_s metadata;
};

struct ir_reply_s {
  uint16_t version;
  uint16_t opcode;
  int32_t rc;
  struct ir_scene_send_result_s send;
  struct ir_scene_snapshot_s snapshot;
};

struct ir_scene_record_s {
  struct ir_scene_metadata_s metadata;
  uint32_t durations[IR_SCENE_MAX_EVENTS];
};

struct ir_catalog_s {
  uint64_t generation;
  uint32_t next_scene_id;
  uint32_t default_on_id;
  uint32_t auto_cool_id;
  uint16_t scene_count;
  struct ir_scene_record_s scenes[IR_SCENE_MAX_SCENES];
};

struct ir_dedup_s {
  bool valid;
  uint64_t request_id;
  struct ir_reply_s reply;
};

struct ir_runtime_s {
  mqd_t command_mq;
  int lirc_fd;
  pthread_mutex_t lock;
  struct ir_catalog_s catalog;
  struct ir_scene_snapshot_s snapshot;
  struct ir_dedup_s dedup[IR_DEDUP_COUNT];
  unsigned int dedup_next;
  int active_slot;
  atomic_bool cancel_learning;
  bool worker_running;
};

struct ir_learn_work_s {
  struct ir_runtime_s *runtime;
  struct ir_scene_metadata_s metadata;
};

static pthread_mutex_t g_service_lock = PTHREAD_MUTEX_INITIALIZER;
static pid_t g_service_pid = -1;
static uint32_t g_service_generation;
static atomic_uint g_generation_sequence = 1;
static atomic_uint_fast64_t g_request_sequence = 1;
/* The catalog contains up to 12 * 510 durations. Keep it in BSS rather than
 * on the resident task's small NuttX stack. */
static struct ir_runtime_s g_runtime;

_Static_assert(sizeof(struct ir_command_s) <= 1024,
               "IR command exceeds CONFIG_MQ_MAXMSGSIZE");
_Static_assert(sizeof(struct ir_reply_s) <= 1024,
               "IR reply exceeds CONFIG_MQ_MAXMSGSIZE");

static uint64_t ir_now_ms(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static bool ir_pid_alive(pid_t pid)
{
  return pid >= 0 && (kill(pid, 0) == 0 || errno != ESRCH);
}

static uint16_t get_le16(const uint8_t *p)
{
  return (uint16_t)p[0] | (uint16_t)p[1] << 8;
}

static uint32_t get_le32(const uint8_t *p)
{
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
         (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t get_le64(const uint8_t *p)
{
  return (uint64_t)get_le32(p) | (uint64_t)get_le32(p + 4) << 32;
}

static void put_le16(uint8_t *p, uint16_t value)
{
  p[0] = (uint8_t)(value & 0xff);
  p[1] = (uint8_t)(value >> 8);
}

static void put_le32(uint8_t *p, uint32_t value)
{
  p[0] = (uint8_t)(value & 0xff);
  p[1] = (uint8_t)(value >> 8);
  p[2] = (uint8_t)(value >> 16);
  p[3] = (uint8_t)(value >> 24);
}

static void put_le64(uint8_t *p, uint64_t value)
{
  put_le32(p, (uint32_t)value);
  put_le32(p + 4, (uint32_t)(value >> 32));
}

static uint32_t ir_crc32(const uint8_t *data, size_t length)
{
  uint32_t crc = UINT32_MAX;
  size_t i;
  unsigned int bit;

  for (i = 0; i < length; i++) {
    crc ^= data[i];
    for (bit = 0; bit < 8; bit++) {
      crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
  }

  return ~crc;
}

static const char *mode_name(uint8_t mode)
{
  static const char *const names[] = {
    "Off", "Auto", "Cool", "Dry", "Fan", "Heat"
  };

  return mode < sizeof(names) / sizeof(names[0]) ? names[mode] : "Unknown";
}

static const char *fan_name(uint8_t fan)
{
  static const char *const names[] = {"Auto", "Low", "Medium", "High"};
  return fan < sizeof(names) / sizeof(names[0]) ? names[fan] : "Unknown";
}

static const char *swing_name(uint8_t swing)
{
  static const char *const names[] = {"Fixed", "Vertical", "Horizontal", "Both"};
  return swing < sizeof(names) / sizeof(names[0]) ? names[swing] : "Unknown";
}

static int metadata_prepare(struct ir_scene_metadata_s *metadata)
{
  if (!metadata || metadata->mode > IR_SCENE_MODE_HEAT ||
      metadata->fan > IR_SCENE_FAN_HIGH ||
      metadata->swing > IR_SCENE_SWING_BOTH ||
      metadata->anti_direct_blow > 1 || metadata->is_off > 1) {
    return -EINVAL;
  }

  if (metadata->is_off) {
    metadata->mode = IR_SCENE_MODE_OFF;
    metadata->temperature_c = 0;
    metadata->fan = IR_SCENE_FAN_AUTO;
    metadata->swing = IR_SCENE_SWING_OFF;
    metadata->anti_direct_blow = 0;
    strlcpy(metadata->name, "OFF", sizeof(metadata->name));
  } else {
    if (metadata->mode == IR_SCENE_MODE_OFF) {
      return -EINVAL;
    }

    if ((metadata->mode == IR_SCENE_MODE_COOL ||
         metadata->mode == IR_SCENE_MODE_HEAT) &&
        (metadata->temperature_c < 16 || metadata->temperature_c > 30)) {
      return -ERANGE;
    }

    snprintf(metadata->name, sizeof(metadata->name), "%s %dC %s %s%s",
             mode_name(metadata->mode), metadata->temperature_c,
             fan_name(metadata->fan), swing_name(metadata->swing),
             metadata->anti_direct_blow ? " Anti" : "");
  }

  metadata->carrier_hz = IR_DEFAULT_CARRIER_HZ;
  metadata->duty_percent = IR_DEFAULT_DUTY_PERCENT;
  metadata->event_count = 0;
  metadata->total_us = 0;
  metadata->reserved = 0;
  return 0;
}

static bool metadata_same_key(const struct ir_scene_metadata_s *a,
                              const struct ir_scene_metadata_s *b)
{
  return a->is_off == b->is_off && a->mode == b->mode &&
         a->temperature_c == b->temperature_c && a->fan == b->fan &&
         a->swing == b->swing &&
         a->anti_direct_blow == b->anti_direct_blow;
}

static int catalog_find(const struct ir_catalog_s *catalog, uint32_t id)
{
  unsigned int i;

  for (i = 0; i < catalog->scene_count; i++) {
    if (catalog->scenes[i].metadata.id == id) {
      return (int)i;
    }
  }

  return -1;
}

static int catalog_validate(const struct ir_catalog_s *catalog)
{
  unsigned int i;
  unsigned int j;
  bool off_seen = false;
  uint32_t max_id = 0;

  if (catalog->scene_count > IR_SCENE_MAX_SCENES ||
      catalog->next_scene_id == 0) {
    return -EBADMSG;
  }

  for (i = 0; i < catalog->scene_count; i++) {
    const struct ir_scene_record_s *scene = &catalog->scenes[i];
    uint64_t total = 0;

    if (scene->metadata.id == 0 || scene->metadata.event_count == 0 ||
        scene->metadata.event_count > IR_SCENE_MAX_EVENTS ||
        !(scene->metadata.event_count & 1) ||
        scene->metadata.mode > IR_SCENE_MODE_HEAT ||
        scene->metadata.fan > IR_SCENE_FAN_HIGH ||
        scene->metadata.swing > IR_SCENE_SWING_BOTH ||
        scene->metadata.anti_direct_blow > 1 ||
        scene->metadata.is_off > 1 ||
        scene->metadata.carrier_hz != IR_DEFAULT_CARRIER_HZ ||
        scene->metadata.duty_percent != IR_DEFAULT_DUTY_PERCENT) {
      return -EBADMSG;
    }
    if (scene->metadata.id > max_id) {
      max_id = scene->metadata.id;
    }

    if (scene->metadata.is_off) {
      if (off_seen || scene->metadata.mode != IR_SCENE_MODE_OFF ||
          scene->metadata.temperature_c != 0 ||
          scene->metadata.fan != IR_SCENE_FAN_AUTO ||
          scene->metadata.swing != IR_SCENE_SWING_OFF ||
          scene->metadata.anti_direct_blow != 0) {
        return -EBADMSG;
      }
      off_seen = true;
    } else if (scene->metadata.mode == IR_SCENE_MODE_OFF) {
      return -EBADMSG;
    }
    if (!scene->metadata.is_off &&
        (scene->metadata.mode == IR_SCENE_MODE_COOL ||
         scene->metadata.mode == IR_SCENE_MODE_HEAT) &&
        (scene->metadata.temperature_c < 16 ||
         scene->metadata.temperature_c > 30)) {
      return -EBADMSG;
    }

    for (j = 0; j < scene->metadata.event_count; j++) {
      if (scene->durations[j] == 0 || scene->durations[j] > LIRC_VALUE_MASK) {
        return -EBADMSG;
      }
      total += scene->durations[j];
    }

    if (total != scene->metadata.total_us || total < IR_MIN_FRAME_US ||
        total > IR_MAX_FRAME_US) {
      return -EBADMSG;
    }

    for (j = i + 1; j < catalog->scene_count; j++) {
      if (scene->metadata.id == catalog->scenes[j].metadata.id ||
          metadata_same_key(&scene->metadata,
                            &catalog->scenes[j].metadata)) {
        return -EBADMSG;
      }
    }
  }

  if (catalog->next_scene_id <= max_id) {
    return -EBADMSG;
  }

  if (catalog->default_on_id) {
    int index = catalog_find(catalog, catalog->default_on_id);
    if (index < 0 || catalog->scenes[index].metadata.is_off) {
      return -EBADMSG;
    }
  }

  if (catalog->auto_cool_id) {
    int index = catalog_find(catalog, catalog->auto_cool_id);
    if (index < 0 || catalog->scenes[index].metadata.is_off ||
        catalog->scenes[index].metadata.mode != IR_SCENE_MODE_COOL) {
      return -EBADMSG;
    }
  }

  return 0;
}

static size_t serialized_size(const struct ir_catalog_s *catalog)
{
  size_t size = IR_FILE_HEADER_SIZE;
  unsigned int i;

  for (i = 0; i < catalog->scene_count; i++) {
    size += IR_FILE_SCENE_HEADER_SIZE +
            (size_t)catalog->scenes[i].metadata.event_count * sizeof(uint32_t);
  }
  return size;
}

static int serialize_catalog(const struct ir_catalog_s *catalog,
                             uint8_t **buffer_out, size_t *size_out)
{
  uint8_t *buffer;
  uint8_t *p;
  size_t size;
  unsigned int i;
  int ret;

  ret = catalog_validate(catalog);
  if (ret < 0) {
    return ret;
  }

  size = serialized_size(catalog);
  if (size > IR_FILE_LIMIT) {
    return -E2BIG;
  }

  buffer = calloc(1, size);
  if (!buffer) {
    return -ENOMEM;
  }

  memcpy(buffer, "IRSCENE1", 8);
  put_le16(buffer + 8, IR_FILE_SCHEMA);
  put_le16(buffer + 10, IR_FILE_HEADER_SIZE);
  put_le64(buffer + 12, catalog->generation);
  put_le32(buffer + 20, catalog->next_scene_id);
  put_le16(buffer + 24, catalog->scene_count);
  put_le32(buffer + 28, catalog->default_on_id);
  put_le32(buffer + 32, catalog->auto_cool_id);
  put_le32(buffer + 36, (uint32_t)(size - IR_FILE_HEADER_SIZE));

  p = buffer + IR_FILE_HEADER_SIZE;
  for (i = 0; i < catalog->scene_count; i++) {
    const struct ir_scene_record_s *scene = &catalog->scenes[i];
    unsigned int j;

    put_le32(p, scene->metadata.id);
    p[4] = (uint8_t)scene->metadata.temperature_c;
    p[5] = scene->metadata.mode;
    p[6] = scene->metadata.fan;
    p[7] = scene->metadata.swing;
    p[8] = scene->metadata.anti_direct_blow;
    p[9] = scene->metadata.is_off;
    put_le16(p + 10, scene->metadata.event_count);
    put_le32(p + 12, scene->metadata.total_us);
    put_le32(p + 16, scene->metadata.carrier_hz);
    p[20] = scene->metadata.duty_percent;
    p[21] = (uint8_t)strnlen(scene->metadata.name, IR_SCENE_NAME_SIZE - 1);
    memcpy(p + 24, scene->metadata.name, IR_SCENE_NAME_SIZE);
    p += IR_FILE_SCENE_HEADER_SIZE;
    for (j = 0; j < scene->metadata.event_count; j++, p += 4) {
      put_le32(p, scene->durations[j]);
    }
  }

  put_le32(buffer + IR_FILE_CRC_OFFSET, 0);
  put_le32(buffer + IR_FILE_CRC_OFFSET,
           ir_crc32(buffer, size));
  *buffer_out = buffer;
  *size_out = size;
  return 0;
}

static int read_full(int fd, void *buffer, size_t length)
{
  uint8_t *p = buffer;
  size_t done = 0;

  while (done < length) {
    ssize_t n = read(fd, p + done, length - done);
    if (n <= 0) {
      return n == 0 ? -EIO : -errno;
    }
    done += (size_t)n;
  }
  return 0;
}

static int write_full(int fd, const void *buffer, size_t length)
{
  const uint8_t *p = buffer;
  size_t done = 0;

  while (done < length) {
    ssize_t n = write(fd, p + done, length - done);
    if (n <= 0) {
      return n == 0 ? -EIO : -errno;
    }
    done += (size_t)n;
  }
  return 0;
}

/* Return -ENOENT only when a slot is genuinely absent. Other failures mean
 * that a slot exists but cannot be trusted. */
static int load_slot(const char *path, struct ir_catalog_s *catalog)
{
  struct stat st;
  uint8_t *buffer;
  uint8_t *p;
  uint32_t expected_crc;
  uint32_t actual_crc;
  uint32_t payload;
  size_t size;
  unsigned int i;
  int fd;
  int ret;

  if (stat(path, &st) < 0) {
    return errno == ENOENT ? -ENOENT : -errno;
  }
  if (st.st_size < IR_FILE_HEADER_SIZE || st.st_size > IR_FILE_LIMIT) {
    return -EBADMSG;
  }
  size = (size_t)st.st_size;
  buffer = malloc(size);
  if (!buffer) {
    return -ENOMEM;
  }
  fd = open(path, O_RDONLY);
  if (fd < 0) {
    free(buffer);
    return -errno;
  }
  ret = read_full(fd, buffer, size);
  close(fd);
  if (ret < 0) {
    free(buffer);
    return ret;
  }

  if (memcmp(buffer, "IRSCENE1", 8) != 0) {
    free(buffer);
    return -EBADMSG;
  }
  if (get_le16(buffer + 8) > IR_FILE_SCHEMA) {
    free(buffer);
    return -EPROTONOSUPPORT;
  }
  if (get_le16(buffer + 10) != IR_FILE_HEADER_SIZE) {
    free(buffer);
    return -EBADMSG;
  }
  payload = get_le32(buffer + 36);
  if ((size_t)payload != size - IR_FILE_HEADER_SIZE ||
      get_le16(buffer + 24) > IR_SCENE_MAX_SCENES) {
    free(buffer);
    return -EBADMSG;
  }

  expected_crc = get_le32(buffer + IR_FILE_CRC_OFFSET);
  put_le32(buffer + IR_FILE_CRC_OFFSET, 0);
  actual_crc = ir_crc32(buffer, size);
  if (expected_crc != actual_crc) {
    free(buffer);
    return -EBADMSG;
  }

  memset(catalog, 0, sizeof(*catalog));
  catalog->generation = get_le64(buffer + 12);
  catalog->next_scene_id = get_le32(buffer + 20);
  catalog->scene_count = get_le16(buffer + 24);
  catalog->default_on_id = get_le32(buffer + 28);
  catalog->auto_cool_id = get_le32(buffer + 32);
  p = buffer + IR_FILE_HEADER_SIZE;
  for (i = 0; i < catalog->scene_count; i++) {
    struct ir_scene_record_s *scene = &catalog->scenes[i];
    unsigned int j;

    if ((size_t)(p - buffer) + IR_FILE_SCENE_HEADER_SIZE > size) {
      free(buffer);
      return -EBADMSG;
    }
    scene->metadata.id = get_le32(p);
    scene->metadata.temperature_c = (int8_t)p[4];
    scene->metadata.mode = p[5];
    scene->metadata.fan = p[6];
    scene->metadata.swing = p[7];
    scene->metadata.anti_direct_blow = p[8];
    scene->metadata.is_off = p[9];
    scene->metadata.event_count = get_le16(p + 10);
    scene->metadata.total_us = get_le32(p + 12);
    scene->metadata.carrier_hz = get_le32(p + 16);
    scene->metadata.duty_percent = p[20];
    memcpy(scene->metadata.name, p + 24, IR_SCENE_NAME_SIZE);
    scene->metadata.name[IR_SCENE_NAME_SIZE - 1] = '\0';
    p += IR_FILE_SCENE_HEADER_SIZE;
    if ((size_t)(p - buffer) +
        (size_t)scene->metadata.event_count * 4 > size) {
      free(buffer);
      return -EBADMSG;
    }
    for (j = 0; j < scene->metadata.event_count; j++, p += 4) {
      scene->durations[j] = get_le32(p);
    }
  }

  free(buffer);
  return catalog_validate(catalog);
}

static bool catalogs_equal(const struct ir_catalog_s *a,
                           const struct ir_catalog_s *b)
{
  unsigned int i;

  if (a->generation != b->generation || a->next_scene_id != b->next_scene_id ||
      a->default_on_id != b->default_on_id || a->auto_cool_id != b->auto_cool_id ||
      a->scene_count != b->scene_count) {
    return false;
  }
  for (i = 0; i < a->scene_count; i++) {
    if (memcmp(&a->scenes[i].metadata, &b->scenes[i].metadata,
               sizeof(a->scenes[i].metadata)) != 0 ||
        memcmp(a->scenes[i].durations, b->scenes[i].durations,
               (size_t)a->scenes[i].metadata.event_count * sizeof(uint32_t)) != 0) {
      return false;
    }
  }
  return true;
}

static int persist_catalog(struct ir_runtime_s *runtime,
                           const struct ir_catalog_s *catalog)
{
  const char *target;
  const char *tmp;
  const char *stage = "serialize";
  struct ir_catalog_s *verify = NULL;
  uint8_t *buffer = NULL;
  size_t size = 0;
  int fd = -1;
  int slot;
  int ret;

  slot = runtime->active_slot == 0 ? 1 : 0;
  target = slot == 0 ? IR_SLOT_A : IR_SLOT_B;
  tmp = slot == 0 ? IR_SLOT_A_TMP : IR_SLOT_B_TMP;

  ret = serialize_catalog(catalog, &buffer, &size);
  if (ret < 0) {
    goto out;
  }

  stage = "allocate_verify";
  verify = calloc(1, sizeof(*verify));
  if (!verify) {
    ret = -ENOMEM;
    goto out;
  }

  unlink(tmp);
  stage = "open_tmp";
  fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    ret = -errno;
    goto out;
  }

  stage = "write_tmp";
  ret = write_full(fd, buffer, size);
  if (ret == 0) {
    stage = "fsync_tmp";
    if (fsync(fd) < 0) {
      ret = -errno;
    }
  }
  if (ret == 0) {
    stage = "close_tmp";
  }
  if (close(fd) < 0 && ret == 0) {
    ret = -errno;
  }
  fd = -1;
  if (ret < 0) {
    goto out;
  }

  stage = "rename_slot";
  if (rename(tmp, target) < 0) {
    ret = -errno;
    goto out;
  }

  stage = "open_sync_file";
  /* Directory descriptors use g_dir_inode in NuttX. A regular YAFFS file
   * retains the mountpoint inode required by file_syncfs().
   */
  fd = open(target, O_RDONLY);
  if (fd < 0) {
    ret = -errno;
    goto out;
  }

  stage = "syncfs_file";
  if (syncfs(fd) < 0) {
    ret = -errno;
    close(fd);
    fd = -1;
    goto out;
  }

  stage = "close_sync_file";
  if (close(fd) < 0) {
    ret = -errno;
    fd = -1;
    goto out;
  }
  fd = -1;

  stage = "verify_slot";
  ret = load_slot(target, verify);
  if (ret < 0) {
    goto out;
  }

  stage = "compare_catalog";
  if (!catalogs_equal(verify, catalog)) {
    ret = -EIO;
    goto out;
  }

  runtime->active_slot = slot;
  ret = 0;

out:
  if (ret < 0) {
    syslog(LOG_WARNING,
           "[ir_scene] persist failed stage=%s rc=%d fd=%d "
           "target=%s tmp=%s\n",
           stage, ret, fd, target, tmp);
  }
  if (fd >= 0) {
    close(fd);
  }
  free(verify);
  free(buffer);
  return ret;
}

static int load_catalog(struct ir_runtime_s *runtime)
{
  struct ir_catalog_s *a;
  struct ir_catalog_s *b;
  int ra;
  int rb;

  memset(&runtime->catalog, 0, sizeof(runtime->catalog));
  runtime->catalog.next_scene_id = 1;
  runtime->active_slot = -1;
  if (mkdir(IR_DATA_DIR, 0755) < 0 && errno != EEXIST) {
    return -errno;
  }
  a = calloc(1, sizeof(*a));
  b = calloc(1, sizeof(*b));
  if (!a || !b) {
    free(a);
    free(b);
    return -ENOMEM;
  }
  ra = load_slot(IR_SLOT_A, a);
  rb = load_slot(IR_SLOT_B, b);
  if (ra == -ENOENT && rb == -ENOENT) {
    free(a);
    free(b);
    return 0;
  }
  if (ra == -EPROTONOSUPPORT || rb == -EPROTONOSUPPORT) {
    free(a);
    free(b);
    return -EPROTONOSUPPORT;
  }
  if (ra == 0 && rb == 0) {
    if (a->generation == b->generation && !catalogs_equal(a, b)) {
      free(a);
      free(b);
      return -EUCLEAN;
    }
    if (a->generation >= b->generation) {
      runtime->catalog = *a;
      runtime->active_slot = 0;
    } else {
      runtime->catalog = *b;
      runtime->active_slot = 1;
    }
    free(a);
    free(b);
    return 0;
  }
  if (ra == 0) {
    runtime->catalog = *a;
    runtime->active_slot = 0;
    free(a);
    free(b);
    return 0;
  }
  if (rb == 0) {
    runtime->catalog = *b;
    runtime->active_slot = 1;
    free(a);
    free(b);
    return 0;
  }
  free(a);
  free(b);
  return -EBADMSG;
}

static void snapshot_refresh_locked(struct ir_runtime_s *runtime)
{
  unsigned int i;

  runtime->snapshot.version = IR_SCENE_IPC_VERSION;
  runtime->snapshot.catalog_generation = runtime->catalog.generation;
  runtime->snapshot.default_on_id = runtime->catalog.default_on_id;
  runtime->snapshot.auto_cool_id = runtime->catalog.auto_cool_id;
  runtime->snapshot.scene_count = runtime->catalog.scene_count;
  memset(runtime->snapshot.scenes, 0, sizeof(runtime->snapshot.scenes));
  for (i = 0; i < runtime->catalog.scene_count; i++) {
    runtime->snapshot.scenes[i] = runtime->catalog.scenes[i].metadata;
  }
}

static void lirc_drain(int fd)
{
  uint32_t samples[32];

  while (read(fd, samples, sizeof(samples)) > 0) {
  }
}

static int capture_frame(struct ir_runtime_s *runtime, uint32_t *durations,
                         uint16_t *count_out, uint32_t *total_out)
{
  uint64_t deadline = ir_now_ms() + IR_CAPTURE_TIMEOUT_MS;
  uint16_t count = 0;
  uint64_t total = 0;
  bool started = false;

  while (ir_now_ms() < deadline) {
    struct pollfd pfd;
    uint32_t samples[32];
    int remaining = (int)(deadline - ir_now_ms());
    ssize_t n;
    unsigned int i;
    int ret;

    if (atomic_load(&runtime->cancel_learning)) {
      return -ECANCELED;
    }
    pfd.fd = runtime->lirc_fd;
    pfd.events = POLLIN | POLLERR;
    pfd.revents = 0;
    ret = poll(&pfd, 1, remaining > 100 ? 100 : remaining);
    if (ret < 0) {
      if (errno == EINTR) {
        continue;
      }
      return -errno;
    }
    if (ret == 0) {
      continue;
    }
    if (pfd.revents & POLLERR) {
      int read_errno = 0;
      n = read(runtime->lirc_fd, samples, sizeof(samples));
      if (n < 0) {
        read_errno = errno;
      }
      syslog(LOG_WARNING,
             "[ir_scene] capture poll error revents=0x%lx read=%ld errno=%d\n",
             (unsigned long)pfd.revents, (long)n, read_errno);
      return n < 0 ? -read_errno : -EOVERFLOW;
    }
    n = read(runtime->lirc_fd, samples, sizeof(samples));
    if (n < 0) {
      if (errno == EAGAIN || errno == EINTR) {
        continue;
      }
      return -errno;
    }
    if ((n % (ssize_t)sizeof(uint32_t)) != 0) {
      return -EPROTO;
    }
    for (i = 0; i < (unsigned int)n / sizeof(uint32_t); i++) {
      uint32_t sample = samples[i];
      uint32_t value = LIRC_VALUE(sample);
      bool pulse = LIRC_IS_PULSE(sample);

      if (LIRC_IS_TIMEOUT(sample)) {
        if (started) {
          goto complete;
        }
        continue;
      }
      if (!pulse && !LIRC_IS_SPACE(sample)) {
        continue;
      }
      if (!started && !pulse) {
        continue;
      }
      if (value == 0) {
        return -EBADMSG;
      }
      started = true;
      if (count > 0 && (((count - 1) & 1) == (pulse ? 0 : 1))) {
        if ((uint64_t)durations[count - 1] + value > LIRC_VALUE_MASK) {
          return -EOVERFLOW;
        }
        durations[count - 1] += value;
      } else {
        if (count >= IR_SCENE_MAX_EVENTS) {
          return -E2BIG;
        }
        if ((count & 1) != (pulse ? 0 : 1)) {
          return -EBADMSG;
        }
        durations[count++] = value;
      }
    }
  }
  return -ETIMEDOUT;

complete:
  /* A trailing idle space is transport padding rather than part of a scene. */
  if (count > 0 && !(count & 1)) {
    count--;
  }
  if (count == 0 || !(count & 1)) {
    return -EBADMSG;
  }
  for (unsigned int i = 0; i < count; i++) {
    total += durations[i];
  }
  *count_out = count;
  *total_out = total > UINT32_MAX ? UINT32_MAX : (uint32_t)total;
  if (total < IR_MIN_FRAME_US || total > IR_MAX_FRAME_US) {
    const char *reason = total < IR_MIN_FRAME_US ? "short" : "long";
    syslog(LOG_WARNING,
           "[ir_scene] capture range error reason=%s "
           "event_count=%u total_us=%" PRIu64 " min_us=%u max_us=%u\n",
           reason, (unsigned int)count, total,
           (unsigned int)IR_MIN_FRAME_US, (unsigned int)IR_MAX_FRAME_US);
    return -ERANGE;
  }
  return 0;
}

static int catalog_add_learned(struct ir_runtime_s *runtime,
                               struct ir_scene_metadata_s *metadata,
                               const uint32_t *durations, uint16_t count)
{
  struct ir_catalog_s *next;
  struct ir_scene_record_s *record;
  uint64_t total = 0;
  unsigned int i;
  int ret;

  next = calloc(1, sizeof(*next));
  if (!next) {
    return -ENOMEM;
  }
  pthread_mutex_lock(&runtime->lock);
  *next = runtime->catalog;
  pthread_mutex_unlock(&runtime->lock);
  if (next->scene_count >= IR_SCENE_MAX_SCENES) {
    free(next);
    return -ENOSPC;
  }
  for (i = 0; i < next->scene_count; i++) {
    if (metadata_same_key(metadata, &next->scenes[i].metadata)) {
      free(next);
      return -EEXIST;
    }
  }
  if (next->next_scene_id == 0 || next->next_scene_id == UINT32_MAX) {
    free(next);
    return -EOVERFLOW;
  }
  record = &next->scenes[next->scene_count];
  memset(record, 0, sizeof(*record));
  metadata->id = next->next_scene_id++;
  metadata->event_count = count;
  for (i = 0; i < count; i++) {
    record->durations[i] = durations[i];
    total += durations[i];
  }
  metadata->total_us = (uint32_t)total;
  record->metadata = *metadata;
  next->scene_count++;
  next->generation++;
  ret = persist_catalog(runtime, next);
  if (ret < 0) {
    free(next);
    return ret;
  }
  pthread_mutex_lock(&runtime->lock);
  runtime->catalog = *next;
  runtime->snapshot.storage_state = IR_SCENE_STORAGE_OK;
  runtime->snapshot.storage_rc = 0;
  snapshot_refresh_locked(runtime);
  pthread_mutex_unlock(&runtime->lock);
  free(next);
  return 0;
}

static void *learning_worker(void *arg)
{
  struct ir_learn_work_s *work = arg;
  struct ir_runtime_s *runtime = work->runtime;
  uint32_t *captured = NULL;
  uint16_t captured_count = 0;
  uint32_t captured_total = 0;
  const char *stage = "allocate";
  int ret = -ENOMEM;

  captured = calloc(IR_SCENE_MAX_EVENTS, sizeof(uint32_t));
  if (!captured) {
    goto out;
  }

  lirc_drain(runtime->lirc_fd);
  stage = "capture";
  ret = capture_frame(runtime, captured, &captured_count, &captured_total);
  if (ret < 0) {
    goto out;
  }

  stage = "persist";
  ret = catalog_add_learned(runtime, &work->metadata,
                            captured, captured_count);

out:
  if (ret < 0 && ret != -ECANCELED) {
    syslog(LOG_WARNING,
           "[ir_scene] learning failed stage=%s rc=%d "
           "event_count=%u total_us=%" PRIu32 "\n",
           stage, ret, (unsigned int)captured_count, captured_total);
  }
  free(captured);
  lirc_drain(runtime->lirc_fd);
  pthread_mutex_lock(&runtime->lock);
  runtime->worker_running = false;
  runtime->snapshot.learning = 0;
  runtime->snapshot.state = ret == 0 || ret == -ECANCELED
                              ? IR_SCENE_SERVICE_IDLE
                              : IR_SCENE_SERVICE_ERROR;
  runtime->snapshot.last_operation_rc = ret;
  pthread_mutex_unlock(&runtime->lock);
  syslog(ret == 0 ? LOG_INFO : LOG_WARNING,
         "[ir_scene] learning finished: %d\n", ret);
  free(work);
  return NULL;
}

static bool storage_mutable(const struct ir_runtime_s *runtime)
{
  return runtime->snapshot.storage_state == IR_SCENE_STORAGE_OK ||
         runtime->snapshot.storage_state == IR_SCENE_STORAGE_FIRST_BOOT;
}

static int start_learning(struct ir_runtime_s *runtime,
                          struct ir_scene_metadata_s metadata)
{
  struct ir_learn_work_s *work;
  pthread_attr_t attr;
  pthread_t thread;
  unsigned int i;
  int ret;

  ret = metadata_prepare(&metadata);
  if (ret < 0) {
    return ret;
  }
  pthread_mutex_lock(&runtime->lock);
  if (!runtime->snapshot.device_ready) {
    ret = runtime->snapshot.device_rc ? runtime->snapshot.device_rc : -ENODEV;
  } else if (!storage_mutable(runtime)) {
    ret = runtime->snapshot.storage_rc ? runtime->snapshot.storage_rc : -EROFS;
  } else if (runtime->worker_running ||
             runtime->snapshot.state == IR_SCENE_SERVICE_SENDING) {
    ret = -EBUSY;
  } else if (runtime->catalog.scene_count >= IR_SCENE_MAX_SCENES) {
    ret = -ENOSPC;
  } else {
    ret = 0;
    for (i = 0; i < runtime->catalog.scene_count; i++) {
      if (metadata_same_key(&metadata,
                            &runtime->catalog.scenes[i].metadata)) {
        ret = -EEXIST;
        break;
      }
    }
  }
  if (ret < 0) {
    pthread_mutex_unlock(&runtime->lock);
    return ret;
  }

  work = calloc(1, sizeof(*work));
  if (!work) {
    pthread_mutex_unlock(&runtime->lock);
    return -ENOMEM;
  }
  work->runtime = runtime;
  work->metadata = metadata;
  atomic_store(&runtime->cancel_learning, false);
  runtime->worker_running = true;
  runtime->snapshot.learning = 1;
  runtime->snapshot.state = IR_SCENE_SERVICE_LEARNING;
  runtime->snapshot.last_operation_rc = -EINPROGRESS;
  pthread_mutex_unlock(&runtime->lock);

  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  ret = pthread_create(&thread, &attr, learning_worker, work);
  pthread_attr_destroy(&attr);
  if (ret != 0) {
    pthread_mutex_lock(&runtime->lock);
    runtime->worker_running = false;
    runtime->snapshot.learning = 0;
    runtime->snapshot.state = IR_SCENE_SERVICE_ERROR;
    runtime->snapshot.last_operation_rc = -ret;
    pthread_mutex_unlock(&runtime->lock);
    free(work);
    return -ret;
  }
  return 0;
}

static int resolve_scene(const struct ir_catalog_s *catalog,
                         enum ir_scene_selector_e selector, uint32_t scene_id)
{
  unsigned int i;

  switch (selector) {
    case IR_SCENE_BY_ID:
      return catalog_find(catalog, scene_id);
    case IR_SCENE_DEFAULT_ON:
      return catalog->default_on_id
               ? catalog_find(catalog, catalog->default_on_id) : -1;
    case IR_SCENE_AUTO_COOL:
      return catalog->auto_cool_id
               ? catalog_find(catalog, catalog->auto_cool_id) : -1;
    case IR_SCENE_OFF:
      for (i = 0; i < catalog->scene_count; i++) {
        if (catalog->scenes[i].metadata.is_off) {
          return (int)i;
        }
      }
      return -1;
    default:
      return -1;
  }
}

static int send_scene(struct ir_runtime_s *runtime,
                      enum ir_scene_selector_e selector, uint32_t scene_id,
                      struct ir_scene_send_result_s *result)
{
  const struct ir_scene_record_s *scene;
  ssize_t expected = 0;
  ssize_t written = -1;
  uint32_t first_duration;
  uint32_t last_duration;
  int write_errno = 0;
  int index;
  int ret;

  memset(result, 0, sizeof(*result));
  pthread_mutex_lock(&runtime->lock);
  if (!runtime->snapshot.device_ready) {
    ret = runtime->snapshot.device_rc ? runtime->snapshot.device_rc : -ENODEV;
    pthread_mutex_unlock(&runtime->lock);
    result->device_rc = ret;
    return ret;
  }
  if (runtime->worker_running ||
      runtime->snapshot.state == IR_SCENE_SERVICE_SENDING) {
    pthread_mutex_unlock(&runtime->lock);
    return -EBUSY;
  }
  index = resolve_scene(&runtime->catalog, selector, scene_id);
  if (index < 0) {
    pthread_mutex_unlock(&runtime->lock);
    return -ENOENT;
  }
  scene = &runtime->catalog.scenes[index];
  first_duration = scene->metadata.event_count > 0 ? scene->durations[0] : 0;
  last_duration = scene->metadata.event_count > 0
                      ? scene->durations[scene->metadata.event_count - 1]
                      : 0;
  runtime->snapshot.state = IR_SCENE_SERVICE_SENDING;
  runtime->snapshot.last_operation_rc = -EINPROGRESS;
  pthread_mutex_unlock(&runtime->lock);

  syslog(LOG_INFO,
         "[ir_scene] send start id=%lu selector=%d events=%u "
         "total_us=%lu carrier=%lu duty=%u first=%lu last=%lu\n",
         (unsigned long)scene->metadata.id, selector,
         (unsigned int)scene->metadata.event_count,
         (unsigned long)scene->metadata.total_us,
         (unsigned long)scene->metadata.carrier_hz,
         (unsigned int)scene->metadata.duty_percent,
         (unsigned long)first_duration, (unsigned long)last_duration);

  ret = ioctl(runtime->lirc_fd, LIRC_SET_SEND_CARRIER,
              scene->metadata.carrier_hz);
  if (ret >= 0) {
    ret = ioctl(runtime->lirc_fd, LIRC_SET_SEND_DUTY_CYCLE,
                scene->metadata.duty_percent);
  }
  if (ret >= 0) {
    expected = (ssize_t)scene->metadata.event_count * sizeof(uint32_t);
    written = write(runtime->lirc_fd, scene->durations, (size_t)expected);
    if (written < 0) {
      write_errno = errno;
      ret = -write_errno;
    } else {
      ret = written == expected ? 0 : -EIO;
    }
  } else {
    write_errno = errno;
    ret = -write_errno;
    written = -1;
  }
  syslog(LOG_INFO,
         "[ir_scene] send write expected=%ld written=%ld errno=%d rc=%d\n",
         (long)expected, (long)written, write_errno, ret);
  lirc_drain(runtime->lirc_fd);

  pthread_mutex_lock(&runtime->lock);
  runtime->snapshot.state = ret == 0 ? IR_SCENE_SERVICE_IDLE
                                     : IR_SCENE_SERVICE_ERROR;
  runtime->snapshot.last_operation_rc = ret;
  runtime->snapshot.device_rc = ret;
  if (ret == 0) {
    runtime->snapshot.last_sent_id = scene->metadata.id;
    result->scene_id = scene->metadata.id;
    result->sent = 1;
  }
  pthread_mutex_unlock(&runtime->lock);
  result->device_rc = ret;
  return ret;
}

static int persist_selector(struct ir_runtime_s *runtime, uint32_t scene_id,
                            bool auto_cool)
{
  struct ir_catalog_s *next;
  int index;
  int ret;

  next = calloc(1, sizeof(*next));
  if (!next) {
    return -ENOMEM;
  }
  pthread_mutex_lock(&runtime->lock);
  if (!storage_mutable(runtime)) {
    ret = runtime->snapshot.storage_rc ? runtime->snapshot.storage_rc : -EROFS;
    pthread_mutex_unlock(&runtime->lock);
    free(next);
    return ret;
  }
  if (runtime->worker_running ||
      runtime->snapshot.state == IR_SCENE_SERVICE_SENDING) {
    pthread_mutex_unlock(&runtime->lock);
    free(next);
    return -EBUSY;
  }
  *next = runtime->catalog;
  pthread_mutex_unlock(&runtime->lock);
  index = catalog_find(next, scene_id);
  if (index < 0 || next->scenes[index].metadata.is_off) {
    free(next);
    return -EINVAL;
  }
  if (auto_cool && next->scenes[index].metadata.mode != IR_SCENE_MODE_COOL) {
    free(next);
    return -EINVAL;
  }
  if (auto_cool) {
    next->auto_cool_id = scene_id;
  } else {
    next->default_on_id = scene_id;
  }
  next->generation++;
  ret = persist_catalog(runtime, next);
  if (ret < 0) {
    free(next);
    return ret;
  }
  pthread_mutex_lock(&runtime->lock);
  runtime->catalog = *next;
  runtime->snapshot.storage_state = IR_SCENE_STORAGE_OK;
  runtime->snapshot.storage_rc = 0;
  runtime->snapshot.last_operation_rc = 0;
  snapshot_refresh_locked(runtime);
  pthread_mutex_unlock(&runtime->lock);
  free(next);
  return 0;
}

static int delete_scene(struct ir_runtime_s *runtime, uint32_t scene_id)
{
  struct ir_catalog_s *next;
  int index;
  int ret;

  next = calloc(1, sizeof(*next));
  if (!next) {
    return -ENOMEM;
  }
  pthread_mutex_lock(&runtime->lock);
  if (!storage_mutable(runtime)) {
    ret = runtime->snapshot.storage_rc ? runtime->snapshot.storage_rc : -EROFS;
    pthread_mutex_unlock(&runtime->lock);
    free(next);
    return ret;
  }
  if (runtime->worker_running ||
      runtime->snapshot.state == IR_SCENE_SERVICE_SENDING) {
    pthread_mutex_unlock(&runtime->lock);
    free(next);
    return -EBUSY;
  }
  *next = runtime->catalog;
  pthread_mutex_unlock(&runtime->lock);
  index = catalog_find(next, scene_id);
  if (index < 0) {
    free(next);
    return -ENOENT;
  }
  if ((unsigned int)index + 1 < next->scene_count) {
    memmove(&next->scenes[index], &next->scenes[index + 1],
            (next->scene_count - (unsigned int)index - 1) *
              sizeof(next->scenes[0]));
  }
  memset(&next->scenes[next->scene_count - 1], 0, sizeof(next->scenes[0]));
  next->scene_count--;
  if (next->default_on_id == scene_id) {
    next->default_on_id = 0;
  }
  if (next->auto_cool_id == scene_id) {
    next->auto_cool_id = 0;
  }
  next->generation++;
  ret = persist_catalog(runtime, next);
  if (ret < 0) {
    free(next);
    return ret;
  }
  pthread_mutex_lock(&runtime->lock);
  runtime->catalog = *next;
  runtime->snapshot.storage_state = IR_SCENE_STORAGE_OK;
  runtime->snapshot.storage_rc = 0;
  runtime->snapshot.last_operation_rc = 0;
  snapshot_refresh_locked(runtime);
  pthread_mutex_unlock(&runtime->lock);
  free(next);
  return 0;
}

static void ir_realtime_deadline(struct timespec *deadline, int timeout_ms)
{
  clock_gettime(CLOCK_REALTIME, deadline);
  deadline->tv_sec += timeout_ms / 1000;
  deadline->tv_nsec += (long)(timeout_ms % 1000) * 1000000;
  if (deadline->tv_nsec >= 1000000000) {
    deadline->tv_sec++;
    deadline->tv_nsec -= 1000000000;
  }
}

static void send_reply(const struct ir_command_s *command,
                       const struct ir_reply_s *reply)
{
  struct timespec deadline;
  mqd_t mq;

  if (!command->reply_queue[0]) {
    return;
  }
  mq = mq_open(command->reply_queue, O_WRONLY | O_NONBLOCK);
  if (mq == (mqd_t)-1) {
    return;
  }
  ir_realtime_deadline(&deadline, 200);
  mq_timedsend(mq, (const char *)reply, sizeof(*reply), 0, &deadline);
  mq_close(mq);
}

static bool find_dedup(struct ir_runtime_s *runtime, uint64_t request_id,
                       struct ir_reply_s *reply)
{
  unsigned int i;

  if (!request_id) {
    return false;
  }
  for (i = 0; i < IR_DEDUP_COUNT; i++) {
    if (runtime->dedup[i].valid &&
        runtime->dedup[i].request_id == request_id) {
      *reply = runtime->dedup[i].reply;
      return true;
    }
  }
  return false;
}

static void remember_reply(struct ir_runtime_s *runtime, uint64_t request_id,
                           const struct ir_reply_s *reply)
{
  struct ir_dedup_s *entry;

  if (!request_id) {
    return;
  }
  entry = &runtime->dedup[runtime->dedup_next++ % IR_DEDUP_COUNT];
  entry->valid = true;
  entry->request_id = request_id;
  entry->reply = *reply;
}

static void handle_command(struct ir_runtime_s *runtime,
                           const struct ir_command_s *command)
{
  struct ir_reply_s reply;

  memset(&reply, 0, sizeof(reply));
  reply.version = IR_SCENE_IPC_VERSION;
  reply.opcode = command->opcode;
  if (find_dedup(runtime, command->request_id, &reply)) {
    send_reply(command, &reply);
    return;
  }
  if (command->version != IR_SCENE_IPC_VERSION) {
    reply.rc = -EPROTO;
    goto done;
  }
  if (command->service_generation &&
      command->service_generation != runtime->snapshot.service_generation) {
    reply.rc = -ESTALE;
    goto done;
  }

  switch (command->opcode) {
    case IR_OP_PING:
    case IR_OP_GET_SNAPSHOT:
      reply.rc = 0;
      break;
    case IR_OP_LEARN_BEGIN:
      reply.rc = start_learning(runtime, command->metadata);
      break;
    case IR_OP_LEARN_CANCEL:
      pthread_mutex_lock(&runtime->lock);
      if (!runtime->worker_running) {
        reply.rc = -EALREADY;
      } else {
        atomic_store(&runtime->cancel_learning, true);
        reply.rc = 0;
      }
      pthread_mutex_unlock(&runtime->lock);
      break;
    case IR_OP_SEND:
      reply.rc = send_scene(runtime,
                            (enum ir_scene_selector_e)command->selector,
                            command->scene_id, &reply.send);
      break;
    case IR_OP_SET_DEFAULT:
      reply.rc = persist_selector(runtime, command->scene_id, false);
      break;
    case IR_OP_SET_AUTO_COOL:
      reply.rc = persist_selector(runtime, command->scene_id, true);
      break;
    case IR_OP_DELETE:
      reply.rc = delete_scene(runtime, command->scene_id);
      break;
    default:
      reply.rc = -ENOSYS;
      break;
  }

done:
  pthread_mutex_lock(&runtime->lock);
  reply.snapshot = runtime->snapshot;
  pthread_mutex_unlock(&runtime->lock);
  remember_reply(runtime, command->request_id, &reply);
  send_reply(command, &reply);
}

static int ir_service_task(int argc, char *argv[])
{
  struct ir_runtime_s *runtime = &g_runtime;
  struct mq_attr attr;
  struct ir_command_s command;
  unsigned int priority;
  int ret;

  (void)argc;
  (void)argv;
  memset(runtime, 0, sizeof(*runtime));
  runtime->command_mq = (mqd_t)-1;
  runtime->lirc_fd = -1;
  runtime->active_slot = -1;
  pthread_mutex_init(&runtime->lock, NULL);
  atomic_init(&runtime->cancel_learning, false);
  runtime->snapshot.version = IR_SCENE_IPC_VERSION;
  runtime->snapshot.service_generation =
    atomic_fetch_add(&g_generation_sequence, 1);
  runtime->snapshot.state = IR_SCENE_SERVICE_IDLE;

  ret = load_catalog(runtime);
  if (ret == 0) {
    runtime->snapshot.storage_state = (uint8_t)(runtime->active_slot < 0
                                       ? IR_SCENE_STORAGE_FIRST_BOOT
                                       : IR_SCENE_STORAGE_OK);
    runtime->snapshot.storage_rc = 0;
  } else if (ret == -EPROTONOSUPPORT) {
    runtime->snapshot.storage_state = IR_SCENE_STORAGE_INCOMPATIBLE;
    runtime->snapshot.storage_rc = ret;
  } else if (ret == -EUCLEAN) {
    runtime->snapshot.storage_state = IR_SCENE_STORAGE_SPLIT_BRAIN;
    runtime->snapshot.storage_rc = ret;
  } else {
    runtime->snapshot.storage_state = IR_SCENE_STORAGE_CORRUPT;
    runtime->snapshot.storage_rc = ret;
  }
  snapshot_refresh_locked(runtime);

  runtime->lirc_fd = open(IR_DEVICE_PATH, O_RDWR | O_NONBLOCK);
  if (runtime->lirc_fd < 0) {
    runtime->snapshot.device_rc = -errno;
  } else if (ioctl(runtime->lirc_fd, LIRC_SET_REC_MODE,
                   LIRC_MODE_MODE2) < 0 ||
             ioctl(runtime->lirc_fd, LIRC_SET_SEND_MODE,
                   LIRC_MODE_PULSE) < 0) {
    runtime->snapshot.device_rc = -errno;
    close(runtime->lirc_fd);
    runtime->lirc_fd = -1;
  } else {
    runtime->snapshot.device_ready = 1;
    runtime->snapshot.device_rc = 0;
    lirc_drain(runtime->lirc_fd);
  }

  memset(&attr, 0, sizeof(attr));
  attr.mq_maxmsg = IR_COMMAND_DEPTH;
  attr.mq_msgsize = sizeof(command);
  runtime->command_mq = mq_open(IR_COMMAND_QUEUE,
                               O_RDONLY | O_CREAT | O_EXCL | O_NONBLOCK,
                               0600, &attr);
  if (runtime->command_mq == (mqd_t)-1) {
    ret = -errno;
    goto out;
  }
  pthread_mutex_lock(&g_service_lock);
  g_service_pid = getpid();
  g_service_generation = runtime->snapshot.service_generation;
  pthread_mutex_unlock(&g_service_lock);
  syslog(LOG_INFO, "[ir_scene] ready: device=%d storage=%d scenes=%u\n",
         runtime->snapshot.device_rc, runtime->snapshot.storage_rc,
         runtime->snapshot.scene_count);

  for (;;) {
    ssize_t n = mq_receive(runtime->command_mq, (char *)&command,
                           sizeof(command), &priority);
    if (n == sizeof(command)) {
      handle_command(runtime, &command);
      continue;
    }
    if (n < 0 && errno != EAGAIN && errno != EINTR) {
      ret = -errno;
      break;
    }
    usleep(10000);
  }

out:
  if (runtime->command_mq != (mqd_t)-1) {
    mq_close(runtime->command_mq);
    mq_unlink(IR_COMMAND_QUEUE);
  }
  if (runtime->lirc_fd >= 0) {
    close(runtime->lirc_fd);
  }
  pthread_mutex_destroy(&runtime->lock);
  pthread_mutex_lock(&g_service_lock);
  if (g_service_pid == getpid()) {
    g_service_pid = -1;
    g_service_generation = 0;
  }
  pthread_mutex_unlock(&g_service_lock);
  return ret;
}

static int ir_request_raw(struct ir_command_s *command,
                          struct ir_reply_s *reply, int timeout_ms)
{
  struct mq_attr attr;
  struct timespec deadline;
  mqd_t reply_mq = (mqd_t)-1;
  mqd_t command_mq = (mqd_t)-1;
  unsigned int priority;
  int ret = -ETIMEDOUT;

  snprintf(command->reply_queue, sizeof(command->reply_queue),
           IR_REPLY_PREFIX "%d_%08" PRIx32, getpid(),
           (uint32_t)command->request_id);
  mq_unlink(command->reply_queue);
  memset(&attr, 0, sizeof(attr));
  attr.mq_maxmsg = IR_REPLY_DEPTH;
  attr.mq_msgsize = sizeof(*reply);
  reply_mq = mq_open(command->reply_queue,
                     O_RDONLY | O_CREAT | O_EXCL, 0600, &attr);
  if (reply_mq == (mqd_t)-1) {
    ret = -errno;
    goto out;
  }
  command_mq = mq_open(IR_COMMAND_QUEUE, O_WRONLY);
  if (command_mq == (mqd_t)-1) {
    ret = -errno;
    goto out;
  }
  ir_realtime_deadline(&deadline, 200);
  if (mq_timedsend(command_mq, (const char *)command,
                   sizeof(*command), 0, &deadline) < 0) {
    ret = -errno;
    goto out;
  }
  ir_realtime_deadline(&deadline, timeout_ms);
  if (mq_timedreceive(reply_mq, (char *)reply, sizeof(*reply),
                      &priority, &deadline) != sizeof(*reply)) {
    ret = -errno;
    goto out;
  }
  ret = reply->version == IR_SCENE_IPC_VERSION ? reply->rc : -EPROTO;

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

int ir_scene_manager_ensure_started(void)
{
  static char *const argv[] = {"ir_scene_service", NULL};
  struct ir_command_s command;
  struct ir_reply_s reply;
  uint64_t deadline;
  int ret = -EIO;

  pthread_mutex_lock(&g_service_lock);
  if (!ir_pid_alive(g_service_pid)) {
    mq_unlink(IR_COMMAND_QUEUE);
    g_service_pid = task_create("ir_scene_service",
                                CONFIG_IR_SCENE_MANAGER_PRIORITY,
                                CONFIG_IR_SCENE_MANAGER_STACKSIZE,
                                ir_service_task, argv);
    if (g_service_pid < 0) {
      ret = -errno;
      pthread_mutex_unlock(&g_service_lock);
      return ret;
    }
  }
  pthread_mutex_unlock(&g_service_lock);

  deadline = ir_now_ms() + IR_SERVICE_READY_MS;
  do {
    memset(&command, 0, sizeof(command));
    memset(&reply, 0, sizeof(reply));
    command.version = IR_SCENE_IPC_VERSION;
    command.opcode = IR_OP_PING;
    command.request_id = atomic_fetch_add(&g_request_sequence, 1);
    ret = ir_request_raw(&command, &reply, 250);
    if (ret == 0) {
      pthread_mutex_lock(&g_service_lock);
      g_service_generation = reply.snapshot.service_generation;
      pthread_mutex_unlock(&g_service_lock);
      return 0;
    }
    usleep(20000);
  } while (ir_now_ms() < deadline);
  return ret;
}

static int ir_request(enum ir_opcode_e opcode, uint32_t scene_id,
                      enum ir_scene_selector_e selector,
                      const struct ir_scene_metadata_s *metadata,
                      struct ir_reply_s *reply)
{
  struct ir_command_s command;
  int ret;

  ret = ir_scene_manager_ensure_started();
  if (ret < 0) {
    return ret;
  }
  memset(&command, 0, sizeof(command));
  memset(reply, 0, sizeof(*reply));
  command.version = IR_SCENE_IPC_VERSION;
  command.opcode = opcode;
  command.request_id = atomic_fetch_add(&g_request_sequence, 1);
  pthread_mutex_lock(&g_service_lock);
  command.service_generation = g_service_generation;
  pthread_mutex_unlock(&g_service_lock);
  command.scene_id = scene_id;
  command.selector = selector;
  if (metadata) {
    command.metadata = *metadata;
  }
  return ir_request_raw(&command, reply, IR_REQUEST_TIMEOUT_MS);
}

int ir_scene_manager_get_snapshot(struct ir_scene_snapshot_s *snapshot)
{
  struct ir_reply_s reply;
  int ret;

  if (!snapshot) {
    return -EINVAL;
  }
  ret = ir_request(IR_OP_GET_SNAPSHOT, 0, 0, NULL, &reply);
  if (ret == 0) {
    *snapshot = reply.snapshot;
  }
  return ret;
}

int ir_scene_manager_learn_begin(const struct ir_scene_metadata_s *metadata)
{
  struct ir_reply_s reply;
  if (!metadata) {
    return -EINVAL;
  }
  return ir_request(IR_OP_LEARN_BEGIN, 0, 0, metadata, &reply);
}

int ir_scene_manager_learn_cancel(void)
{
  struct ir_reply_s reply;
  return ir_request(IR_OP_LEARN_CANCEL, 0, 0, NULL, &reply);
}

int ir_scene_manager_send(enum ir_scene_selector_e selector, uint32_t scene_id,
                          struct ir_scene_send_result_s *result)
{
  struct ir_reply_s reply;
  int ret;

  if (!result || selector < IR_SCENE_BY_ID || selector > IR_SCENE_AUTO_COOL) {
    return -EINVAL;
  }
  memset(result, 0, sizeof(*result));
  ret = ir_request(IR_OP_SEND, scene_id, selector, NULL, &reply);
  *result = reply.send;
  return ret;
}

int ir_scene_manager_set_default(uint32_t scene_id)
{
  struct ir_reply_s reply;
  return ir_request(IR_OP_SET_DEFAULT, scene_id, 0, NULL, &reply);
}

int ir_scene_manager_set_auto_cooling(uint32_t scene_id)
{
  struct ir_reply_s reply;
  return ir_request(IR_OP_SET_AUTO_COOL, scene_id, 0, NULL, &reply);
}

int ir_scene_manager_delete_scene(uint32_t scene_id)
{
  struct ir_reply_s reply;
  return ir_request(IR_OP_DELETE, scene_id, 0, NULL, &reply);
}

int main(int argc, char *argv[])
{
  struct ir_scene_snapshot_s snapshot;
  int ret;

  (void)argc;
  (void)argv;
  ret = ir_scene_manager_get_snapshot(&snapshot);
  if (ret < 0) {
    fprintf(stderr, "ir_scene_manager: start failed: %d\n", ret);
    return EXIT_FAILURE;
  }
  printf("IR scene manager ready: device=%d storage=%d scenes=%u generation=%" PRIu64 "\n",
         snapshot.device_rc, snapshot.storage_rc, snapshot.scene_count,
         snapshot.catalog_generation);
  return EXIT_SUCCESS;
}

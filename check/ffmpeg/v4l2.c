/* A camera of Linux that exists only in a program, for `v4l2.sh`. As a library that is loaded
 * before the others (`LD_PRELOAD`), it answers what FFmpeg asks of `/dev/video-none`, in the way of
 * the driver for USB cameras (uvcvideo). Everything else goes on to the system.
 *
 * It has 640x480 with 30 raw pictures in a second and 1280x720 with 10, as JPEG 1280x720 and
 * 3840x2160 with 30, and as H.264 640x480 with 30.
 * The brightness of the raw pictures goes from 16 to 196 in steps of 20, and then from 16 again.
 * The environment says how the camera behaves:
 *
 *     CAMERA_JPEG       the file with the JPEG picture
 *     CAMERA_H264       the file with the frames of H.264, each behind a delimiter
 *     CAMERA_FIRST      the milliseconds until the first picture, 50 without it
 *     CAMERA_DAMAGED    the pictures 0, N, 2 N and so on are damaged
 *     CAMERA_STOPS      no more pictures come after so many
 *     CAMERA_UNPLUGGED  after so many pictures the camera is gone
 *     CAMERA_NO_RATE    the driver does not tell the rate */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define NAME "/dev/video-none"
#define MOST 32

static const struct {
  uint32_t kind, width, height, rate;
} modes[] = {{V4L2_PIX_FMT_YUYV, 640, 480, 30},
             {V4L2_PIX_FMT_YUYV, 1280, 720, 10},
             {V4L2_PIX_FMT_MJPEG, 1280, 720, 30},
             {V4L2_PIX_FMT_MJPEG, 3840, 2160, 30},
             {V4L2_PIX_FMT_H264, 640, 480, 30}};
#define MODES (sizeof modes / sizeof *modes)

/* A buffer is with the program, in the queue of the driver, or filled. */
typedef struct buffer {
  uint8_t *bytes;
  bool queued, done;
  struct timespec at;
  uint32_t used, flags;
} buffer;

static struct {
  pthread_mutex_t lock;
  pthread_cond_t wake;
  pthread_t thread;
  /* The open file that has set the mode. No other can, as long as it is open. */
  int owner;
  size_t mode;
  buffer buffers[MOST];
  uint32_t count;
  /* The numbers of the buffers in the queue, and of those that are filled, the oldest first. */
  uint32_t queue[MOST], queued, done[MOST], filled;
  bool streaming, stopping, gone;
} camera = {.lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER, .owner = -1};

/* The files that this library opened, which are `/dev/null` to the system. */
static struct {
  bool mine, waits;
} files[4096];

static long setting(const char *name, long without) {
  const char *value = getenv(name);
  return value != NULL && value[0] != '\0' ? atol(value) : without;
}

static void *system_function(const char *name) {
  void *f = dlsym(RTLD_NEXT, name);
  if (f == NULL) abort();
  return f;
}
#define SYSTEM(name) ((__typeof__(&name))system_function(#name))

static size_t size_of(size_t mode) { return (size_t)modes[mode].width * modes[mode].height * 2; }

/* Copies the next frame of the file with those of H.264. After the last one comes the first. */
static size_t next_frame(uint8_t *to) {
  static uint8_t all[4000000];
  static size_t length, at;
  if (length == 0) {
    FILE *f = fopen(getenv("CAMERA_H264"), "rb");
    length = f != NULL ? fread(all, 1, sizeof all, f) : 0;
    if (length == 0 || length == sizeof all) abort();
    fclose(f);
  }
  const uint8_t *end = memmem(all + at + 1, length - at - 1, "\0\0\0\1\x09", 5);
  size_t size = end != NULL ? (size_t)(end - all) - at : length - at;
  memcpy(to, all + at, size);
  at = end != NULL ? at + size : 0;
  return size;
}

/* Fills a buffer with the picture `number`. */
static void fill(buffer *b, long number) {
  size_t size = size_of(camera.mode);
  if (modes[camera.mode].kind == V4L2_PIX_FMT_MJPEG) {
    FILE *f = fopen(getenv("CAMERA_JPEG"), "rb");
    size = f != NULL ? fread(b->bytes, 1, size, f) : 0;
    if (f != NULL) fclose(f);
  } else if (modes[camera.mode].kind == V4L2_PIX_FMT_H264) {
    size = next_frame(b->bytes);
  } else {
    const uint8_t pair[2] = {(uint8_t)(16 + number % 10 * 20), 128};
    for (size_t i = 0; i < size; i += 2) memcpy(b->bytes + i, pair, 2);
  }
  long damaged = setting("CAMERA_DAMAGED", 0);
  bool bad = damaged > 0 && number % damaged == 0;
  b->used = (uint32_t)(bad ? size / 2 : size);
  b->flags = bad ? V4L2_BUF_FLAG_ERROR : 0;
}

/* Moves the oldest buffer of the queue to those that are filled. With the lock held. */
static buffer *take(void) {
  uint32_t index = camera.queue[0];
  memmove(camera.queue, camera.queue + 1, --camera.queued * sizeof *camera.queue);
  camera.done[camera.filled++] = index;
  buffer *b = &camera.buffers[index];
  b->queued = false;
  b->done = true;
  return b;
}

static void *run(void *unused) {
  (void)unused;
  struct timespec next;
  clock_gettime(CLOCK_MONOTONIC, &next);
  long wait = setting("CAMERA_FIRST", 50) * 1000000, every = 1000000000 / modes[camera.mode].rate;
  long stops = setting("CAMERA_STOPS", -1), unplugged = setting("CAMERA_UNPLUGGED", -1);
  for (long number = 0;; number++) {
    next.tv_nsec += number == 0 ? wait : every;
    next.tv_sec += next.tv_nsec / 1000000000;
    next.tv_nsec %= 1000000000;
    pthread_mutex_lock(&camera.lock);
    while (!camera.stopping &&
           pthread_cond_clockwait(&camera.wake, &camera.lock, CLOCK_MONOTONIC, &next) == 0) {}
    bool gone = unplugged >= 0 && number >= unplugged;
    /* What is in the queue comes back as damaged first. */
    while (gone && camera.queued > 0) {
      buffer *b = take();
      b->used = 0;
      b->flags = V4L2_BUF_FLAG_ERROR;
      b->at = next;
    }
    /* Without a buffer in the queue, the picture is lost. */
    if (!camera.stopping && !gone && camera.queued > 0 && (stops < 0 || number < stops)) {
      buffer *b = take();
      fill(b, number);
      b->at = next;
    }
    bool stopping = camera.stopping;
    pthread_cond_broadcast(&camera.wake);
    pthread_mutex_unlock(&camera.lock);
    if (stopping) return NULL;
    if (gone) {
      usleep(20000);
      pthread_mutex_lock(&camera.lock);
      camera.gone = true;
      pthread_cond_broadcast(&camera.wake);
      pthread_mutex_unlock(&camera.lock);
      return NULL;
    }
  }
}

static void stop(void) {
  if (!camera.streaming) return;
  pthread_mutex_lock(&camera.lock);
  camera.stopping = true;
  pthread_cond_broadcast(&camera.wake);
  pthread_mutex_unlock(&camera.lock);
  pthread_join(camera.thread, NULL);
  camera.streaming = camera.stopping = false;
  camera.queued = camera.filled = 0;
  for (uint32_t i = 0; i < camera.count; i++)
    camera.buffers[i].queued = camera.buffers[i].done = false;
}

static void drop_buffers(void) {
  for (uint32_t i = 0; i < camera.count; i++) free(camera.buffers[i].bytes);
  memset(camera.buffers, 0, sizeof camera.buffers);
  camera.count = 0;
}

static int fail(int error) {
  errno = error;
  return -1;
}

/* The mode that comes nearest: the pixels first, then the size. */
static size_t nearest(const struct v4l2_pix_format *wish) {
  uint32_t kind = modes[0].kind;
  for (size_t i = 0; i < MODES; i++)
    if (modes[i].kind == wish->pixelformat) kind = wish->pixelformat;
  size_t best = MODES;
  int64_t least = 0;
  for (size_t i = 0; i < MODES; i++) {
    int64_t area = (int64_t)modes[i].width * modes[i].height;
    int64_t off = llabs(area - (int64_t)wish->width * wish->height);
    if (modes[i].kind != kind || (best < MODES && off >= least)) continue;
    best = i;
    least = off;
  }
  return best;
}

static void describe(struct v4l2_pix_format *f) {
  f->width = modes[camera.mode].width;
  f->height = modes[camera.mode].height;
  f->pixelformat = modes[camera.mode].kind;
  f->field = V4L2_FIELD_NONE;
  f->bytesperline = f->pixelformat == V4L2_PIX_FMT_YUYV ? f->width * 2 : 0;
  f->sizeimage = (uint32_t)size_of(camera.mode);
}

static int dequeue(int fd, struct v4l2_buffer *to) {
  pthread_mutex_lock(&camera.lock);
  while (!camera.gone && camera.filled == 0 && files[fd].waits)
    pthread_cond_wait(&camera.wake, &camera.lock);
  int error = camera.gone ? ENODEV : camera.filled == 0 ? EAGAIN : 0;
  if (error == 0) {
    uint32_t index = camera.done[0];
    memmove(camera.done, camera.done + 1, --camera.filled * sizeof *camera.done);
    buffer *b = &camera.buffers[index];
    b->done = false;
    to->index = index;
    to->bytesused = b->used;
    to->flags = b->flags;
    to->timestamp.tv_sec = b->at.tv_sec;
    to->timestamp.tv_usec = b->at.tv_nsec / 1000;
  }
  pthread_mutex_unlock(&camera.lock);
  return error == 0 ? 0 : fail(error);
}

static int answer(int fd, uint32_t request, void *arg) {
  if (camera.gone) return fail(ENODEV);
  switch (request) {
    case VIDIOC_QUERYCAP: {
      struct v4l2_capability *c = arg;
      memset(c, 0, sizeof *c);
      c->capabilities = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
      return 0;
    }
    case VIDIOC_G_INPUT: *(int *)arg = 0; return 0;
    case VIDIOC_S_INPUT: return 0;
    case VIDIOC_ENUMINPUT: {
      struct v4l2_input *i = arg;
      if (i->index > 0) return fail(EINVAL);
      i->type = V4L2_INPUT_TYPE_CAMERA;
      i->std = 0;
      return 0;
    }
    case VIDIOC_G_FMT: describe(&((struct v4l2_format *)arg)->fmt.pix); return 0;
    case VIDIOC_S_FMT: {
      if (camera.owner >= 0 && camera.owner != fd) return fail(EBUSY);
      camera.owner = fd;
      struct v4l2_pix_format *f = &((struct v4l2_format *)arg)->fmt.pix;
      camera.mode = nearest(f);
      describe(f);
      return 0;
    }
    case VIDIOC_G_PARM:
    case VIDIOC_S_PARM: {
      struct v4l2_captureparm *p = &((struct v4l2_streamparm *)arg)->parm.capture;
      bool told = setting("CAMERA_NO_RATE", 0) == 0;
      p->capability = told ? V4L2_CAP_TIMEPERFRAME : 0;
      p->timeperframe.numerator = told ? 1 : 0;
      p->timeperframe.denominator = told ? modes[camera.mode].rate : 0;
      return 0;
    }
    case VIDIOC_REQBUFS: {
      struct v4l2_requestbuffers *r = arg;
      if (camera.owner != fd) return fail(EBUSY);
      if (r->count > MOST) r->count = MOST;
      drop_buffers();
      camera.count = r->count;
      for (uint32_t i = 0; i < camera.count; i++)
        if ((camera.buffers[i].bytes = malloc(size_of(camera.mode))) == NULL) return fail(ENOMEM);
      return 0;
    }
    case VIDIOC_QUERYBUF: {
      struct v4l2_buffer *b = arg;
      if (b->index >= camera.count) return fail(EINVAL);
      b->length = (uint32_t)size_of(camera.mode);
      b->m.offset = b->index * 4096;
      return 0;
    }
    case VIDIOC_QBUF: {
      uint32_t index = ((struct v4l2_buffer *)arg)->index;
      if (index >= camera.count) return fail(EINVAL);
      buffer *b = &camera.buffers[index];
      pthread_mutex_lock(&camera.lock);
      bool with_program = !b->queued && !b->done;
      if (with_program) {
        b->queued = true;
        camera.queue[camera.queued++] = index;
      }
      pthread_mutex_unlock(&camera.lock);
      return with_program ? 0 : fail(EINVAL);
    }
    case VIDIOC_DQBUF: return dequeue(fd, arg);
    case VIDIOC_STREAMON:
      camera.streaming = pthread_create(&camera.thread, NULL, run, NULL) == 0;
      return camera.streaming ? 0 : fail(ENOMEM);
    case VIDIOC_STREAMOFF: stop(); return 0;
    default: return fail(ENOTTY);
  }
}

/* ---- In place of the functions of the C library ---- */

static int open_camera(int flags) {
  int fd = SYSTEM(open)("/dev/null", O_RDWR);
  if (fd < 0) return fd;
  files[fd].mine = true;
  files[fd].waits = (flags & O_NONBLOCK) == 0;
  return fd;
}

int open(const char *name, int flags, ...) {
  va_list more;
  va_start(more, flags);
  mode_t mode = flags & (O_CREAT | __O_TMPFILE) ? va_arg(more, mode_t) : 0;
  va_end(more);
  return strcmp(name, NAME) == 0 ? open_camera(flags) : SYSTEM(open)(name, flags, mode);
}

int open64(const char *name, int flags, ...) {
  va_list more;
  va_start(more, flags);
  mode_t mode = flags & (O_CREAT | __O_TMPFILE) ? va_arg(more, mode_t) : 0;
  va_end(more);
  return strcmp(name, NAME) == 0 ? open_camera(flags) : SYSTEM(open64)(name, flags, mode);
}

static bool is_mine(int fd) {
  return fd >= 0 && fd < (int)(sizeof files / sizeof *files) && files[fd].mine;
}

int ioctl(int fd, unsigned long request, ...) {
  va_list more;
  va_start(more, request);
  void *arg = va_arg(more, void *);
  va_end(more);
  return is_mine(fd) ? answer(fd, (uint32_t)request, arg) : SYSTEM(ioctl)(fd, request, arg);
}

void *mmap(void *at, size_t size, int may, int flags, int fd, off_t from) {
  if (is_mine(fd)) return camera.buffers[from / 4096].bytes;
  return SYSTEM(mmap)(at, size, may, flags, fd, from);
}

void *mmap64(void *at, size_t size, int may, int flags, int fd, off64_t from) {
  if (is_mine(fd)) return camera.buffers[from / 4096].bytes;
  return SYSTEM(mmap64)(at, size, may, flags, fd, from);
}

int munmap(void *at, size_t size) {
  for (uint32_t i = 0; i < camera.count; i++)
    if (camera.buffers[i].bytes == at) return 0;
  return SYSTEM(munmap)(at, size);
}

int close(int fd) {
  if (is_mine(fd)) {
    files[fd].mine = false;
    if (camera.owner == fd) {
      stop();
      drop_buffers();
      camera.owner = -1;
    }
  }
  return SYSTEM(close)(fd);
}

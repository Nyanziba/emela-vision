/* Host functions for SystemFfmpeg (lib.emel), over the libraries of FFmpeg.
 *
 * Each open video has a thread of its own, the only one that calls FFmpeg for it. The runtime's
 * thread only puts jobs into the queue of the video and takes pictures out of it. So a slow camera
 * or network stops the fiber that waits for it, and no other. */
#ifndef EMELA_FFMPEG
#error EMELA_CC_ARGS lacks the flags of FFmpeg. Set it to what `flags.sh ffmpeg` prints (see the README).
#endif
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include <libavcodec/avcodec.h>
#include <libavdevice/avdevice.h>
#include <libavformat/avformat.h>
#include <libavutil/avstring.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/parseutils.h>
#include <libavutil/pixdesc.h>
#include <libavutil/time.h>
#include <libswscale/swscale.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#endif

#include "emela.h"

/* A timer this long keeps the event loop waiting for a task that a thread holds. */
#define KEEP_MS (24LL * 60 * 60 * 1000)
/* How long closing a written video waits for a network that does not take the rest of it. */
#define CLOSE_LIMIT_US (5LL * 1000 * 1000)
/* The pictures that are decoded ahead of the fiber that takes them. */
#define AHEAD 2
/* libx264 and others need more than the 512 KiB that macOS gives to a thread. */
#define STACK_SIZE (8 * 1024 * 1024)
/* How long a camera of macOS may take for its first picture, and for each one after it. */
#define FIRST_LIMIT_US (10LL * 1000 * 1000)
#define NEXT_LIMIT_US (5LL * 1000 * 1000)
/* How many threads may wait for a camera of macOS that was given up. */
#define STUCK_LIMIT 8
/* The longest pause in an AVI or an MP4. */
#define PAUSE_LIMIT_US (30LL * 24 * 60 * 60 * 1000 * 1000)
/* So many damaged pictures in a row are no accident. A driver of Linux holds 32 of them. */
#define DAMAGED_LIMIT 100

static const AVRational MICROSECONDS = {1, 1000000};
/* A rate that nobody knows. */
static const AVRational UNKNOWN = {0, 1};

static void *zalloc(size_t n) {
  void *p = calloc(1, n == 0 ? 1 : n);
  if (p == NULL) {
    fputs("emela: out of memory\n", stderr);
    abort();
  }
  return p;
}

static char *copy_text(const char *s) {
  size_t n = strlen(s) + 1;
  return memcpy(zalloc(n), s, n);
}

/* ---- What FFmpeg says about a failure ---- */

/* What FFmpeg logged as errors on this thread, since it was last cleared. */
static _Thread_local char said[900];

/* Puts `text` behind it, or `...` in the place of the first one for which there is no room. */
static void say(const char *between, const char *text) {
  size_t before = strlen(said), room = sizeof said - before;
  if (before >= 3 && strcmp(said + before - 3, "...") == 0) return;
  if (before == 0) between = "";
  bool fits = strlen(between) + strlen(text) + 4 < room;
  snprintf(said + before, room, "%s%s", fits ? between : "", fits ? text : "...");
}

/* What the options ask of a camera. 0 and AV_PIX_FMT_NONE stand for anything. */
typedef struct wish {
  int width, height;
  AVRational rate;
  enum AVPixelFormat pixels;
} wish;

#if defined(__APPLE__)
/* A camera of macOS while it is opened. What there is, FFmpeg tells only in its log. */
typedef struct search {
  /* The name that the caller gave, whether a camera fits it, and whether it is all of the name of
   * that camera, and not only the start. */
  const char *name;
  bool found, exact;
  /* What FFmpeg gets to open that camera, what it logs when it does, and whether it opened another
   * one: a camera can come or go after the list. */
  char url[900], opened[900];
  bool other;
  /* Whether the cameras are being listed, and the list for a message. */
  bool listing;
  char cameras[600];
  /* The mode of the camera that is nearest to the wish. Without one, the width is 0. */
  wish wish;
  int width, height;
  double rate;
  /* The size of the mode that was logged last. */
  int last_width, last_height;
  /* Whether the camera did not take its mode. */
  bool refused;
} search;
static _Thread_local search *looking;

/* The names of iPhones can start with an invisible mark (U+200E), which nobody types. */
static const char *unmarked(const char *name) {
  av_strstart(name, "\xe2\x80\x8e", &name);
  return name;
}

/* Whether FFmpeg finds the camera by its name. It takes the first one whose name starts like this,
 * `4K Camera` for the number 4, and what is behind a colon for a microphone. */
static bool is_clear(const search *s, const char *name) {
  char quoted[sizeof s->url];
  snprintf(quoted, sizeof quoted, "`%s", name);
  int number;
  return strstr(s->cameras, quoted) == NULL && sscanf(name, "%d", &number) != 1 &&
         strchr(name, ':') == NULL && !av_strstart(name, "default", NULL) &&
         !av_strstart(name, "none", NULL);
}

/* Takes note of a camera in the list. The numbers after the cameras are the screens, and who asks
 * for a camera must not get one. So FFmpeg gets the name, and the number only if it has to: once a
 * camera has gone, that is the number of something else. */
static void note_device(search *s, int number, const char *name) {
  if (av_strstart(name, "Capture screen ", NULL)) return;
  bool clear = is_clear(s, name);
  size_t before = strlen(s->cameras);
  if (before + strlen(name) + 20 < sizeof s->cameras)
    snprintf(s->cameras + before, sizeof s->cameras - before, "%s%d `%s`", before > 0 ? ", " : "",
             number, name);
  if (s->exact || s->name[0] == '\0') return;
  char *end;
  long wanted = strtol(s->name, &end, 10);
  const char *its = unmarked(name), *mine = unmarked(s->name);
  s->exact = *end == '\0' ? wanted == number : strcmp(its, mine) == 0;
  if (!s->exact && (*end == '\0' || s->found || !av_strstart(its, mine, NULL))) return;
  s->found = true;
  if (clear) av_strlcpy(s->url, name, sizeof s->url);
  else snprintf(s->url, sizeof s->url, "%d", number);
  snprintf(s->opened, sizeof s->opened, "'%s' opened", name);
}

/* How far a mode is from what suits most programs: first pictures that move, then 1280x720, then 30
 * of them in a second. */
static double distance(int width, int height, double rate) {
  double size = fabs(log((double)width * height / (1280 * 720))) + (width < height);
  return (rate < 24 ? 30 - rate : 0) * 1000 + size * 10 + fabs(rate - 30) / 100;
}

static void note_mode(search *s, int width, int height, double rate) {
  if (s->wish.width > 0 && (width != s->wish.width || height != s->wish.height)) return;
  if (s->wish.rate.num > 0 && fabs(rate - av_q2d(s->wish.rate)) >= 0.01) return;
  if (s->width > 0 &&
      distance(s->width, s->height, s->rate) <= distance(width, height, rate))
    return;
  s->width = width;
  s->height = height;
  s->rate = rate;
}

/* Takes note of a line of the log. The modes go to `said` in a shorter form: a USB camera has more
 * than a hundred. Of the rates of a mode, FFmpeg takes only the greatest. */
static void note(search *s, char *line, size_t size) {
  int number, from = 0, width, height;
  double least, most;
  if (line[0] == '\'' && s->opened[0] != '\0') s->other = strcmp(line, s->opened) != 0;
  /* The microphones have numbers of their own. */
  if (av_strstart(line, "AVFoundation audio", NULL)) s->listing = false;
  if (av_strstart(line, "Configuration of video device failed", NULL)) s->refused = true;
  if (s->listing && sscanf(line, "[%d]%n", &number, &from) == 1 && line[from] == ' ')
    note_device(s, number, line + from + 1);
  if (sscanf(line, " %dx%d@[%lf %lf]fps", &width, &height, &least, &most) == 4) {
    note_mode(s, width, height, most);
    bool same = width == s->last_width && height == s->last_height;
    if (same) snprintf(line, size, "%.4g", most);
    else snprintf(line, size, "%dx%d@%.4g", width, height, most);
    say(same ? "," : "; ", line);
    line[0] = '\0';
    s->last_width = width;
    s->last_height = height;
  }
}
#endif

static void on_log(void *ctx, int level, const char *format, va_list args) {
  int most = AV_LOG_ERROR;
#if defined(__APPLE__)
  if (looking != NULL) most = AV_LOG_DEBUG;
#endif
  if (level > most) return;
  char line[sizeof said];
  int prefix = 0;
  av_log_format_line2(ctx, level, format, args, line, sizeof line, &prefix);
  size_t n = strlen(line);
  if (n > 0 && line[n - 1] == '\n') line[--n] = '\0';
#if defined(__APPLE__)
  /* It wants the names of the cameras with the spaces at their ends. */
  if (looking != NULL) note(looking, line, sizeof line);
  n = strlen(line);
#endif
  while (n > 0 && line[n - 1] == ' ') line[--n] = '\0';
  if (level <= AV_LOG_ERROR && n > 0 && strstr(said, line) == NULL) say("; ", line);
}

static void set_up(void) {
  av_log_set_callback(on_log);
  avdevice_register_all();
}
static pthread_once_t once = PTHREAD_ONCE_INIT;

/* `what: FFmpeg's name of the error (what it logged)`. */
static void explain(char *out, size_t size, const char *what, int code) {
  char name[AV_ERROR_MAX_STRING_SIZE] = "";
  if (code != 0) av_strerror(code, name, sizeof name);
  snprintf(out, size, "%s%s%s%s%s%s", what, name[0] ? ": " : "", name, said[0] ? " (" : "", said,
           said[0] ? ")" : "");
}

/* ---- A video and its queue ---- */

enum kind { JOB_NEXT, JOB_WRITE, JOB_FINISH };

/* A fiber that waits for the thread of a video. */
typedef struct job {
  struct job *next;
  em_task *task;
  enum kind kind;
  /* The image to write. Its bytes stay valid until the task completes. */
  const uint8_t *data;
  size_t len;
  int32_t width, height;
  enum AVPixelFormat pixels;
  int64_t time;
} job;

/* A frame on its way to Emela, or the reason why there is none. */
typedef struct picture {
  struct picture *next;
  em_task *task;
  char *error;
  int64_t time;
  int32_t width, height;
  uint8_t *data;
  size_t len;
} picture;

/* Where a step to the right and a step down in a decoded picture go in the shown one. */
typedef struct turn {
  int right_x, right_y, down_x, down_y;
} turn;

typedef struct video {
  pthread_mutex_t lock;
  pthread_cond_t wake;
  /* Everything down to `closing` is guarded by `lock`. */
  em_task *opening;
  job *jobs, **jobs_end;
  /* Decoded pictures that no fiber has asked for yet, and those that were given to a fiber. */
  picture *ready, **ready_end;
  int ready_count;
  picture *given;
  /* Nothing more will be decoded: because of `failure`, or because the video ended. */
  bool ended;
  char *failure;
  /* The fiber that was opening the video is gone, so nobody will close it. */
  bool abandoned;
  /* The opening has failed, but the thread still waits for a camera, and nothing can end that. */
  bool stuck;
  bool closed;
  em_task *closing;

  /* Read by the interrupt callback of FFmpeg. */
  atomic_bool stop, open;
  atomic_llong stop_at;

  /* Set before the thread starts, and its own from then on. */
  bool writing;
  char *url, *format, *codec;
  AVDictionary *options;
  /* The size of the images; to read, 0 is that of the video. */
  int32_t width, height;
  enum AVPixelFormat pixels;
  bool latest;
  /* To write; the thread sets it for a camera of macOS. */
  AVRational rate;
  int64_t bit_rate;

  /* The thread's own. The runtime's thread reads these after the open has completed, and they do
   * not change any more. */
  char error[1000];
  int32_t info_width, info_height;
  double info_rate;
  const char *info_codec;

  /* The thread's own. */
  AVFormatContext *file;
  AVCodecContext *coder;
  AVStream *stream;
  AVPacket *packet, *newer;
  AVFrame *frame, *converted;
  struct SwsContext *scaler;
  struct {
    int width, height, format, space, range, to_width, to_height;
  } fitted;
  /* To read: the time of the first picture, the time of the last one, and the time between two. And
   * what the clock of the video said with the last one. */
  int64_t start, last, step, clock;
  /* The first picture, if the video was not open without it. */
  picture *first;
  /* Whether a picture was decoded, whether something was not, and why nothing more can be read. */
  bool any, broken;
  char *cut;
  /* Whether it is a stream or a device, a `Camera` of macOS, and a camera of Linux. */
  bool live, mac, v4l2;
  /* How long a camera of macOS gives no picture, when that was last counted, and whether this is one
   * of the `stuck_threads`. */
  int64_t waited, counted_at;
  bool among_stuck;
  /* The damaged pictures since the last good one. */
  int damaged;
  /* Whether other programs can change the size of the camera, and the bytes of its first
   * picture. */
  bool shared;
  int first_size;
  /* Whether the pictures of a camera of Linux stand alone, as raw and JPEG ones do. */
  bool alone;
  /* Whether a stream has no times, and when its last packet came. */
  bool untimed;
  int64_t arrived;
  /* To write: the last time in microseconds and in ticks. */
  int64_t last_time, last_tick;
  bool steady, drained;
  /* Whether it is an AVI, the time of its first frame, and its last place that is taken. */
  bool avi;
  int64_t origin, place;
  /* Whether it is an MP4 or one of its kin. */
  bool mp4;
  /* What went wrong with a file that the container opened itself, and how FFmpeg opens and closes
   * these. */
  atomic_int inner;
  int (*open_inner)(AVFormatContext *, AVIOContext **, const char *, int, AVDictionary **);
#if LIBAVFORMAT_VERSION_MAJOR < 59
  void (*close_inner)(AVFormatContext *, AVIOContext *);
#else
  int (*close_inner)(AVFormatContext *, AVIOContext *);
#endif
  /* Whether the key frames of a stream are placed here, the time of the last one, and the frames
   * since then. */
  bool paced;
  int64_t last_key;
  int since_key;
} video;

static void keep_waiting(em_task *task, void *ctx) { em_after(KEEP_MS, task, keep_waiting, ctx); }

/* FFmpeg asks while it waits for a network. A video that is read, or not open yet, is given up at
 * once. One that is written may first send what it still has. */
static int interrupted(void *ctx) {
  video *v = ctx;
  /* While it opens a camera, FFmpeg asks for the first picture again and again without a pause. */
  if (v->v4l2 && !atomic_load(&v->open)) av_usleep(2000);
  if (!atomic_load(&v->stop)) return 0;
  return !v->writing || !atomic_load(&v->open) ||
         av_gettime_relative() - atomic_load(&v->stop_at) > CLOSE_LIMIT_US;
}

static void ask_to_stop(video *v) {
  atomic_store(&v->stop_at, av_gettime_relative());
  atomic_store(&v->stop, true);
}

/* Takes the first job out of the queue, or the one of `task`. With the lock held. */
static job *take_job(video *v, em_task *task) {
  job **at = &v->jobs;
  while (task != NULL && *at != NULL && (*at)->task != task) at = &(*at)->next;
  job *j = *at;
  if (j != NULL) {
    *at = j->next;
    if (*at == NULL) v->jobs_end = at;
  }
  return j;
}

static void free_picture(picture *p) {
  free(p->error);
  free(p->data);
  free(p);
}

static void free_pictures(picture *p) {
  while (p != NULL) {
    picture *next = p->next;
    free_picture(p);
    p = next;
  }
}

/* Whether `url` starts with a scheme such as `rtsp://`, and is not a file. */
static bool is_stream(const char *url) {
  const char *colon = strstr(url, "://");
  return colon != NULL && strcspn(url, "/.") > (size_t)(colon - url) && strncmp(url, "file:", 5) != 0;
}

/* ---- Conversion ---- */

static int color_space(const AVFrame *f) {
  switch (f->colorspace) {
    case AVCOL_SPC_BT709: return SWS_CS_ITU709;
    case AVCOL_SPC_FCC: return SWS_CS_FCC;
    case AVCOL_SPC_SMPTE240M: return SWS_CS_SMPTE240M;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL: return SWS_CS_BT2020;
    default: return SWS_CS_DEFAULT;
  }
}

/* Whether the values go from 0 to the greatest one. Without a mark, FFmpeg's scaler takes these
 * formats for such (`handle_jpeg`), and Emela's `Gray8` is one of them. */
static bool full_range(const AVFrame *f) {
  switch (f->format) {
    case AV_PIX_FMT_GRAY8:
    case AV_PIX_FMT_YA8:
    case AV_PIX_FMT_GRAY9LE:
    case AV_PIX_FMT_GRAY9BE:
    case AV_PIX_FMT_GRAY10LE:
    case AV_PIX_FMT_GRAY10BE:
    case AV_PIX_FMT_GRAY12LE:
    case AV_PIX_FMT_GRAY12BE:
    case AV_PIX_FMT_GRAY14LE:
    case AV_PIX_FMT_GRAY14BE:
    case AV_PIX_FMT_GRAY16LE:
    case AV_PIX_FMT_GRAY16BE:
    case AV_PIX_FMT_YA16LE:
    case AV_PIX_FMT_YA16BE:
    case AV_PIX_FMT_YUVJ420P:
    case AV_PIX_FMT_YUVJ411P:
    case AV_PIX_FMT_YUVJ422P:
    case AV_PIX_FMT_YUVJ444P:
    case AV_PIX_FMT_YUVJ440P: return f->color_range != AVCOL_RANGE_MPEG;
    default: return f->color_range == AVCOL_RANGE_JPEG;
  }
}

/* Fits the scaler to pictures like `from` and `to`, which can change within a video. The flags are
 * those of the `ffmpeg` command, so that both give the same pixels. */
static int fit_scaler(video *v, const AVFrame *from, const AVFrame *to) {
  int space = color_space(from), to_space = color_space(to), range = full_range(from);
  /* Gray has no colors, so it takes the matrix of the other side. With two of them, FFmpeg would
   * go through RGB. */
  if (to->format == AV_PIX_FMT_GRAY8) to_space = space;
  if (from->format == AV_PIX_FMT_GRAY8) space = to_space;
  if (v->scaler != NULL && v->fitted.width == from->width && v->fitted.height == from->height &&
      v->fitted.format == from->format && v->fitted.space == space && v->fitted.range == range &&
      v->fitted.to_width == to->width && v->fitted.to_height == to->height)
    return 0;
  sws_freeContext(v->scaler);
  v->scaler = sws_getContext(from->width, from->height, from->format, to->width, to->height,
                             to->format, SWS_BICUBIC, NULL, NULL, NULL);
  if (v->scaler == NULL) return AVERROR(EINVAL);
  sws_setColorspaceDetails(v->scaler, sws_getCoefficients(space), range,
                           sws_getCoefficients(to_space), full_range(to), 0, 1 << 16, 1 << 16);
  v->fitted.width = from->width;
  v->fitted.height = from->height;
  v->fitted.format = from->format;
  v->fitted.space = space;
  v->fitted.range = range;
  v->fitted.to_width = to->width;
  v->fitted.to_height = to->height;
  return 0;
}

static int convert(video *v, const AVFrame *from, AVFrame *to) {
  int e = fit_scaler(v, from, to);
  if (e < 0) return e;
  return sws_scale(v->scaler, (const uint8_t *const *)from->data, from->linesize, 0, from->height,
                   to->data, to->linesize);
}

/* ---- Reading ---- */

static const turn UPRIGHT = {1, 0, 0, 1};

static int sign(int32_t n) { return (n > 0) - (n < 0); }

/* The turn that the video asks for, as those of phones do. One that is not by right angles is
 * left out. */
static turn turn_of(video *v, const AVFrame *f) {
  const int32_t *m = NULL;
  const AVFrameSideData *own = av_frame_get_side_data(f, AV_FRAME_DATA_DISPLAYMATRIX);
  if (own != NULL && own->size >= 9 * sizeof *m) {
    m = (const int32_t *)own->data;
  } else {
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 30, 100)
    const AVPacketSideData *all =
        av_packet_side_data_get(v->stream->codecpar->coded_side_data,
                                v->stream->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
    if (all != NULL && all->size >= 9 * sizeof *m) m = (const int32_t *)all->data;
#else
    m = (const int32_t *)av_stream_get_side_data(v->stream, AV_PKT_DATA_DISPLAYMATRIX, NULL);
#endif
  }
  if (m == NULL) return UPRIGHT;
  turn t = {sign(m[0]), sign(m[1]), sign(m[3]), sign(m[4])};
  bool lying = t.right_x == 0 && t.right_y != 0 && t.down_x != 0 && t.down_y == 0;
  bool standing = t.right_x != 0 && t.right_y == 0 && t.down_x == 0 && t.down_y != 0;
  return lying || standing ? t : UPRIGHT;
}

/* Writes the picture `f` without gaps to `out`, turned by `t`. */
static void copy_turned(const AVFrame *f, int each, turn t, uint8_t *out) {
  ptrdiff_t width = t.right_x != 0 ? f->width : f->height;
  ptrdiff_t height = t.right_x != 0 ? f->height : f->width;
  ptrdiff_t left = t.right_x + t.down_x < 0 ? width - 1 : 0;
  ptrdiff_t top = t.right_y + t.down_y < 0 ? height - 1 : 0;
  ptrdiff_t right = (t.right_y * width + t.right_x) * each;
  ptrdiff_t down = (t.down_y * width + t.down_x) * each;
  uint8_t *first = out + (top * width + left) * each;
  for (int y = 0; y < f->height; y++) {
    const uint8_t *from = f->data[0] + (ptrdiff_t)y * f->linesize[0];
    uint8_t *to = first + y * down;
    if (t.right_x == 1) {
      memcpy(to, from, (size_t)width * (size_t)each);
    } else if (each == 1) {
      for (int x = 0; x < f->width; x++, to += right) *to = from[x];
    } else {
      for (int x = 0; x < f->width; x++, to += right, from += 3) memcpy(to, from, 3);
    }
  }
}

static int unknown_option(video *v, const char *name) {
  snprintf(v->error, sizeof v->error, "FFmpeg has no option `%s` for this", name);
  return AVERROR_OPTION_NOT_FOUND;
}

static wish wish_of(const AVDictionary *options) {
  wish w = {0, 0, UNKNOWN, AV_PIX_FMT_NONE};
  const AVDictionaryEntry *size = av_dict_get(options, "video_size", NULL, 0);
  const AVDictionaryEntry *rate = av_dict_get(options, "framerate", NULL, 0);
  const AVDictionaryEntry *pixels = av_dict_get(options, "pixel_format", NULL, 0);
  if (pixels == NULL) pixels = av_dict_get(options, "input_format", NULL, 0);
  if (size != NULL && av_parse_video_size(&w.width, &w.height, size->value) < 0)
    w.width = w.height = 0;
  if (rate != NULL && av_parse_video_rate(&w.rate, rate->value) < 0) w.rate = UNKNOWN;
  if (pixels != NULL) w.pixels = av_get_pix_fmt(pixels->value);
  return w;
}

/* Opens the file, the stream or the device with the options that are left. */
static int open_file(video *v, const AVInputFormat *format) {
  v->file = avformat_alloc_context();
  if (v->file == NULL) return AVERROR(ENOMEM);
  v->file->interrupt_callback = (AVIOInterruptCB){interrupted, v};
  if (v->v4l2) {
    /* A camera that has stopped would otherwise hold the thread, and closing it would never end.
     * The caller's own `fflags` can clear the flag, so it comes behind them, as a number: it has no
     * name. */
    char nonblock[16];
    snprintf(nonblock, sizeof nonblock, "+%d", AVFMT_FLAG_NONBLOCK);
    av_dict_set(&v->options, "fflags", nonblock, AV_DICT_APPEND);
  }
  return avformat_open_input(&v->file, v->url, (void *)format, &v->options);
}

/* Counts how long a camera of macOS gives no picture. The computer may have slept, or the program
 * may have been stopped, so no step counts for more than it can take. */
static void count_wait(video *v) {
  int64_t now = av_gettime_relative();
  v->waited += FFMIN(now - v->counted_at, 200000);
  v->counted_at = now;
}

static void begin_wait(video *v) {
  v->waited = 0;
  v->counted_at = av_gettime_relative();
}

#if defined(__APPLE__)
/* The threads that wait in FFmpeg for the first picture of a camera, but for no fiber. */
static atomic_int stuck_threads;

/* FFmpeg looks for the first picture after each turn of the run loop of this thread. There is
 * nothing else in the loop, so without this timer a turn would take no time, and a core would be
 * busy. FFmpeg looks for ever, though, and asks nobody: after the limit only the fiber can go
 * on. */
static void on_look(CFRunLoopTimerRef timer, void *ctx) {
  (void)timer;
  video *v = ctx;
  CFRunLoopStop(CFRunLoopGetCurrent());
  if (v->among_stuck) return;
  count_wait(v);
  pthread_mutex_lock(&v->lock);
  em_task *opening = v->waited > FIRST_LIMIT_US ? v->opening : NULL;
  if (opening != NULL) {
    v->opening = NULL;
    v->stuck = true;
    snprintf(v->error, sizeof v->error,
             "the camera gives no picture: is the lid closed, or does macOS still ask whether the "
             "app that started this program may use the camera?");
  }
  v->among_stuck = v->stuck || v->abandoned;
  pthread_mutex_unlock(&v->lock);
  if (v->among_stuck) atomic_fetch_add(&stuck_threads, 1);
  if (opening != NULL) em_complete_handle(opening, v);
}

/* Opens a camera with the options of the caller, and with the others where they say nothing. The
 * pixels are RGB, because the system knows the colors of the camera, and FFmpeg does not tell
 * them. */
static int open_mode(video *v, const AVInputFormat *format, search *s, const AVDictionary *asked,
                     int width, int height, double rate) {
  if (v->among_stuck) return AVERROR_EXIT;
  char size[40], times[40];
  snprintf(size, sizeof size, "%dx%d", width, height);
  snprintf(times, sizeof times, "%f", rate);
  avformat_close_input(&v->file);
  av_dict_free(&v->options);
  av_dict_copy(&v->options, asked, 0);
  av_dict_set(&v->options, "video_size", size, AV_DICT_DONT_OVERWRITE);
  av_dict_set(&v->options, "framerate", times, AV_DICT_DONT_OVERWRITE);
  av_dict_set(&v->options, "pixel_format", v->pixels == AV_PIX_FMT_GRAY8 ? "nv12" : "bgr0",
              AV_DICT_DONT_OVERWRITE);
  v->rate = wish_of(v->options).rate;
  s->refused = false;
  s->last_width = 0;
  said[0] = '\0';
  int e = open_file(v, format);
  /* Another program that opens the camera has it locked until it runs, which can take a second. */
  for (int i = 0; i < 60 && e < 0 && strstr(said, "Could not lock device") != NULL; i++) {
    if (atomic_load(&v->stop)) break;
    av_usleep(50 * 1000);
    said[0] = '\0';
    e = open_file(v, format);
  }
  /* Then FFmpeg leaves the camera at a rate of its own, and says so only in its log. */
  if (s->refused) v->rate = UNKNOWN;
  return e;
}

/* Opens a camera with what the caller asked for. Else it has 1280x720 and 30 pictures in a second,
 * or what comes nearest to it: FFmpeg would take the last size in its list, which can be one that
 * stands upright, and 29.97 pictures, which most cameras refuse. */
static int open_mode_near(video *v, const AVInputFormat *format, search *s) {
  AVDictionary *asked = v->options;
  v->options = NULL;
  int e = open_mode(v, format, s, asked, 1280, 720, 30);
  if (e < 0 && s->width > 0) e = open_mode(v, format, s, asked, s->width, s->height, s->rate);
  bool own_size = av_dict_get(asked, "video_size", NULL, 0) != NULL;
  bool own_rate = av_dict_get(asked, "framerate", NULL, 0) != NULL;
  if (e < 0 && s->last_width > 0 && own_rate && !own_size) {
    const char *modes = strstr(said, "Supported modes");
    snprintf(v->error, sizeof v->error, "no size of the camera has this `framerate` (%s)",
             modes != NULL ? modes : said);
  }
  /* Many USB cameras have a size twice, as JPEG and raw, and FFmpeg takes the raw one, which is
   * slow if it is large. This one is not. */
  if (e >= 0 && s->refused && !own_size) {
    e = open_mode(v, format, s, asked, 640, 480, 30);
    if (e < 0) e = open_mode(v, format, s, asked, 1280, 720, 30);
  }
  if (e >= 0 && s->refused && own_rate) {
    snprintf(v->error, sizeof v->error,
             "the camera refuses this `framerate` at this size; a smaller `video_size` may "
             "have it");
    e = AVERROR(EINVAL);
  }
  av_dict_free(&asked);
  return e;
}

/* Finds the camera in the list, and opens it. */
static int open_mac_camera(video *v, const AVInputFormat *format) {
  search s = {.name = v->url, .listing = true, .wish = wish_of(v->options)};
  looking = &s;
  AVFormatContext *nothing = NULL;
  AVDictionary *list = NULL;
  av_dict_set(&list, "list_devices", "1", 0);
  avformat_open_input(&nothing, "", (void *)format, &list);
  av_dict_free(&list);
  s.listing = false;
  int e = AVERROR(ENODEV);
  if (atomic_load(&stuck_threads) >= STUCK_LIMIT) {
    snprintf(v->error, sizeof v->error,
             "%d openings still wait for a picture, and only a new start of the program ends them",
             STUCK_LIMIT);
  } else if (!s.found && strcmp(v->url, "default") != 0) {
    snprintf(v->error, sizeof v->error, "there is no such camera; the cameras are: %s",
             s.cameras[0] != '\0' ? s.cameras : "none");
  } else {
    if (s.found) {
      free(v->url);
      v->url = copy_text(s.url);
    }
    begin_wait(v);
    CFRunLoopTimerContext about = {0, v, NULL, NULL, NULL};
    CFRunLoopTimerRef timer =
        CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent(), 0.01, 0, 0, on_look, &about);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopDefaultMode);
    e = open_mode_near(v, format, &s);
    CFRunLoopTimerInvalidate(timer);
    CFRelease(timer);
    if (e >= 0 && s.other) {
      snprintf(v->error, sizeof v->error, "the cameras changed while this one was opened");
      e = AVERROR(ENODEV);
    }
    if (v->stuck) e = AVERROR_EXIT;
    if (v->among_stuck) atomic_fetch_sub(&stuck_threads, 1);
    begin_wait(v);
  }
  looking = NULL;
  return e;
}
#endif

/* Whether a camera gives what was asked for. A driver of Linux takes what comes nearest, and FFmpeg
 * says so only in its log. On macOS, another program can set the camera at the same time. */
static bool as_asked(video *v, wish w) {
  const AVStream *s = v->file->streams[0];
  const AVCodecParameters *p = s->codecpar;
  bool raw = p->codec_id == AV_CODEC_ID_RAWVIDEO;
  AVRational told = s->avg_frame_rate;
  double rate = told.num > 0 && told.den > 0 ? av_q2d(told) : 0;
  if ((w.width == 0 || (p->width == w.width && p->height == w.height)) &&
      (w.pixels == AV_PIX_FMT_NONE || p->format == w.pixels) &&
      (w.rate.num == 0 || rate == 0 || fabs(rate / av_q2d(w.rate) - 1) < 0.01))
    return true;
  char times[40] = "";
  if (rate > 0) snprintf(times, sizeof times, ", %g times a second", rate);
  snprintf(v->error, sizeof v->error,
           "the camera gives %dx%d as `%s`%s, and not what was asked for%s", p->width, p->height,
           raw ? av_get_pix_fmt_name(p->format) : avcodec_get_name(p->codec_id), times,
           v->v4l2 && raw && w.pixels == AV_PIX_FMT_NONE
               ? "; with the option `input_format`, set to `mjpeg`, it may have more"
               : "");
  return false;
}

/* Whether it is a codec without a container, such as raw H.264, or anything else without times. */
static bool is_raw(const AVInputFormat *format) {
#if LIBAVFORMAT_VERSION_MAJOR < 60
  if (format->raw_codec_id != 0 && format->raw_codec_id != AV_CODEC_ID_RAWVIDEO) return true;
#endif
  return format->flags & AVFMT_NOTIMESTAMPS;
}

/* How many frames a second has. `asked` is the option `framerate`. */
static AVRational rate_of(video *v, AVRational asked) {
  AVStream *s = v->stream;
  if (v->mac) return v->rate;
  /* With 0/0, FFmpeg would take the fields of H.264 for the frames. */
  if (s->avg_frame_rate.num <= 0 || s->avg_frame_rate.den <= 0) s->avg_frame_rate = UNKNOWN;
  /* The driver says it, or nobody. */
  if (v->v4l2) return s->avg_frame_rate;
  /* For raw H.264 that says it of itself, FFmpeg 6 and 9 take 25 all the same. What x264 writes for
   * uneven times is not a rate, but the ticks of a clock. */
  bool h264 = is_raw(v->file->iformat) && v->coder->codec_id == AV_CODEC_ID_H264;
  AVRational own = v->coder->framerate;
#if LIBAVFORMAT_VERSION_MAJOR < 60
  if (h264) own = s->r_frame_rate;
#endif
  bool told = own.num > 0 && own.den > 0 && av_q2d(own) < 1000 && av_q2d(own) != 600;
  if (told && (v->untimed || h264)) return own;
  if (v->untimed) return UNKNOWN;
  AVRational rate = av_guess_frame_rate(v->file, s, NULL), ticks = av_inv_q(s->time_base);
  if (rate.num <= 0 || rate.den <= 0) return UNKNOWN;
  /* When FFmpeg finds no rate, it gives the ticks of the clock. But a slow clock, such as one of
   * 1/30 s, was made from the rate. */
  if (av_cmp_q(rate, ticks) != 0 || av_q2d(ticks) < 100) return rate;
  if (asked.num > 0) return asked;
  if (av_q2d(ticks) <= 240) return s->avg_frame_rate.num > 0 ? s->avg_frame_rate : rate;
  return s->nb_frames == 1 ? UNKNOWN : s->avg_frame_rate;
}

/* Whether it is a stream without times, such as MJPEG over HTTP, or raw H.264 and pictures over TCP.
 * What has a length is a file. */
static bool is_untimed(const video *v) {
  const AVInputFormat *format = v->file->iformat;
  if (!is_stream(v->url)) return false;
  if (strcmp(format->name, "mpjpeg") == 0) return true;
  const char *end = strrchr(format->name, '_');
  bool pictures = end != NULL && strcmp(end, "_pipe") == 0;
  return (pictures || is_raw(format)) && avio_size(v->file->pb) < 0;
}

/* The video that the `ffmpeg` command takes as well: the usual one, or else the largest. A stream
 * can have the same pictures in several sizes. */
static int pick_stream(const AVFormatContext *file) {
  int best = -1;
  double most = 0;
  for (unsigned i = 0; i < file->nb_streams; i++) {
    const AVStream *s = file->streams[i];
    if (s->codecpar->codec_type != AVMEDIA_TYPE_VIDEO) continue;
    double score = 2 + (double)s->codecpar->width * s->codecpar->height;
    if (s->event_flags & AVSTREAM_EVENT_FLAG_NEW_PACKETS) score += 100000000;
    if (s->disposition & AV_DISPOSITION_DEFAULT) score += 5000000;
    /* The cover of a song. */
    if (s->disposition & AV_DISPOSITION_ATTACHED_PIC) score = 1;
    if (score > most) {
      most = score;
      best = (int)i;
    }
  }
  return best;
}

static picture *read_picture(video *v);

static int open_input(video *v) {
  const char *name = v->format;
  if (strcmp(name, "camera") == 0) {
#if defined(__APPLE__)
    v->mac = true;
    name = "avfoundation";
#else
    name = "v4l2";
#endif
  }
  const AVInputFormat *format = NULL;
  if (name[0] != '\0') {
    format = av_find_input_format(name);
    if (format == NULL) {
      snprintf(v->error, sizeof v->error, "this FFmpeg has no input `%s`", name);
      return AVERROR_DEMUXER_NOT_FOUND;
    }
  }
  /* FFmpeg takes such a path for a camera, too. */
  if (format == NULL && av_strstart(v->url, "/dev/video", NULL))
    format = av_find_input_format("v4l2");
  v->live = format != NULL || is_stream(v->url);
  v->v4l2 = format != NULL && av_match_name("v4l2", format->name);
  v->shared = format != NULL && strcmp(format->name, "avfoundation") == 0;
  wish asked = wish_of(v->options);
#if defined(__APPLE__)
  int e = v->mac ? open_mac_camera(v, format) : open_file(v, format);
#else
  int e = open_file(v, format);
#endif
  if (e < 0 && v->error[0] == '\0') {
    explain(v->error, sizeof v->error, "cannot open", e);
    if (v->mac && strstr(said, "AV capture input") != NULL)
      av_strlcat(v->error, "; may the app that started this program use the camera?",
                 sizeof v->error);
  }
  if (e < 0) return e;
  /* A file that says where a stream comes in. */
  if (strcmp(v->file->iformat->name, "sdp") == 0) v->live = true;
  if ((v->mac || v->v4l2) && !as_asked(v, asked)) return AVERROR(EINVAL);
  if (is_untimed(v)) {
    AVFormatContext *f = v->file;
    v->untimed = asked.rate.num == 0;
    /* FFmpeg would wait for 20 frames to find a rate, for 50 to find a time, and where there is no
     * header, for 5 s to find another stream. */
    if (f->fps_probe_size < 0) f->fps_probe_size = 0;
    if (f->max_ts_probe == 50) f->max_ts_probe = 1;
    if ((f->ctx_flags & AVFMTCTX_NOHEADER) && f->max_analyze_duration == 0)
      f->max_analyze_duration = 1;
  }
  /* Of a camera with raw or JPEG pictures, everything is known. FFmpeg would wait for the first
   * ones, which may never come, and on macOS without a pause. */
  enum AVCodecID id = v->file->nb_streams > 0 ? v->file->streams[0]->codecpar->codec_id : 0;
  bool known = (v->mac || v->v4l2) && (id == AV_CODEC_ID_RAWVIDEO || id == AV_CODEC_ID_MJPEG);
  if (!known) e = avformat_find_stream_info(v->file, NULL);
  if (e < 0) return explain(v->error, sizeof v->error, "cannot read the streams", e), e;
  int i = pick_stream(v->file);
  if (i < 0) {
    explain(v->error, sizeof v->error, "there is no video in it", 0);
    return AVERROR_STREAM_NOT_FOUND;
  }
  v->stream = v->file->streams[i];
  for (unsigned s = 0; s < v->file->nb_streams; s++)
    if ((int)s != i) v->file->streams[s]->discard = AVDISCARD_ALL;
  const AVCodec *codec = avcodec_find_decoder(v->stream->codecpar->codec_id);
  if (codec == NULL) {
    snprintf(v->error, sizeof v->error, "this FFmpeg has no decoder for `%s`",
             avcodec_get_name(v->stream->codecpar->codec_id));
    return AVERROR_DECODER_NOT_FOUND;
  }
  const AVCodecDescriptor *about = avcodec_descriptor_get(codec->id);
  v->alone = v->v4l2 && about != NULL && (about->props & AV_CODEC_PROP_INTRA_ONLY);
  v->coder = avcodec_alloc_context3(codec);
  if (v->coder == NULL) return AVERROR(ENOMEM);
  e = avcodec_parameters_to_context(v->coder, v->stream->codecpar);
  if (e < 0) return explain(v->error, sizeof v->error, "cannot decode it", e), e;
  v->coder->pkt_timebase = v->stream->time_base;
  /* As many threads as there are cores. Those that decode several frames at a time hold back a
   * frame each, which a file does not mind and a live picture does. */
  v->coder->thread_count = 0;
  if (v->live) v->coder->thread_type = FF_THREAD_SLICE;
  if (v->live && codec->id == AV_CODEC_ID_AV1) v->coder->flags |= AV_CODEC_FLAG_LOW_DELAY;
  e = avcodec_open2(v->coder, codec, &v->options);
  if (e < 0) return explain(v->error, sizeof v->error, "cannot decode it", e), e;
  const AVDictionaryEntry *left = av_dict_get(v->options, "", NULL, AV_DICT_IGNORE_SUFFIX);
  if (left != NULL) return unknown_option(v, left->key);

  AVRational rate = rate_of(v, asked.rate);
  v->step = rate.num > 0 ? FFMAX(1, av_rescale_q(1, av_inv_q(rate), MICROSECONDS)) : 40000;
  bool standing = turn_of(v, v->frame).right_x != 0;
  v->info_width = v->width > 0 ? v->width : standing ? v->coder->width : v->coder->height;
  v->info_height = v->height > 0 ? v->height : standing ? v->coder->height : v->coder->width;
  v->info_rate = av_q2d(rate);
  v->info_codec = avcodec_get_name(codec->id);
  if (v->info_width > 0) return 0;
  /* Who joins a stream in the middle learns its size only from the next key frame. */
  v->first = read_picture(v);
  if (v->first == NULL || v->first->error != NULL) {
    snprintf(v->error, sizeof v->error, "%s",
             v->first != NULL ? v->first->error : "there is no picture in it");
    return AVERROR_INVALIDDATA;
  }
  v->info_width = v->first->width;
  v->info_height = v->first->height;
  return 0;
}

/* Whether the clock of the video has started again, as when a camera that sends MPEG-TS was
 * switched off and on. FFmpeg takes it for one that has run over its end, and adds the 26 hours
 * that this takes. A clock that really ran over goes on at once. */
static bool started_again(const video *v, int64_t clock) {
  int bits = v->stream->pts_wrap_bits;
  return v->clock != AV_NOPTS_VALUE && bits < 63 && clock >> bits != v->clock >> bits &&
         av_compare_ts(clock - v->clock, v->stream->time_base, 10, (AVRational){1, 1}) > 0;
}

/* The time of the decoded frame, counted from the first one. It always increases: a frame without
 * a time comes one step after the last, and a clock that jumps back goes on from there. */
static int64_t time_of(video *v) {
  int64_t at = v->frame->best_effort_timestamp;
  bool again = at != AV_NOPTS_VALUE && started_again(v, at);
  if (at != AV_NOPTS_VALUE) {
    v->clock = at;
    at = av_rescale_q(at, v->stream->time_base, MICROSECONDS);
  }
  if (v->untimed) at = v->arrived;
  if (!v->any) {
    v->start = at;
    return 0;
  }
  if (at == AV_NOPTS_VALUE) return v->last + v->step;
  /* FFmpeg loses the time of the first frame of some streams and cameras. */
  if (v->start == AV_NOPTS_VALUE || again) v->start = at - (v->last + v->step);
  int64_t time = at - v->start;
  if (time > v->last) return time;
  /* Of a stream or a camera with H.264, FFmpeg 4 has a wrong time for the first frame. */
  if (v->last - time < 1000000 && !(v->live && v->last == 0)) return v->last + 1;
  v->start = at - (v->last + v->step);
  return v->last + v->step;
}

static picture *failed_picture(const char *what, int code) {
  char text[1000];
  explain(text, sizeof text, what, code);
  picture *p = zalloc(sizeof *p);
  p->error = copy_text(text);
  return p;
}

/* The decoded frame as an image of the wanted size and pixels. */
static picture *to_picture(video *v) {
  static const char *const failed = "cannot convert a frame";
  AVFrame *f = v->frame, *to = v->converted;
  turn t = turn_of(v, f);
  bool standing = t.right_x != 0;
  int width = v->width > 0 ? v->width : standing ? f->width : f->height;
  int height = v->height > 0 ? v->height : standing ? f->height : f->width;
  int before_width = standing ? width : height, before_height = standing ? height : width;
  const AVFrame *from = f;
  if (f->format != v->pixels || f->width != before_width || f->height != before_height ||
      (f->format == AV_PIX_FMT_GRAY8 && !full_range(f))) {
    if (to->width != before_width || to->height != before_height) {
      av_frame_unref(to);
      to->format = v->pixels;
      to->width = before_width;
      to->height = before_height;
      int e = av_frame_get_buffer(to, 0);
      if (e < 0) return failed_picture(failed, e);
    }
    int e = convert(v, f, to);
    if (e < 0) return failed_picture(failed, e);
    from = to;
  }
  int size = av_image_get_buffer_size(v->pixels, width, height, 1);
  if (size < 0) return failed_picture(failed, size);
  picture *p = zalloc(sizeof *p);
  p->data = malloc((size_t)size);
  if (p->data == NULL) {
    free(p);
    return failed_picture(failed, AVERROR(ENOMEM));
  }
  p->len = (size_t)size;
  p->width = width;
  p->height = height;
  copy_turned(from, v->pixels == AV_PIX_FMT_GRAY8 ? 1 : 3, t, p->data);
  p->time = v->last = time_of(v);
  v->any = true;
  return p;
}

/* Reads the next packet. When the caller wants only the newest picture, and each one stands alone,
 * the others that the driver of a camera holds are not even decoded: that can take longer than they
 * take to come, and then the newest one would always be 32 pictures old. */
static int read_packet(video *v) {
  int e = av_read_frame(v->file, v->packet);
  while (e >= 0 && v->latest && v->alone && av_read_frame(v->file, v->newer) >= 0) {
    if (v->newer->size > 0) {
      av_packet_unref(v->packet);
      av_packet_move_ref(v->packet, v->newer);
    } else {
      av_packet_unref(v->newer);
    }
  }
  return e;
}

/* Whether to go on after an error of the decoder. Damaged frames are left out, as players do. The
 * error can be any: for a damaged JPEG picture that the decoder lacks a feature, for AV1 that there
 * is no memory. But when nothing else comes, it is the reason that the caller should know. */
static bool goes_on(video *v, int e) {
  v->broken = true;
  if (e == AVERROR_INVALIDDATA && !v->alone) return true;
  return ++v->damaged < DAMAGED_LIMIT || (v->any && !v->live);
}

/* The next frame, a reason why there is none, or NULL at the end. */
static picture *read_picture(video *v) {
  for (;;) {
    if (atomic_load(&v->stop)) return failed_picture("the video is closed", 0);
    int e = avcodec_receive_frame(v->coder, v->frame);
    if (e == 0) {
      picture *p = to_picture(v);
      av_frame_unref(v->frame);
      v->damaged = 0;
      return p;
    }
    if (e == AVERROR_EOF) {
      if (v->cut != NULL) {
        picture *p = zalloc(sizeof *p);
        p->error = copy_text(v->cut);
        return p;
      }
      if (v->broken && !v->any) return failed_picture("no frame of it can be decoded", 0);
      return NULL;
    }
    if (e != AVERROR(EAGAIN)) {
      if (goes_on(v, e)) continue;
      return failed_picture("cannot decode a frame", e);
    }
    e = read_packet(v);
    if (e == AVERROR(EAGAIN)) {
      /* On macOS, nobody says that a camera was unplugged, or that the lid was closed. */
      count_wait(v);
      if (v->mac && v->waited > NEXT_LIMIT_US)
        return failed_picture("the camera gives no more pictures", 0);
      av_usleep(2000);
      continue;
    }
    if (e >= 0) {
      begin_wait(v);
      v->arrived = v->counted_at;
      if (v->packet->size == 0) {
        /* Some files have empty frames, and the driver of a camera gives them for damaged ones. To
         * the decoder, one would be the end. */
        av_packet_unref(v->packet);
        v->broken = true;
        if (v->v4l2 && ++v->damaged >= DAMAGED_LIMIT)
          return failed_picture("the camera gives only damaged pictures", 0);
        continue;
      }
      if (v->packet->stream_index == v->stream->index) {
        /* FFmpeg would go on with the old size, and the pictures would be torn. */
        if (v->first_size == 0) v->first_size = v->packet->size;
        if (v->shared && v->packet->size != v->first_size) {
          av_packet_unref(v->packet);
          return failed_picture("the size of the camera has changed: another program opened it", 0);
        }
        e = avcodec_send_packet(v->coder, v->packet);
      }
      av_packet_unref(v->packet);
      if (e < 0 && !goes_on(v, e)) return failed_picture("cannot decode a frame", e);
      continue;
    }
    /* The end, or the video was cut off: then the frames that are still in the decoder come first,
     * and after them the reason. */
    if (e == AVERROR_EOF && v->file->pb != NULL && v->file->pb->error < 0) e = v->file->pb->error;
    /* Before FFmpeg 5, an MP4 file that was cut off ends with this. */
    if (e == AVERROR_INVALIDDATA && v->file->pb != NULL && avio_feof(v->file->pb)) e = AVERROR_EOF;
    if (e != AVERROR_EOF) {
      char text[1000];
      explain(text, sizeof text, "cannot read on", e);
      v->cut = copy_text(text);
    }
    /* Decoders with several threads can tell only now that a frame before was damaged. */
    e = avcodec_send_packet(v->coder, NULL);
    if (e < 0 && e != AVERROR_EOF && !goes_on(v, e))
      return failed_picture("cannot decode a frame", e);
  }
}

/* What the fiber of `task` gets when there is a picture, or none will come any more: the picture,
 * the failure, or NULL for the end. With the lock held. */
static picture *give(video *v, em_task *task) {
  picture *p = v->ready;
  if (p != NULL) {
    v->ready = p->next;
    if (v->ready == NULL) v->ready_end = &v->ready;
    v->ready_count--;
  } else if (v->failure != NULL) {
    p = zalloc(sizeof *p);
    p->error = copy_text(v->failure);
  }
  if (p != NULL) {
    p->task = task;
    p->next = v->given;
    v->given = p;
  }
  return p;
}

/* Gives the pictures that are ready to the fibers that wait. On the thread of the video, with the
 * lock held. */
static void hand_out(video *v) {
  while (v->jobs != NULL && (v->ready != NULL || v->ended)) {
    job *j = take_job(v, NULL);
    em_complete_handle(j->task, give(v, j->task));
    free(j);
  }
}

static void read_all(video *v) {
  for (;;) {
    pthread_mutex_lock(&v->lock);
    while (!atomic_load(&v->stop) && (v->ended || (!v->latest && v->ready_count >= AHEAD)))
      pthread_cond_wait(&v->wake, &v->lock);
    bool stop = atomic_load(&v->stop);
    pthread_mutex_unlock(&v->lock);
    if (stop) return;
    said[0] = '\0';
    picture *p = v->first != NULL ? v->first : read_picture(v);
    v->first = NULL;
    pthread_mutex_lock(&v->lock);
    if (p == NULL) {
      v->ended = true;
    } else if (p->error != NULL) {
      v->ended = true;
      v->failure = p->error;
      p->error = NULL;
      free_picture(p);
    } else {
      if (v->latest) {
        free_pictures(v->ready);
        v->ready = NULL;
        v->ready_end = &v->ready;
        v->ready_count = 0;
      }
      *v->ready_end = p;
      v->ready_end = &p->next;
      v->ready_count++;
    }
    hand_out(v);
    pthread_mutex_unlock(&v->lock);
  }
}

/* ---- Writing ---- */

static bool one_of(const char *name, const char *const *names) {
  for (; *names != NULL; names++)
    if (strcmp(name, *names) == 0) return true;
  return false;
}

/* The container of a stream, whose name does not end with it as that of a file does. */
static const char *format_of(const char *url) {
  static const struct {
    const char *scheme, *format;
  } known[] = {{"rtsp://", "rtsp"},  {"rtsps://", "rtsp"}, {"rtmp://", "flv"},
               {"rtmps://", "flv"},  {"srt://", "mpegts"}, {"udp://", "mpegts"},
               {"tcp://", "mpegts"}, {"rtp://", "rtp_mpegts"}};
  for (size_t i = 0; i < sizeof known / sizeof *known; i++)
    if (strncmp(url, known[i].scheme, strlen(known[i].scheme)) == 0) return known[i].format;
  return NULL;
}

/* The codecs that come from MPEG-1 and H.263. */
static bool is_old(enum AVCodecID id) {
  static const enum AVCodecID old[] = {
      AV_CODEC_ID_MPEG1VIDEO, AV_CODEC_ID_MPEG4,     AV_CODEC_ID_H263,
      AV_CODEC_ID_H263P,      AV_CODEC_ID_FLV1,      AV_CODEC_ID_MSMPEG4V2,
      AV_CODEC_ID_MSMPEG4V3,  AV_CODEC_ID_WMV1,      AV_CODEC_ID_WMV2,
  };
  for (size_t i = 0; i < sizeof old / sizeof *old; i++)
    if (id == old[i]) return true;
  return false;
}

/* The encoder that the caller named, or that of the container. H.264 takes the place of the old
 * codecs that some containers still name as their own. */
static const AVCodec *pick_codec(video *v) {
  if (v->codec[0] != '\0') return avcodec_find_encoder_by_name(v->codec);
  static const char *const with_h264[] = {"mpegts", "rtsp", "rtp", "rtp_mpegts", NULL};
  const AVOutputFormat *format = v->file->oformat;
  enum AVCodecID id = av_guess_codec(format, NULL, v->url, NULL, AVMEDIA_TYPE_VIDEO);
  if ((is_old(id) || id == AV_CODEC_ID_MPEG2VIDEO) &&
      (one_of(format->name, with_h264) ||
       avformat_query_codec(format, AV_CODEC_ID_H264, FF_COMPLIANCE_NORMAL) == 1)) {
    const AVCodec *h264 = avcodec_find_encoder(AV_CODEC_ID_H264);
    if (h264 != NULL) return h264;
  }
  const AVCodec *codec = avcodec_find_encoder(id);
  if (codec == NULL)
    snprintf(v->error, sizeof v->error, "this FFmpeg has no encoder for `%s`", avcodec_get_name(id));
  return codec;
}

static enum AVPixelFormat pick_pixels(const AVCodec *codec) {
  const enum AVPixelFormat *list = NULL;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
  avcodec_get_supported_config(NULL, codec, AV_CODEC_CONFIG_PIX_FORMAT, 0, (const void **)&list, NULL);
#else
  list = codec->pix_fmts;
#endif
  /* Of 4:2:0, Apple's encoder for ProRes makes other colours. */
  if (strcmp(codec->name, "prores_videotoolbox") == 0) return AV_PIX_FMT_NV16;
  /* 4:2:0 plays everywhere, so it is taken where the codec has it. A codec that loses nothing gets
   * the pixels that lose nothing either, but the one that only hands frames on is for Y4M. */
  const AVCodecDescriptor *about = avcodec_descriptor_get(codec->id);
  bool lossy = about == NULL || (about->props & AV_CODEC_PROP_LOSSY) ||
               codec->id == AV_CODEC_ID_WRAPPED_AVFRAME;
  if (list == NULL) return lossy ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_RGB24;
  if (lossy)
    for (const enum AVPixelFormat *p = list; *p != AV_PIX_FMT_NONE; p++)
      if (*p == AV_PIX_FMT_YUV420P || *p == AV_PIX_FMT_YUVJ420P) return *p;
  return avcodec_find_best_pix_fmt_of_list(list, AV_PIX_FMT_RGB24, 0, NULL);
}

/* Whether the frames can only stand at multiples of 1 / rate. FFmpeg's own mark of this
 * (AVFMT_VARIABLE_FPS) is missing for mp4 and others that keep every time. */
static bool is_steady(const AVOutputFormat *format, const AVCodec *codec) {
  static const char *const names[] = {"avi", "dv", "gxf", "mxf", "mxf_d10", "mxf_opatom",
                                      "ogg", "ogv", "yuv4mpegpipe", NULL};
  return (format->flags & AVFMT_NOTIMESTAMPS) || one_of(format->name, names) ||
         codec->id == AV_CODEC_ID_MPEG1VIDEO || codec->id == AV_CODEC_ID_MPEG2VIDEO ||
         codec->id == AV_CODEC_ID_MPEG4 || codec->id == AV_CODEC_ID_THEORA;
}

/* The clock of the encoder. FFmpeg refuses two frames that have the same time in a GIF, which
 * counts the hundredths of a second, or in an ASF, which counts the thousandths. */
static AVRational clock_of(const video *v) {
  if (v->steady) return av_inv_q(v->rate);
  const char *format = v->file->oformat->name;
  int ticks = strcmp(format, "gif") == 0 ? 100 : strncmp(format, "asf", 3) == 0 ? 1000 : 90000;
  return (AVRational){1, ticks};
}

/* Some encoders take 200 kbit/s when nobody says how much, and the pictures get worse and worse. */
static void keep_quality(video *v) {
  AVCodecContext *c = v->coder;
  if (c->codec->capabilities & AV_CODEC_CAP_HARDWARE) return;
  if (is_old(c->codec_id) || c->codec_id == AV_CODEC_ID_MPEG2VIDEO ||
      c->codec_id == AV_CODEC_ID_MJPEG || c->codec_id == AV_CODEC_ID_THEORA) {
    c->flags |= AV_CODEC_FLAG_QSCALE;
    /* 1 is the best for them, but 10 for Theora. */
    c->global_quality = (c->codec_id == AV_CODEC_ID_THEORA ? 8 : 3) * FF_QP2LAMBDA;
  } else if (strcmp(c->codec->name, "libvpx") == 0) {
    c->bit_rate = 100000000;
    av_dict_set(&v->options, "crf", "10", AV_DICT_DONT_OVERWRITE);
  }
}

/* Gives the options to the container before the file is opened, which empties it: a mistake in them
 * must not cost the video that was there. What is left can only be for the protocol. */
static int take_options(video *v) {
  int e = av_opt_set_dict2(v->file, &v->options, AV_OPT_SEARCH_CHILDREN);
  if (e < 0) return explain(v->error, sizeof v->error, "cannot take the options", e), e;
  if (is_stream(v->url)) return 0;
  const AVClass *file = avio_protocol_get_class("file");
  const AVDictionaryEntry *left = NULL;
  while ((left = av_dict_get(v->options, "", left, AV_DICT_IGNORE_SUFFIX)) != NULL)
    if ((v->file->oformat->flags & AVFMT_NOFILE) || file == NULL ||
        av_opt_find(&file, left->key, NULL, 0, AV_OPT_SEARCH_FAKE_OBJ) == NULL)
      return unknown_option(v, left->key);
  return 0;
}

/* FFmpeg takes what is before a colon for a protocol, so a file like `12:30.mp4` needs a mark. Of
 * the containers without a file of their own, some are devices, and only pictures get the mark. */
static int mark_file(video *v) {
  const char *url = v->url;
  const AVOutputFormat *format = v->file->oformat;
  if (is_stream(url) || strchr(url, ':') == NULL || strncmp(url, "file:", 5) == 0 ||
      strncmp(url, "pipe:", 5) == 0 ||
      ((format->flags & AVFMT_NOFILE) && strcmp(format->name, "image2") != 0))
    return 0;
  char *marked = av_asprintf("file:%s", url);
  if (marked == NULL) return AVERROR(ENOMEM);
  av_free(v->file->url);
  v->file->url = marked;
  return 0;
}

/* Whether the container has a mark for the codec. FFmpeg also writes videos without one, and then
 * nobody can read them. */
static bool has_mark(const video *v) {
  static const char *const mpeg[] = {"mpegts", "rtp_mpegts", "mpeg", "vob",
                                     "dvd", "svcd", "vcd", NULL};
  static const enum AVCodecID known[] = {
      AV_CODEC_ID_MPEG1VIDEO, AV_CODEC_ID_MPEG2VIDEO, AV_CODEC_ID_MPEG4,
      AV_CODEC_ID_H264,       AV_CODEC_ID_HEVC,       AV_CODEC_ID_VVC,
      AV_CODEC_ID_DIRAC,      AV_CODEC_ID_CAVS,       AV_CODEC_ID_AVS2,
  };
  const char *format = v->file->oformat->name;
  enum AVCodecID id = v->coder->codec_id;
  if (strcmp(format, "hls") == 0) {
    /* The files of the list are MPEG-TS, if the caller does not want others. There, FFmpeg leaves
     * out the head of MPEG-4. */
    const AVDictionaryEntry *kind = av_dict_get(v->options, "hls_segment_type", NULL, 0);
    if (kind != NULL && strcmp(kind->value, "mpegts") != 0) return true;
    if (id == AV_CODEC_ID_MPEG4) return false;
    format = "mpegts";
  }
  if (one_of(format, mpeg)) {
    for (size_t i = 0; i < sizeof known / sizeof *known; i++)
      if (id == known[i]) return true;
    return false;
  }
  /* In an AVI, readers also know what an encoder says of itself, as those of ProRes and of raw
   * video do. */
  bool asf = strncmp(format, "asf", 3) == 0;
  return (!v->avi && !asf) || (v->avi && v->coder->codec_tag != 0) ||
         av_codec_get_tag(v->file->oformat->codec_tag, id) != 0;
}

/* Writes the start into memory. Only there does FFmpeg see whether the container takes the codec,
 * the size and the rate, and to open the file empties it. */
static int try_start(const video *v) {
  if (is_stream(v->url) || (v->file->oformat->flags & AVFMT_NOFILE)) return 0;
  AVFormatContext *file = NULL;
  int e = avformat_alloc_output_context2(&file, v->file->oformat, NULL, v->file->url);
  if (e < 0) return e;
  AVStream *s = avformat_new_stream(file, NULL);
  e = s == NULL ? AVERROR(ENOMEM) : avcodec_parameters_copy(s->codecpar, v->stream->codecpar);
  if (e >= 0) e = av_opt_copy(file, v->file);
  if (e >= 0 && file->oformat->priv_class != NULL)
    e = av_opt_copy(file->priv_data, v->file->priv_data);
  if (e >= 0) e = avio_open_dyn_buf(&file->pb);
  if (e >= 0) {
    uint8_t *bytes = NULL;
    s->time_base = v->stream->time_base;
    s->avg_frame_rate = v->stream->avg_frame_rate;
    e = avformat_write_header(file, NULL);
    avio_close_dyn_buf(file->pb, &bytes);
    av_free(bytes);
    file->pb = NULL;
  }
  avformat_free_context(file);
  return e;
}

/* A container such as HLS opens its files itself, and is silent when it cannot, or when the disk is
 * full. So these two stand between it and FFmpeg. */
static void note_inner(video *v, int e) {
  int64_t ignored = 0;
  av_opt_get_int(v->file, "ignore_io_errors", AV_OPT_SEARCH_CHILDREN, &ignored);
  if (e < 0 && !ignored) atomic_store(&v->inner, e);
}

static int open_inner(AVFormatContext *file, AVIOContext **to, const char *url, int flags,
                      AVDictionary **options) {
  video *v = file->opaque;
  int e = v->open_inner(file, to, url, flags, options);
  if (flags & AVIO_FLAG_WRITE) note_inner(v, e);
  return e;
}

#if LIBAVFORMAT_VERSION_MAJOR < 59
static void close_inner(AVFormatContext *file, AVIOContext *to) {
  video *v = file->opaque;
  if (to != NULL) {
    avio_flush(to);
    note_inner(v, to->error);
  }
  v->close_inner(file, to);
}
#else
static int close_inner(AVFormatContext *file, AVIOContext *to) {
  video *v = file->opaque;
  int e = v->close_inner(file, to);
  note_inner(v, e);
  return e;
}
#endif

static int open_output(video *v) {
  if (v->width <= 0 || v->height <= 0) {
    snprintf(v->error, sizeof v->error, "the size of the video is %dx%d", v->width, v->height);
    return AVERROR(EINVAL);
  }
  if (v->rate.num < 0 || v->rate.den <= 0) {
    snprintf(v->error, sizeof v->error, "the rate of the video is not a positive number");
    return AVERROR(EINVAL);
  }
  int e = avformat_alloc_output_context2(
      &v->file, NULL, v->format[0] != '\0' ? v->format : format_of(v->url), v->url);
  if (e < 0) return explain(v->error, sizeof v->error, "cannot tell the container", e), e;
  v->file->interrupt_callback = (AVIOInterruptCB){interrupted, v};
  v->file->opaque = v;
  v->open_inner = v->file->io_open;
  v->file->io_open = open_inner;
#if LIBAVFORMAT_VERSION_MAJOR < 59
  v->close_inner = v->file->io_close;
  v->file->io_close = close_inner;
#else
  v->close_inner = v->file->io_close2;
  v->file->io_close2 = close_inner;
#endif
  static const char *const mp4[] = {"mp4", "mov", "ipod", "ismv", "f4v",
                                    "3gp", "3g2", "psp", NULL};
  v->mp4 = one_of(v->file->oformat->name, mp4);
  /* An AVI takes no more frames than its rate, and shows fewer at their right times. */
  v->avi = strcmp(v->file->oformat->name, "avi") == 0;
  if (v->rate.num == 0) v->rate = (AVRational){v->avi ? 120 : 30, 1};
  /* Such a rate is a mistake: the ticks of some clock. In an AVI, FFmpeg would write 600 for it. */
  double most = v->avi ? 1000 : 10000;
  if (av_q2d(v->rate) > most) {
    snprintf(v->error, sizeof v->error,
             "the rate of the video is %g, more than %g frames in a second", av_q2d(v->rate), most);
    return AVERROR(EINVAL);
  }
  const AVCodec *codec = pick_codec(v);
  if (codec == NULL || codec->type != AVMEDIA_TYPE_VIDEO) {
    if (v->error[0] == '\0')
      snprintf(v->error, sizeof v->error, "this FFmpeg has no video encoder `%s`", v->codec);
    return AVERROR_ENCODER_NOT_FOUND;
  }
  v->coder = avcodec_alloc_context3(codec);
  v->stream = avformat_new_stream(v->file, NULL);
  if (v->coder == NULL || v->stream == NULL) return AVERROR(ENOMEM);
  AVCodecContext *c = v->coder;
  c->width = v->width;
  c->height = v->height;
  c->pix_fmt = pick_pixels(codec);
  /* In an AVI, everybody takes raw pixels for BGR. */
  if (v->avi && codec->id == AV_CODEC_ID_RAWVIDEO) c->pix_fmt = AV_PIX_FMT_BGR24;
  c->framerate = v->rate;
  v->steady = is_steady(v->file->oformat, codec);
  c->time_base = clock_of(v);
  if (v->bit_rate > 0) c->bit_rate = v->bit_rate;
  else if (av_dict_get(v->options, "b", NULL, 0) == NULL) keep_quality(v);
  bool jpeg = codec->id == AV_CODEC_ID_MJPEG;
  if (!(av_pix_fmt_desc_get(c->pix_fmt)->flags & AV_PIX_FMT_FLAG_RGB)) {
    /* What players take when a video does not say: BT.709 for HD, and BT.601 below. JPEG is always
     * BT.601 with the full range. The codecs that cannot say it are BT.601 in all sizes, because
     * FFmpeg takes that for them. */
    bool silent = is_old(codec->id) || codec->id == AV_CODEC_ID_VP8 ||
                  codec->id == AV_CODEC_ID_THEORA || codec->id == AV_CODEC_ID_WRAPPED_AVFRAME;
    bool hd = v->height >= 720 && !jpeg && !silent;
    c->colorspace = hd ? AVCOL_SPC_BT709 : jpeg ? AVCOL_SPC_BT470BG : AVCOL_SPC_SMPTE170M;
    c->color_primaries = hd ? AVCOL_PRI_BT709 : AVCOL_PRI_SMPTE170M;
    c->color_trc = hd ? AVCOL_TRC_BT709 : AVCOL_TRC_SMPTE170M;
    c->color_range = jpeg ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
  }
  c->thread_count = 0;
  if (v->file->oformat->flags & AVFMT_GLOBALHEADER) c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  if (is_stream(v->url)) {
    /* For who watches: no frame waits for later ones, and who comes late waits for about 2 s. With
     * their usual preset, 4 cores (i5-1135G7) encode 25 frames of 1080p in a second, and 60 with
     * this one. */
    c->max_b_frames = 0;
    c->gop_size = av_clip((int)lrint(2 * av_q2d(v->rate)), 1, 250);
    v->paced = av_dict_get(v->options, "g", NULL, 0) == NULL;
    /* Else nobody can start from a key frame that libx265, NVENC, QSV or AMF was asked for. */
    av_opt_set(c->priv_data, "forced-idr", "1", 0);
    av_opt_set(c->priv_data, "forced_idr", "1", 0);
    if (strcmp(codec->name, "libx264") == 0 || strcmp(codec->name, "libx265") == 0) {
      av_dict_set(&v->options, "tune", "zerolatency", AV_DICT_DONT_OVERWRITE);
      av_dict_set(&v->options, "preset", "veryfast", AV_DICT_DONT_OVERWRITE);
    }
    if (strstr(codec->name, "videotoolbox") != NULL)
      av_dict_set(&v->options, "realtime", "1", AV_DICT_DONT_OVERWRITE);
  } else {
    /* A signal such as Ctrl-C ends the program without `finish`. For the containers that can be
     * read without their end, what is encoded is in the file by then: FFmpeg would keep back 256 KB
     * of it, and Matroska 5 s. */
    static const char *const matroska[] = {"matroska", "webm", NULL};
    static const char *const no_order[] = {"avi", "asf", "asf_stream", "mxf", "mxf_opatom",
                                           "flv", NULL};
    v->file->flush_packets = 1;
    /* These keep one time for a frame, or a second one that is near it. If the frames are decoded
     * in another order than they are shown in, FFmpeg does not find the times of the last two, and
     * in an FLV not those after a pause of 15 minutes. */
    if (one_of(v->file->oformat->name, no_order)) c->max_b_frames = 0;
    if (one_of(v->file->oformat->name, matroska))
      av_dict_set(&v->options, "cluster_time_limit", "1000", AV_DICT_DONT_OVERWRITE);
  }
  /* It would print what it does. */
  if (strcmp(codec->name, "libx265") == 0)
    av_dict_set(&v->options, "x265-params", "log-level=error", AV_DICT_DONT_OVERWRITE);
  /* RTP knows only the usual tables of JPEG. Without them, FFmpeg leaves out every picture. */
  static const char *const rtp[] = {"rtsp", "rtp", NULL};
  if (jpeg && one_of(v->file->oformat->name, rtp)) {
    av_opt_set(c->priv_data, "huffman", "default", 0);
    av_opt_set(c->priv_data, "force_duplicated_matrix", "1", 0);
  }
  /* Both the encoder and the container have this option, and the encoder takes it away. */
  const AVDictionaryEntry *strict = av_dict_get(v->options, "strict", NULL, 0);
  if (strict != NULL) av_opt_set(v->file, "strict", strict->value, 0);
  e = avcodec_open2(c, codec, &v->options);
  if (e < 0) return explain(v->error, sizeof v->error, "cannot encode it", e), e;
  if (!has_mark(v)) {
    snprintf(v->error, sizeof v->error, "nobody could read it: the container `%s` cannot hold `%s`",
             v->file->oformat->name, avcodec_get_name(codec->id));
    return AVERROR(EINVAL);
  }
  e = avcodec_parameters_from_context(v->stream->codecpar, c);
  if (e < 0) return explain(v->error, sizeof v->error, "cannot encode it", e), e;
  v->stream->time_base = c->time_base;
  /* An HLS list would say of its last frames that they are shown for 1 / rate. */
  if (strcmp(v->file->oformat->name, "hls") != 0) v->stream->avg_frame_rate = v->rate;
  e = take_options(v);
  if (e >= 0) e = mark_file(v);
  if (e < 0) return e;
  e = try_start(v);
  if (e < 0) return explain(v->error, sizeof v->error, "cannot write the start", e), e;
  if (!(v->file->oformat->flags & AVFMT_NOFILE)) {
    e = avio_open2(&v->file->pb, v->file->url, AVIO_FLAG_WRITE, &v->file->interrupt_callback,
                   &v->options);
    if (e < 0) return explain(v->error, sizeof v->error, "cannot open", e), e;
  }
  e = avformat_write_header(v->file, &v->options);
  if (e >= 0) e = atomic_exchange(&v->inner, 0);
  if (e < 0) return explain(v->error, sizeof v->error, "cannot write the start", e), e;
  const AVDictionaryEntry *left = av_dict_get(v->options, "", NULL, AV_DICT_IGNORE_SUFFIX);
  if (left != NULL) return unknown_option(v, left->key);
  return 0;
}

/* Sends the packets that the encoder has ready. */
static int send_packets(video *v) {
  for (;;) {
    int e = avcodec_receive_packet(v->coder, v->packet);
    if (e == AVERROR(EAGAIN) || e == AVERROR_EOF) return 0;
    if (e < 0) return e;
    av_packet_rescale_ts(v->packet, v->coder->time_base, v->stream->time_base);
    v->packet->stream_index = v->stream->index;
    /* FFmpeg leaves no more than 60000 places of an AVI empty between two packets, of which some can
     * be empty themselves. */
    while (v->avi && v->packet->dts - v->place > 60000) {
      v->newer->stream_index = v->stream->index;
      v->newer->pts = v->newer->dts = v->place += 60000;
      e = av_interleaved_write_frame(v->file, v->newer);
      if (e < 0) return e;
    }
    v->place = v->packet->dts;
    e = av_interleaved_write_frame(v->file, v->packet);
    if (e < 0) return e;
  }
}

/* The tick for a time. Two times that fall on the same one get one after the other. */
static int tick_of(video *v, int64_t time, int64_t *tick) {
  if (time < 0) {
    snprintf(said, sizeof said, "its time is %lld, before the start", (long long)time);
    return AVERROR(EINVAL);
  }
  if (v->last_time != AV_NOPTS_VALUE && time <= v->last_time) {
    snprintf(said, sizeof said, "its time %lld is not after %lld, that of the one before",
             (long long)time, (long long)v->last_time);
    return AVERROR(EINVAL);
  }
  /* A pause in these is filled, so one of 50 years would fill the disk. It comes from a wrong
   * clock. */
  if ((v->avi || v->mp4) && v->last_time != AV_NOPTS_VALUE &&
      time - v->last_time > PAUSE_LIMIT_US) {
    snprintf(said, sizeof said, "its time is %lld days after the one before",
             (long long)((time - v->last_time) / 86400000000));
    return AVERROR(EINVAL);
  }
  /* The first frame of an AVI is always shown from the start. */
  if (v->avi && v->last_time == AV_NOPTS_VALUE) v->origin = time;
  int64_t at = av_rescale_q(time - v->origin, MICROSECONDS, v->coder->time_base);
  if (v->last_tick != AV_NOPTS_VALUE && at <= v->last_tick) {
    /* With too many frames this would go on, and the video would play too slowly. But pictures in
     * files of their own have no times. */
    double ticks = av_q2d(av_inv_q(v->coder->time_base));
    if (v->last_tick - at >= ticks && strcmp(v->file->oformat->name, "image2") != 0) {
      snprintf(said, sizeof said, "there are more than %g frames in a second, %s", ticks,
               v->steady ? "the rate of the video" : "and the video has no places for them");
      return AVERROR(EINVAL);
    }
    at = v->last_tick + 1;
  }
  v->last_time = time;
  v->last_tick = at;
  *tick = at;
  return 0;
}

static int write_image(video *v, const job *j) {
  AVFrame *f = v->frame, *to = v->converted;
  int e, each = j->pixels == AV_PIX_FMT_GRAY8 ? 1 : 3;
  if (j->len != (size_t)j->width * (size_t)j->height * (size_t)each) return AVERROR(EINVAL);
  /* Not by `av_image_fill_arrays`, which before FFmpeg 5 expects a palette behind a gray image. */
  f->data[0] = (uint8_t *)j->data;
  f->linesize[0] = j->width * each;
  f->width = j->width;
  f->height = j->height;
  f->format = j->pixels;
  if (to->width == 0) {
    to->format = v->coder->pix_fmt;
    to->width = v->width;
    to->height = v->height;
    to->colorspace = v->coder->colorspace;
    to->color_range = v->coder->color_range;
    to->color_primaries = v->coder->color_primaries;
    to->color_trc = v->coder->color_trc;
    e = av_frame_get_buffer(to, 0);
    if (e < 0) return e;
  }
  int64_t before = v->last_tick, tick;
  e = tick_of(v, j->time, &tick);
  if (e < 0) return e;
  /* An MP4 has 31 bits for the time between two frames: 6.6 hours. FFmpeg would lose the times after
   * a longer pause. And FFmpeg 6 loses all times of a file in which a frame is decoded more than 49
   * minutes before it is shown. Encoders change the order of up to 18 frames, so the picture from
   * before is there again every 2 minutes. */
  int64_t most = av_rescale_q(2 * 60, (AVRational){1, 1}, v->coder->time_base);
  while (v->mp4 && before != AV_NOPTS_VALUE && tick - before > most) {
    to->pts = before += most;
    e = avcodec_send_frame(v->coder, to);
    if (e >= 0) e = send_packets(v);
    if (e < 0) return e;
  }
  /* The encoder may still hold the picture from before. */
  e = av_frame_make_writable(to);
  if (e < 0) return e;
  if (f->format == to->format && f->width == to->width && f->height == to->height)
    av_image_copy(to->data, to->linesize, (const uint8_t **)f->data, f->linesize, f->format,
                  f->width, f->height);
  else e = convert(v, f, to);
  if (e < 0) return e;
  to->pts = tick;
  /* The encoders of FFmpeg itself take the quality from the frame. */
  to->quality = v->coder->global_quality;
  /* The encoder counts the frames, and they can come more slowly than `rate` says. So the time
   * counts too, but not alone: then the encoder would put key frames of its own beside these. */
  bool key = v->paced && (v->since_key >= v->coder->gop_size || j->time - v->last_key >= 2000000);
  if (key) {
    v->last_key = j->time;
    v->since_key = 0;
  }
  v->since_key++;
  to->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
  e = avcodec_send_frame(v->coder, to);
  if (e >= 0) e = send_packets(v);
  int inner = atomic_exchange(&v->inner, 0);
  return e < 0 ? e : inner;
}

/* How long the receiver may hold back what it already has, in microseconds. That of an SRT stream
 * shows each packet after the latency, and drops the rest when the stream is closed. It can want a
 * longer latency than this end knows of, so a second comes on top. */
static int64_t held_back(video *v) {
  static const char *const names[] = {"latency", "rcvlatency", "peerlatency"};
  if (strncmp(v->url, "srt://", 6) != 0) return 0;
  int64_t most = 0;
  for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
    int64_t value;
    if (av_opt_get_int(v->file->pb, names[i], AV_OPT_SEARCH_CHILDREN, &value) >= 0 && value > most)
      most = value;
  }
  return most + 1000000;
}

static int finish(video *v) {
  if (v->drained) return 0;
  v->drained = true;
  int e = avcodec_send_frame(v->coder, NULL);
  if (e >= 0) e = send_packets(v);
  int trailer = av_write_trailer(v->file);
  if (e >= 0) e = trailer;
  if (e >= 0) e = atomic_load(&v->inner);
  if (!(v->file->oformat->flags & AVFMT_NOFILE)) {
    if (e >= 0) e = v->file->pb->error;
    int64_t until = av_gettime_relative() + (e >= 0 ? held_back(v) : 0);
    while (av_gettime_relative() < until && !interrupted(v)) av_usleep(10000);
    int closed = avio_closep(&v->file->pb);
    if (e >= 0) e = closed;
  }
  return e < 0 ? e : 0;
}

static void write_all(video *v) {
  for (;;) {
    pthread_mutex_lock(&v->lock);
    while (v->jobs == NULL && !atomic_load(&v->stop)) pthread_cond_wait(&v->wake, &v->lock);
    job *j = take_job(v, NULL);
    pthread_mutex_unlock(&v->lock);
    said[0] = '\0';
    if (j == NULL) {
      finish(v);
      return;
    }
    char text[1000] = "";
    if (j->kind == JOB_FINISH) {
      int e = finish(v);
      if (e < 0) explain(text, sizeof text, "cannot finish the video", e);
    } else if (v->drained) {
      snprintf(text, sizeof text, "the video is already finished");
    } else {
      int e = write_image(v, j);
      if (e < 0) explain(text, sizeof text, "cannot write a frame", e);
    }
    em_complete_string(j->task, copy_text(text));
    free(j);
  }
}

/* ---- The thread of a video ---- */

static void free_video(video *v) {
  free_pictures(v->ready);
  free_pictures(v->given);
  free_pictures(v->first);
  sws_freeContext(v->scaler);
  av_frame_free(&v->frame);
  av_frame_free(&v->converted);
  av_packet_free(&v->packet);
  av_packet_free(&v->newer);
  avcodec_free_context(&v->coder);
  if (v->writing) {
    if (v->file != NULL && !(v->file->oformat->flags & AVFMT_NOFILE)) avio_closep(&v->file->pb);
    avformat_free_context(v->file);
  } else {
    /* Since FFmpeg 5, a camera of Linux is freed before the pictures that wait in its file, which
     * go back to it. */
    if (v->file != NULL) avformat_flush(v->file);
    avformat_close_input(&v->file);
  }
  av_dict_free(&v->options);
  free(v->url);
  free(v->format);
  free(v->codec);
  free(v->failure);
  free(v->cut);
  pthread_mutex_destroy(&v->lock);
  pthread_cond_destroy(&v->wake);
  free(v);
}

static void *run(void *ctx) {
  video *v = ctx;
  said[0] = '\0';
  v->packet = av_packet_alloc();
  v->newer = av_packet_alloc();
  v->frame = av_frame_alloc();
  v->converted = av_frame_alloc();
  int e = AVERROR(ENOMEM);
  if (v->packet != NULL && v->newer != NULL && v->frame != NULL && v->converted != NULL)
    e = v->writing ? open_output(v) : open_input(v);
  if (e < 0 && v->error[0] == '\0') explain(v->error, sizeof v->error, "cannot open", e);
  atomic_store(&v->open, e >= 0);
  pthread_mutex_lock(&v->lock);
  em_task *opening = v->opening;
  v->opening = NULL;
  pthread_mutex_unlock(&v->lock);
  if (opening != NULL) em_complete_handle(opening, v);
  if (e >= 0) {
    if (v->writing) write_all(v);
    else read_all(v);
  }
  pthread_mutex_lock(&v->lock);
  while (!v->closed && !v->abandoned) pthread_cond_wait(&v->wake, &v->lock);
  em_task *closing = v->closing;
  pthread_mutex_unlock(&v->lock);
  free_video(v);
  if (closing != NULL) em_complete_unit(closing);
  return NULL;
}

/* The fiber that was opening the video is gone, so the thread closes it. */
static void on_cancel_open(em_task *task, void *ctx) {
  video *v = ctx;
  pthread_mutex_lock(&v->lock);
  bool waiting = v->opening != NULL;
  v->opening = NULL;
  ask_to_stop(v);
  v->abandoned = true;
  pthread_cond_broadcast(&v->wake);
  pthread_mutex_unlock(&v->lock);
  if (waiting) em_complete_handle(task, NULL);
}

static video *new_video(const char *url, const char *format, const uint8_t *options, size_t len,
                        int32_t width, int32_t height) {
  pthread_once(&once, set_up);
  video *v = zalloc(sizeof *v);
  pthread_mutex_init(&v->lock, NULL);
  pthread_cond_init(&v->wake, NULL);
  v->jobs_end = &v->jobs;
  v->ready_end = &v->ready;
  v->url = copy_text(url);
  v->format = copy_text(format);
  v->width = width;
  v->height = height;
  v->last_time = v->last_tick = v->clock = AV_NOPTS_VALUE;
  /* `name NUL value NUL ...` */
  for (size_t i = 0; i < len;) {
    const char *name = (const char *)options + i;
    i += strlen(name) + 1;
    const char *value = (const char *)options + i;
    i += strlen(value) + 1;
    av_dict_set(&v->options, name, value, 0);
  }
  return v;
}

static void start(video *v, em_task *task) {
  v->opening = task;
  em_on_cancel(task, on_cancel_open, v);
  em_after(KEEP_MS, task, keep_waiting, NULL);
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&attr, STACK_SIZE);
  pthread_t thread;
  if (pthread_create(&thread, &attr, run, v) != 0) {
    fputs("emela: cannot start a thread for a video\n", stderr);
    abort();
  }
  pthread_attr_destroy(&attr);
}

/* ---- Called from Emela ---- */

/* The pixels of an image: 0 is Gray8, 1 is Rgb8 and 2 is Bgr8. */
static enum AVPixelFormat pixels_of(int32_t kind) {
  return kind == 0 ? AV_PIX_FMT_GRAY8 : kind == 1 ? AV_PIX_FMT_RGB24 : AV_PIX_FMT_BGR24;
}

void emela_ffmpeg_read(const char *url, const char *format, const uint8_t *options, size_t len,
                       int32_t pixels, int32_t width, int32_t height, bool latest, em_task *task) {
  video *v = new_video(url, format, options, len, width, height);
  v->codec = copy_text("");
  v->pixels = pixels_of(pixels);
  v->latest = latest;
  start(v, task);
}

void emela_ffmpeg_write(const char *url, const char *format, const uint8_t *options, size_t len,
                        const char *codec, int32_t width, int32_t height, double rate,
                        int32_t bit_rate, em_task *task) {
  video *v = new_video(url, format, options, len, width, height);
  v->writing = true;
  v->codec = copy_text(codec);
  /* 0 is what `info` gives when a video does not say. */
  v->rate = rate == 0 ? UNKNOWN : av_d2q(rate, 1001000);
  /* What is called 29.97 is 30000/1001, and MPEG has only that. */
  static const int whole[] = {24, 30, 60, 120};
  for (size_t i = 0; i < sizeof whole / sizeof *whole; i++)
    if (fabs(rate - whole[i] / 1.001) < 0.005) v->rate = (AVRational){whole[i] * 1000, 1001};
  v->bit_rate = bit_rate;
  start(v, task);
}

/* Why the video could not be opened, or an empty text. */
char *emela_ffmpeg_error(void *video_) { return copy_text(((video *)video_)->error); }
int32_t emela_ffmpeg_width(void *video_) { return ((video *)video_)->info_width; }
int32_t emela_ffmpeg_height(void *video_) { return ((video *)video_)->info_height; }
double emela_ffmpeg_rate(void *video_) { return ((video *)video_)->info_rate; }
char *emela_ffmpeg_codec(void *video_) { return copy_text(((video *)video_)->info_codec); }

/* Puts a picture that was given to its place among those that are ready. With the lock held. */
static void put_back(video *v, picture *p) {
  picture **place = &v->ready;
  while (*place != NULL && (*place)->time < p->time) place = &(*place)->next;
  p->task = NULL;
  p->next = *place;
  *place = p;
  if (p->next == NULL) v->ready_end = &p->next;
  v->ready_count++;
  while (v->latest && v->ready->next != NULL) {
    picture *older = v->ready;
    v->ready = older->next;
    v->ready_count--;
    free_picture(older);
  }
}

static void serve_later(video *v);

/* Gives the fiber of `task` a picture that came back while it was waiting. */
static void on_later(em_task *task, void *ctx) {
  video *v = ctx;
  pthread_mutex_lock(&v->lock);
  job *j = v->ready != NULL ? take_job(v, task) : NULL;
  picture *p = j != NULL ? give(v, task) : NULL;
  serve_later(v);
  pthread_cond_broadcast(&v->wake);
  pthread_mutex_unlock(&v->lock);
  /* The fiber runs at once, and may close the video. */
  if (j != NULL) em_complete_handle(task, p);
  free(j);
}

/* Serves the first fiber that waits, if there is a picture for it, in the next turn of the event
 * loop. A callback of the runtime must not do it at once: it can run in the middle of an
 * interruption that reaches that fiber too, and then the picture would be lost with it. With the
 * lock held. */
static void serve_later(video *v) {
  if (v->jobs != NULL && v->ready != NULL) em_after(0, v->jobs->task, on_later, v);
}

/* The fiber of a job does not wait any more. A job that has not begun is taken back. A write that
 * has begun is completed by the thread, which still reads the bytes. A picture that was given, but
 * did not reach the fiber, goes back to its place among those that are ready. */
static void on_cancel_job(em_task *task, void *ctx) {
  video *v = ctx;
  pthread_mutex_lock(&v->lock);
  job *j = take_job(v, task);
  picture **at = &v->given;
  while (*at != NULL && (*at)->task != task) at = &(*at)->next;
  picture *p = *at;
  if (p != NULL) {
    *at = p->next;
    if (p->data == NULL) free_picture(p);
    else put_back(v, p);
  }
  if (!v->writing) serve_later(v);
  pthread_mutex_unlock(&v->lock);
  if (j == NULL) return;
  if (v->writing) em_complete_string(task, copy_text(""));
  else em_complete_handle(task, NULL);
  free(j);
}

static void add_job(video *v, job *j) {
  em_on_cancel(j->task, on_cancel_job, v);
  em_after(KEEP_MS, j->task, keep_waiting, NULL);
  pthread_mutex_lock(&v->lock);
  /* A fiber that waits already comes first. */
  bool now = !v->writing && v->jobs == NULL && (v->ready != NULL || v->ended);
  picture *p = now ? give(v, j->task) : NULL;
  if (!now) {
    *v->jobs_end = j;
    v->jobs_end = &j->next;
  }
  pthread_cond_broadcast(&v->wake);
  pthread_mutex_unlock(&v->lock);
  if (!now) return;
  em_complete_handle(j->task, p);
  free(j);
}

/* The next picture, or NULL at the end. */
void emela_ffmpeg_next(void *video_, em_task *task) {
  job *j = zalloc(sizeof *j);
  j->kind = JOB_NEXT;
  j->task = task;
  add_job(video_, j);
}

/* Completes with an empty text, or why the image could not be written. */
void emela_ffmpeg_put(void *video_, const uint8_t *data, size_t len, int32_t pixels, int32_t width,
                      int32_t height, int64_t time, em_task *task) {
  job *j = zalloc(sizeof *j);
  j->kind = JOB_WRITE;
  j->task = task;
  j->data = data;
  j->len = len;
  j->pixels = pixels_of(pixels);
  j->width = width;
  j->height = height;
  j->time = time;
  add_job(video_, j);
}

void emela_ffmpeg_finish(void *video_, em_task *task) {
  job *j = zalloc(sizeof *j);
  j->kind = JOB_FINISH;
  j->task = task;
  add_job(video_, j);
}

void emela_ffmpeg_close(void *video_, em_task *task) {
  video *v = video_;
  em_after(KEEP_MS, task, keep_waiting, NULL);
  pthread_mutex_lock(&v->lock);
  ask_to_stop(v);
  bool stuck = v->stuck;
  if (stuck) v->abandoned = true;
  else v->closing = task;
  v->closed = !stuck;
  pthread_cond_broadcast(&v->wake);
  pthread_mutex_unlock(&v->lock);
  /* The thread closes the video if the camera ever gives a picture. */
  if (stuck) em_complete_unit(task);
}

bool emela_ffmpeg_picture_end(void *p) { return p == NULL; }
char *emela_ffmpeg_picture_error(void *p) {
  const char *e = ((picture *)p)->error;
  return copy_text(e == NULL ? "" : e);
}
int64_t emela_ffmpeg_picture_time(void *p) { return ((picture *)p)->time; }
int32_t emela_ffmpeg_picture_width(void *p) { return ((picture *)p)->width; }
int32_t emela_ffmpeg_picture_height(void *p) { return ((picture *)p)->height; }

/* Moves the pixels out of the picture. */
em_bytes emela_ffmpeg_picture_data(void *picture_) {
  picture *p = picture_;
  em_bytes b = {p->data, p->len};
  p->data = NULL;
  p->len = 0;
  return b;
}

void emela_ffmpeg_picture_free(void *video_, void *picture_) {
  video *v = video_;
  picture *p = picture_;
  pthread_mutex_lock(&v->lock);
  picture **at = &v->given;
  while (*at != p) at = &(*at)->next;
  *at = p->next;
  pthread_mutex_unlock(&v->lock);
  free_picture(p);
}

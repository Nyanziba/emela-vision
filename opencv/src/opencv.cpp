// The bridge between lib.emel and OpenCV 4 or 5. `flags.sh` builds it.
//
// An image comes as its bytes, its size and its pixels: 0 is Gray8, 1 is Rgb8 and 2 is Bgr8.
// There are two kinds of results:
//
// - `picture`, for an image whose size is known before: the bytes of the image. Any other number of
//   bytes is the text of a failure.
// - `answer`, for everything else: a byte that is 0 and then the content, or a byte that is 1 and
//   then the text of a failure.
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <opencv2/core.hpp>
#include <opencv2/core/utils/logger.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/video/tracking.hpp>
#if CV_VERSION_MAJOR >= 5
#include <opencv2/features.hpp>
#include <opencv2/geometry.hpp>
#endif
#include <stdexcept>
#include <string>
#include <vector>

extern "C" {
// As in emela.h, which only the build of an Emela program writes.
struct em_bytes {
  uint8_t *data;
  size_t len;
};
}

namespace {

struct Free {
  void operator()(uint8_t *p) const { std::free(p); }
};
using Memory = std::unique_ptr<uint8_t, Free>;

Memory allocate(size_t size) {
  Memory p(static_cast<uint8_t *>(std::malloc(size > 0 ? size : 1)));
  if (!p) throw std::bad_alloc();
  return p;
}

void require(bool holds, const std::string &why) {
  if (!holds) throw std::invalid_argument(why);
}

void require_number(double x, const char *what) {
  require(std::isfinite(x), std::string(what) + " is not a finite number");
}

// Runs `f`, and returns why it failed, or nothing.
template <class F>
std::string attempt(F f) {
  // OpenCV would print each failure as well.
  static const bool quiet = [] {
    cv::utils::logging::setLogLevel(cv::utils::logging::LOG_LEVEL_SILENT);
    cv::redirectError([](int, const char *, const char *, const char *, int, void *) { return 0; });
    return true;
  }();
  (void)quiet;
  try {
    f();
    return "";
  } catch (const cv::Exception &e) {
    return e.err.empty() ? "OpenCV failed without a reason" : e.err;
  } catch (const std::bad_alloc &) {
    return "out of memory";
  } catch (const std::exception &e) {
    return e.what();
  } catch (...) {
    return "an unknown failure";
  }
}

em_bytes give(const std::string &text) {
  Memory p = allocate(text.size());
  std::memcpy(p.get(), text.data(), text.size());
  return {p.release(), text.size()};
}

int channels_of(int32_t pixels) { return pixels == 0 ? 1 : 3; }

// The image itself and not a copy, so OpenCV must never write into it: an Emela value does not
// change.
cv::Mat view(const uint8_t *data, int32_t width, int32_t height, int32_t pixels) {
  return cv::Mat(height, width, CV_8UC(channels_of(pixels)), const_cast<uint8_t *>(data));
}

// The image of this size that `f` writes into the matrix that it gets.
template <class F>
em_bytes picture(int32_t width, int32_t height, int32_t pixels, F f) noexcept {
  Memory data;
  size_t size = 0;
  std::string failure = attempt([&] {
    std::string wanted = std::to_string(width) + "x" + std::to_string(height);
    require(width > 0 && height > 0, "an image cannot be " + wanted);
    size = size_t(width) * size_t(height) * size_t(channels_of(pixels));
    require(size <= INT32_MAX, "an image of " + wanted + " is too large");
    data = allocate(size);
    cv::Mat out(height, width, CV_8UC(channels_of(pixels)), data.get());
    f(out);
    require(out.data == data.get(), "OpenCV gave an image of another kind");
  });
  if (failure.empty()) return {data.release(), size};
  if (failure.size() == size) failure += '.';
  return give(failure);
}

// What `f` appends to the content that it gets.
template <class F>
em_bytes answer(F f) noexcept {
  std::string content(1, '\0');
  std::string failure = attempt([&] {
    f(content);
    require(content.size() <= INT32_MAX, "the result is too large");
  });
  return give(failure.empty() ? content : '\1' + failure);
}

template <class T>
void append(std::string &content, T value) {
  content.append(reinterpret_cast<const char *>(&value), sizeof value);
}

std::vector<cv::Point2f> points_of(const uint8_t *data, size_t len) {
  std::vector<cv::Point2f> points(len / 16);
  for (size_t i = 0; i < points.size(); i++) {
    double xy[2];
    std::memcpy(xy, data + 16 * i, sizeof xy);
    points[i] = cv::Point2f(float(xy[0]), float(xy[1]));
  }
  return points;
}

int interpolation_of(int32_t number) {
  static const int all[] = {cv::INTER_NEAREST, cv::INTER_LINEAR, cv::INTER_CUBIC, cv::INTER_AREA};
  return all[number];
}

cv::Mat kernel_of(int32_t shape, int32_t size) {
  static const int all[] = {cv::MORPH_RECT, cv::MORPH_ELLIPSE, cv::MORPH_CROSS};
  require(size > 0, "the size " + std::to_string(size) + " is not positive");
  return cv::getStructuringElement(all[shape], cv::Size(size, size));
}

// OpenCV would name these after its own arguments, and take a negative size of a blur as 0.
void require_odd(int32_t size, int32_t least) {
  std::string why = "the size " + std::to_string(size) + " is not an odd number";
  require(size >= least && size % 2 == 1, least > 1 ? why + " from " + std::to_string(least) + " on" : why);
}

void require_gray(int32_t pixels) { require(pixels == 0, "the image is not Gray8"); }

}  // namespace

extern "C" {

// ---- Pixels and sizes ----

em_bytes emela_opencv_convert(const uint8_t *data, size_t, int32_t width, int32_t height, int32_t from,
                              int32_t to) {
  static const int codes[3][3] = {{-1, cv::COLOR_GRAY2RGB, cv::COLOR_GRAY2BGR},
                                  {cv::COLOR_RGB2GRAY, -1, cv::COLOR_RGB2BGR},
                                  {cv::COLOR_BGR2GRAY, cv::COLOR_BGR2RGB, -1}};
  return picture(width, height, to, [&](cv::Mat &out) {
    cv::cvtColor(view(data, width, height, from), out, codes[from][to]);
  });
}

em_bytes emela_opencv_resize(const uint8_t *data, size_t, int32_t width, int32_t height, int32_t pixels,
                             int32_t new_width, int32_t new_height, int32_t interpolation) {
  return picture(new_width, new_height, pixels, [&](cv::Mat &out) {
    cv::resize(view(data, width, height, pixels), out, out.size(), 0, 0, interpolation_of(interpolation));
  });
}

// ---- Filters ----

em_bytes emela_opencv_gaussian_blur(const uint8_t *data, size_t, int32_t width, int32_t height,
                                    int32_t pixels, int32_t size, double sigma) {
  return picture(width, height, pixels, [&](cv::Mat &out) {
    require_number(sigma, "sigma");
    if (size != 0 || sigma <= 0) require_odd(size, 1);
    cv::GaussianBlur(view(data, width, height, pixels), out, cv::Size(size, size), sigma);
  });
}

em_bytes emela_opencv_median_blur(const uint8_t *data, size_t, int32_t width, int32_t height,
                                  int32_t pixels, int32_t size) {
  return picture(width, height, pixels, [&](cv::Mat &out) {
    require_odd(size, 1);
    cv::medianBlur(view(data, width, height, pixels), out, size);
  });
}

em_bytes emela_opencv_threshold(const uint8_t *data, size_t, int32_t width, int32_t height,
                                int32_t pixels, int32_t level) {
  return picture(width, height, pixels, [&](cv::Mat &out) {
    cv::threshold(view(data, width, height, pixels), out, level, 255, cv::THRESH_BINARY);
  });
}

em_bytes emela_opencv_adaptive_threshold(const uint8_t *data, size_t, int32_t width, int32_t height,
                                         int32_t pixels, int32_t average, int32_t size, double offset) {
  return picture(width, height, pixels, [&](cv::Mat &out) {
    require_gray(pixels);
    require_number(offset, "offset");
    require_odd(size, 3);
    cv::adaptiveThreshold(view(data, width, height, pixels), out, 255,
                          average == 0 ? cv::ADAPTIVE_THRESH_MEAN_C : cv::ADAPTIVE_THRESH_GAUSSIAN_C,
                          cv::THRESH_BINARY, size, offset);
  });
}

em_bytes emela_opencv_canny(const uint8_t *data, size_t, int32_t width, int32_t height, int32_t pixels,
                            double low, double high) {
  return picture(width, height, 0, [&](cv::Mat &out) {
    require_number(low, "low");
    require_number(high, "high");
    cv::Canny(view(data, width, height, pixels), out, low, high);
  });
}

em_bytes emela_opencv_dilate(const uint8_t *data, size_t, int32_t width, int32_t height, int32_t pixels,
                             int32_t shape, int32_t size) {
  return picture(width, height, pixels, [&](cv::Mat &out) {
    cv::dilate(view(data, width, height, pixels), out, kernel_of(shape, size));
  });
}

em_bytes emela_opencv_erode(const uint8_t *data, size_t, int32_t width, int32_t height, int32_t pixels,
                            int32_t shape, int32_t size) {
  return picture(width, height, pixels, [&](cv::Mat &out) {
    cv::erode(view(data, width, height, pixels), out, kernel_of(shape, size));
  });
}

em_bytes emela_opencv_otsu(const uint8_t *data, size_t, int32_t width, int32_t height, int32_t pixels) {
  return answer([&](std::string &content) {
    require_gray(pixels);
    cv::Mat unused;
    content += char(cv::threshold(view(data, width, height, pixels), unused, 0, 255,
                                  cv::THRESH_BINARY | cv::THRESH_OTSU));
  });
}

// ---- Perspective ----

// `points` are the four corners before and the four after. The answer is the matrix, row by row.
em_bytes emela_opencv_perspective(const uint8_t *points, size_t len) {
  return answer([&](std::string &content) {
    std::vector<cv::Point2f> p = points_of(points, len);
    cv::Mat m = cv::getPerspectiveTransform(&p[0], &p[4]);
    for (int i = 0; i < 9; i++) append(content, m.at<double>(i / 3, i % 3));
  });
}

em_bytes emela_opencv_warp(const uint8_t *data, size_t, int32_t width, int32_t height, int32_t pixels,
                           const uint8_t *matrix, size_t len, int32_t new_width, int32_t new_height,
                           int32_t interpolation) {
  return picture(new_width, new_height, pixels, [&](cv::Mat &out) {
    cv::Mat m(3, 3, CV_64F);
    std::memcpy(m.data, matrix, len);
    cv::warpPerspective(view(data, width, height, pixels), out, m, out.size(),
                        interpolation_of(interpolation));
  });
}

// ---- Points ----

em_bytes emela_opencv_good_features(const uint8_t *data, size_t, int32_t width, int32_t height,
                                    int32_t pixels, int32_t count, double quality, double distance) {
  return answer([&](std::string &content) {
    require_gray(pixels);
    // OpenCV takes 0 as no limit.
    require(count > 0, "count is " + std::to_string(count) + ", and not positive");
    require_number(quality, "quality");
    require_number(distance, "distance");
    std::vector<cv::Point2f> points;
    cv::goodFeaturesToTrack(view(data, width, height, pixels), points, count, quality, distance);
    for (const cv::Point2f &p : points) {
      append(content, double(p.x));
      append(content, double(p.y));
    }
  });
}

// The answer has three numbers for each point: whether it was found (0 or 1), x, and y.
em_bytes emela_opencv_track(const uint8_t *before, size_t, const uint8_t *after, size_t, int32_t width,
                            int32_t height, int32_t pixels, const uint8_t *points, size_t len) {
  return answer([&](std::string &content) {
    std::vector<cv::Point2f> from = points_of(points, len), to;
    std::vector<uint8_t> found;
    if (from.empty()) return;
    cv::calcOpticalFlowPyrLK(view(before, width, height, pixels), view(after, width, height, pixels), from,
                             to, found, cv::noArray());
    for (size_t i = 0; i < from.size(); i++) {
      // On some machines, OpenCV finds a point that is nowhere (NaN) again: nowhere.
      bool is_somewhere = std::isfinite(to[i].x) && std::isfinite(to[i].y);
      append(content, double(found[i] != 0 && is_somewhere));
      append(content, double(to[i].x));
      append(content, double(to[i].y));
    }
  });
}

em_bytes emela_opencv_point(double x, double y) {
  std::string bytes;
  append(bytes, x);
  append(bytes, y);
  return give(bytes);
}

double emela_opencv_number(const uint8_t *data, size_t, int32_t at) {
  double x;
  std::memcpy(&x, data + at, sizeof x);
  return x;
}

// ---- Files ----

// The answer is the width and the height in four bytes each, and then the pixels.
em_bytes emela_opencv_decode(const uint8_t *data, size_t len, int32_t pixels) {
  return answer([&](std::string &content) {
    require(len > 0, "there are no bytes");
    cv::Mat image = cv::imdecode(cv::Mat(1, int(len), CV_8U, const_cast<uint8_t *>(data)),
                                 pixels == 0 ? cv::IMREAD_GRAYSCALE : cv::IMREAD_COLOR);
    require(!image.empty(), "OpenCV cannot read this as an image");
    if (pixels == 1) cv::cvtColor(image, image, cv::COLOR_BGR2RGB);
    append(content, int32_t(image.cols));
    append(content, int32_t(image.rows));
    size_t row = size_t(image.cols) * image.elemSize();
    content.reserve(content.size() + row * size_t(image.rows));
    for (int y = 0; y < image.rows; y++) content.append(image.ptr<char>(y), row);
  });
}

// `name` ends with the extension that chooses the format. A `quality` below 0 is that of OpenCV.
em_bytes emela_opencv_encode(const uint8_t *data, size_t, int32_t width, int32_t height, int32_t pixels,
                             const char *name, int32_t quality) {
  return answer([&](std::string &content) {
    std::string extension = std::strrchr(name, '.') == nullptr ? "" : std::strrchr(name, '.');
    for (size_t i = 1; i < extension.size(); i++)
      if (!std::isalnum(static_cast<unsigned char>(extension[i]))) extension.clear();
    require(extension.size() > 1, "the name does not end with the kind of the file, such as `.png`");
    cv::Mat image = view(data, width, height, pixels), blue_first;
    if (pixels == 1) {
      cv::cvtColor(image, blue_first, cv::COLOR_RGB2BGR);
      image = blue_first;
    }
    std::vector<int> settings;
    if (quality >= 0)
      settings = {extension == ".webp" ? cv::IMWRITE_WEBP_QUALITY : cv::IMWRITE_JPEG_QUALITY, quality};
    std::vector<uint8_t> file;
    require(cv::imencode(extension, image, file, settings),
            "OpenCV cannot write an image of this size as `" + extension + "`");
    content.append(file.begin(), file.end());
  });
}

em_bytes emela_opencv_load(const char *path) {
  return answer([&](std::string &content) {
    std::unique_ptr<std::FILE, int (*)(std::FILE *)> file(std::fopen(path, "rb"), std::fclose);
    require(file != nullptr, std::strerror(errno));
    char part[65536];
    while (size_t n = std::fread(part, 1, sizeof part, file.get())) content.append(part, n);
    require(!std::ferror(file.get()), std::strerror(errno));
  });
}

em_bytes emela_opencv_save(const char *path, const uint8_t *data, size_t len) {
  return answer([&](std::string &) {
    std::FILE *file = std::fopen(path, "wb");
    require(file != nullptr, std::strerror(errno));
    bool written = std::fwrite(data, 1, len, file) == len;
    int why = errno;
    // The last bytes are only written here.
    bool closed = std::fclose(file) == 0;
    require(written && closed, std::strerror(written ? errno : why));
  });
}

}  // extern "C"

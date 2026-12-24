// Calls OpenCV directly, for comparing it with the `opencv` Pome (`run.sh`).
//
//     direct make FOLDER     draws the images that both read
//     direct FOLDER          prints a line for each case, as `src/main.emel` does through the Pome
#include <charconv>
#include <cmath>
#include <cstdio>
#include <functional>
#include <opencv2/core/utils/logger.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/video/tracking.hpp>
#if CV_VERSION_MAJOR >= 5
#include <opencv2/features.hpp>
#include <opencv2/geometry.hpp>
#endif
#include <string>
#include <vector>

using cv::Mat;
using cv::Point2f;
using std::string;
using std::to_string;
using std::vector;

const cv::Size SIZES[] = {{1, 1}, {1, 7}, {7, 1}, {5, 3}, {64, 48}, {321, 181}};
string text(cv::Size s) { return to_string(s.width) + "x" + to_string(s.height); }

void make(const string &folder) {
  cv::RNG random(7);
  for (cv::Size size : SIZES) {
    // Drawn with a border, so that the next image can show the same things from a little aside.
    Mat all(size.height + 8, size.width + 8, CV_8UC3);
    random.fill(all, cv::RNG::UNIFORM, 0, 60);
    for (int i = 0; i < 24; i++) {
      cv::Point a(random.uniform(0, all.cols), random.uniform(0, all.rows));
      cv::Point b(random.uniform(0, all.cols), random.uniform(0, all.rows));
      cv::Scalar color(random.uniform(0, 256), random.uniform(0, 256), random.uniform(0, 256));
      if (i % 3 == 0)
        cv::rectangle(all, a, b, color, i % 2 == 0 ? cv::FILLED : 2);
      else if (i % 3 == 1)
        cv::circle(all, a, random.uniform(1, 30), color, cv::FILLED, cv::LINE_AA);
      else
        cv::line(all, a, b, color, 2, cv::LINE_AA);
    }
    cv::imwrite(folder + "/" + text(size) + ".png", all(cv::Rect({2, 2}, size)));
    cv::imwrite(folder + "/" + text(size) + ".next.png", all(cv::Rect({4, 3}, size)));
  }
}

// The sum of FFmpeg's `framecrc`: an Adler-32 that starts from 0.
string sum(const uint8_t *data, size_t len) {
  uint32_t a = 0, b = 0;
  for (size_t i = 0; i < len; i++) {
    a = (a + data[i]) % 65521;
    b = (b + a) % 65521;
  }
  char hex[9];
  snprintf(hex, sizeof hex, "%08x", b << 16 | a);
  return hex;
}
string shown(const Mat &m) {
  Mat whole = m.isContinuous() ? m : m.clone();
  return text(m.size()) + "x" + to_string(m.channels()) + " " +
         sum(whole.data, whole.total() * whole.elemSize());
}
// The shortest digits that give the number back, as Emela shows it.
string shown(double x) {
  char digits[400];
  string s(digits, std::to_chars(digits, digits + sizeof digits, x, std::chars_format::fixed).ptr);
  return s.find('.') == string::npos ? s + ".0" : s;
}
string shown(const vector<Point2f> &points) {
  string s;
  for (Point2f p : points) s += "(" + shown(double(p.x)) + ", " + shown(double(p.y)) + ") ";
  return s;
}

void show(const string &name, const std::function<string()> &f) {
  string result;
  try {
    result = f();
  } catch (const cv::Exception &) {
    // The name of a case begins with that of the function.
    result = "refused";
  }
  printf("%s: %s\n", name.c_str(), result.c_str());
}

const char *PIXELS[] = {"Gray8", "Rgb8", "Bgr8"};
Mat read(const string &path, int pixels) {
  Mat m = cv::imread(path, pixels == 0 ? cv::IMREAD_GRAYSCALE : cv::IMREAD_COLOR);
  if (pixels == 1) cv::cvtColor(m, m, cv::COLOR_BGR2RGB);
  return m;
}
Mat to_bgr(const Mat &m, int pixels) {
  if (pixels != 1) return m;
  // Not into `m`, whose pixels are used again.
  Mat out;
  cv::cvtColor(m, out, cv::COLOR_RGB2BGR);
  return out;
}

int main(int count, char **args) {
  if (count == 3) return make(args[2]), 0;
  string folder = args[1];
  cv::utils::logging::setLogLevel(cv::utils::logging::LOG_LEVEL_SILENT);
  cv::redirectError([](int, const char *, const char *, const char *, int, void *) { return 0; });

  const char *ways[] = {"Nearest", "Linear", "Cubic", "Area"};
  const int way_of[] = {cv::INTER_NEAREST, cv::INTER_LINEAR, cv::INTER_CUBIC, cv::INTER_AREA};
  const char *shapes[] = {"Rectangle", "Ellipse", "Cross"};
  const int shape_of[] = {cv::MORPH_RECT, cv::MORPH_ELLIPSE, cv::MORPH_CROSS};
  const int codes[3][3] = {{0, cv::COLOR_GRAY2RGB, cv::COLOR_GRAY2BGR},
                           {cv::COLOR_RGB2GRAY, 0, cv::COLOR_RGB2BGR},
                           {cv::COLOR_BGR2GRAY, cv::COLOR_BGR2RGB, 0}};

  for (cv::Size size : SIZES) {
    string at = text(size), path = folder + "/" + at + ".png";
    float w = float(size.width), h = float(size.height);
    vector<Point2f> from = {{0, 0}, {w, 1}, {w - 0.5f, h}, {1, h - 0.25f}},
                    to = {{0, 0}, {39, 0}, {39, 29}, {0, 29}};
    Mat turn = cv::getPerspectiveTransform(from, to);

    for (int p = 0; p < 3; p++) {
      Mat image = read(path, p);
      string on = " " + at + " " + PIXELS[p];
      show("read" + on, [&] { return shown(image); });
      for (int q = 0; q < 3; q++)
        show("convert" + on + " " + PIXELS[q], [&] {
          if (p == q) return shown(image);
          Mat out;
          cv::cvtColor(image, out, codes[p][q]);
          return shown(out);
        });
      for (cv::Size other : {cv::Size(1, 1), cv::Size(10, 7), cv::Size(400, 300)})
        for (int i = 0; i < 4; i++)
          show("resize" + on + " " + text(other) + " " + ways[i], [&] {
            Mat out;
            cv::resize(image, out, other, 0, 0, way_of[i]);
            return shown(out);
          });
      for (auto [n, sigma, name] : {std::tuple(5, 1.2, "5 1.2"),
                                    {0, 2.0, "0 2.0"},
                                    {3, 0.0, "3 0.0"},
                                    {31, -1.0, "31 -1.0"},
                                    {4, 1.0, "4 1.0"},
                                    {0, 0.0, "0 0.0"}})
        show("gaussian_blur" + on + " " + name, [&, n = n, sigma = sigma] {
          // OpenCV itself does not look at the size when the image is a single pixel.
          CV_Assert(n % 2 == 1 || (n == 0 && sigma > 0));
          Mat out;
          cv::GaussianBlur(image, out, {n, n}, sigma);
          return shown(out);
        });
      for (int n : {1, 3, 5, 9, 4, 0, -3})
        show("median_blur" + on + " " + to_string(n), [&] {
          Mat out;
          cv::medianBlur(image, out, n);
          return shown(out);
        });
      for (int level : {-1, 0, 100, 254, 255, 300})
        show("threshold" + on + " " + to_string(level), [&] {
          Mat out;
          cv::threshold(image, out, level, 255, cv::THRESH_BINARY);
          return shown(out);
        });
      for (auto [low, high, name] :
           {std::tuple(50.0, 150.0, "50.0 150.0"), {0.0, 0.0, "0.0 0.0"}, {200.0, 20.0, "200.0 20.0"}})
        show("canny" + on + " " + name, [&, low = low, high = high] {
          Mat out;
          cv::Canny(image, out, low, high);
          return shown(out);
        });
      for (int i = 0; i < 3; i++)
        for (int n : {1, 3, 4, 7}) {
          Mat around = cv::getStructuringElement(shape_of[i], {n, n});
          show("dilate" + on + " " + shapes[i] + " " + to_string(n), [&] {
            Mat out;
            cv::dilate(image, out, around);
            return shown(out);
          });
          show("erode" + on + " " + shapes[i] + " " + to_string(n), [&] {
            Mat out;
            cv::erode(image, out, around);
            return shown(out);
          });
        }
      for (int i = 0; i < 4; i++)
        show("warp" + on + " " + ways[i], [&] {
          Mat out;
          cv::warpPerspective(image, out, turn, {40, 30}, way_of[i]);
          return shown(out);
        });
      for (auto [name, end, settings] : {std::tuple("Png", ".png", vector<int>()),
                                         {"Bmp", ".bmp", {}},
                                         {"Jpeg(quality: 90)", ".jpg", {cv::IMWRITE_JPEG_QUALITY, 90}},
                                         {"Webp(quality: 80)", ".webp", {cv::IMWRITE_WEBP_QUALITY, 80}}})
        show("encode" + on + " " + name, [&, end = end, settings = settings] {
          vector<uint8_t> file;
          cv::imencode(end, to_bgr(image, p), file, settings);
          return to_string(file.size()) + " " + sum(file.data(), file.size());
        });
    }

    vector<Point2f> places = {{0, 0}, {10.5, 3.25}, {w, h}}, went;
    show("apply " + at, [&] {
      cv::perspectiveTransform(places, went, turn);
      string s;
      for (Point2f p : went)
        s += "(" + to_string(std::lround(double(p.x) * 1000)) + ", " +
             to_string(std::lround(double(p.y) * 1000)) + ") ";
      return s;
    });

    Mat gray = read(path, 0), next = read(folder + "/" + at + ".next.png", 0);
    show("otsu " + at, [&] {
      Mat out;
      return to_string(int(cv::threshold(gray, out, 0, 255, cv::THRESH_BINARY | cv::THRESH_OTSU)));
    });
    for (int i = 0; i < 2; i++)
      for (auto [n, offset, name] :
           {std::tuple(11, 2.0, "11 2.0"), {3, -1.5, "3 -1.5"}, {4, 0.0, "4 0.0"}, {1, 0.0, "1 0.0"}})
        show("adaptive_threshold " + at + (i == 0 ? " Mean " : " Gaussian ") + name,
             [&, n = n, offset = offset] {
               Mat out;
               cv::adaptiveThreshold(gray, out, 255,
                                     i == 0 ? cv::ADAPTIVE_THRESH_MEAN_C : cv::ADAPTIVE_THRESH_GAUSSIAN_C,
                                     cv::THRESH_BINARY, n, offset);
               return shown(out);
             });
    vector<Point2f> good;
    for (auto [most, quality, distance, name] : {std::tuple(100, 0.01, 5.0, "100 0.01 5.0"),
                                                 {3, 0.1, 0.0, "3 0.1 0.0"},
                                                 {10, 0.0, 1.0, "10 0.0 1.0"},
                                                 {10, 0.1, -1.0, "10 0.1 -1.0"}})
      show("good_features " + at + " " + name, [&, most = most, quality = quality, distance = distance] {
        cv::goodFeaturesToTrack(gray, good, most, quality, distance);
        return shown(good);
      });
    cv::goodFeaturesToTrack(gray, good, 100, 0.01, 5);
    // Those outside as well.
    good.insert(good.begin(), {{-5, -5}, {w + 100, 3}, {0, 0}, {w - 1, h - 1}});
    show("track " + at, [&] {
      vector<Point2f> found;
      vector<uint8_t> is_found;
      cv::calcOpticalFlowPyrLK(gray, next, good, found, is_found, cv::noArray());
      string s;
      for (size_t i = 0; i < good.size(); i++) s += is_found[i] ? shown(vector<Point2f>{found[i]}) : "None ";
      return s;
    });
  }
}

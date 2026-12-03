#include "names.hpp"
#define ORT_API_MANUAL_INIT
#include <QRegularExpression>
#include <algorithm>
#include <cmath>
#include <mutex>
#include <numeric>
#include <onnxruntime_cxx_api.h>
#include <opencv2/imgproc.hpp>
#include <stdexcept>
#include <string_view>
#include <windows.h>

namespace owcs {
static QString normalize(QString s) {
  static const QRegularExpression ignored("[\\s\\p{Cc}\\p{Cf}]");
  s = s.normalized(QString::NormalizationForm_KC);
  s.remove(ignored);
  while (!s.isEmpty() && QString("|[]{}()<>《》【】").contains(s.front()))
    s.remove(0, 1);
  while (!s.isEmpty() && QString("|[]{}()<>《》【】").contains(s.back()))
    s.chop(1);
  return s;
}
QStringList parseRoster(const QString &text) {
  QStringList result;
  for (const auto &line : text.split(QRegularExpression("[\\r\\n]+"))) {
    auto name = normalize(line);
    if (!name.isEmpty() && name.toUcs4().size() <= 32 &&
        !result.contains(name, Qt::CaseInsensitive))
      result.append(name);
  }
  return result;
}
namespace {
double substitution(char32_t a, char32_t b) {
  if (a == b)
    return 0;
  if (a > 127 || b > 127)
    return 1;
  auto bothIn = [&](std::string_view group) {
    return group.find(char(a)) != group.npos && group.find(char(b)) != group.npos;
  };
  for (auto group : {"0o", "1il", "5s", "2z", "8b"})
    if (bothIn(group))
      return .15;
  for (auto group : {"!1il", "q0o", "d0o"})
    if (bothIn(group))
      return .4;
  return 1;
}
double distance(const QString &a, const QString &b) {
  const auto x = a.toUcs4(), y = b.toUcs4();
  std::vector<std::vector<double>> d(x.size() + 1, std::vector<double>(y.size() + 1));
  for (int i = 0; i <= x.size(); ++i)
    d[i][0] = i;
  for (int j = 0; j <= y.size(); ++j)
    d[0][j] = j;
  for (int i = 1; i <= x.size(); ++i)
    for (int j = 1; j <= y.size(); ++j) {
      d[i][j] = std::min(
          {d[i - 1][j] + 1, d[i][j - 1] + 1, d[i - 1][j - 1] + substitution(x[i - 1], y[j - 1])});
      if (i > 1 && j > 1 && x[i - 1] == y[j - 2] && x[i - 2] == y[j - 1])
        d[i][j] = std::min(d[i][j], d[i - 2][j - 2] + .75);
    }
  return d.back().back();
}
} // namespace
bool isEmptySlotName(const QString &text) {
  const auto key = normalize(text).toCaseFolded();
  return key == QStringLiteral("等待玩家") || key == "waitingforplayer" ||
         key == "waitingforplayers";
}
namespace {
struct NameEvidence {
  double similarity, confidence;
};
double similarity(const QString &key, const QString &candidate, int length, int candidateLength) {
  int longest = std::max(length, candidateLength);
  if (std::min(length, candidateLength) < longest / 2.)
    return 0;
  return 1 - distance(key, candidate) / longest;
}
NameEvidence compareReading(const NameReading &read, const QString &key, int length,
                            const QString &name, const QString &candidate, int candidateLength) {
  NameEvidence full{similarity(key, candidate, length, candidateLength), read.confidence};
  // The title can contribute stray glyphs after the handle. Only discount a
  // single extra glyph or a weak tail. Keep the intact reading in competition.
  if (candidateLength < 3 || read.text.size() <= name.size() ||
      read.glyphConfidence.size() != size_t(read.text.size()))
    return full;
  const auto begin = read.glyphConfidence.begin(), split = begin + name.size();
  const auto end = read.glyphConfidence.end();
  if (end - split == 1 && candidate.back().isDigit() && read.text.back().isDigit() &&
      key.startsWith(candidate))
    return {0, 0}; // 8000 is not evidence for 800.
  if (end - split > 1 && std::accumulate(split, end, 0.) / (end - split) >= .72)
    return full;
  const auto prefix = normalize(read.text.left(name.size())).toCaseFolded();
  double prefixConfidence = std::accumulate(begin, split, 0.) / name.size();
  double prefixSimilarity = similarity(prefix, candidate, prefix.toUcs4().size(), candidateLength);
  // A noisy title can destroy the last character of a short handle as well.
  // Use the OCR's confidence in each aligned glyph. A competing roster entry
  // with the same legible letters receives the same evidence in the ranking.
  if (prefix.size() == candidateLength && name.size() == candidateLength &&
      prefix.size() == candidate.size()) {
    int anchors = 0;
    double anchorConfidence = 0, penalty = 0;
    for (int i = 0; i < candidateLength; ++i) {
      const double probability = read.glyphConfidence[i];
      if (prefix[i] == candidate[i] && probability >= .65) {
        ++anchors;
        anchorConfidence += probability;
      } else {
        penalty +=
            std::max(.4, probability) * substitution(prefix[i].unicode(), candidate[i].unicode());
      }
    }
    if (anchors >= 2 && anchors * 2 >= candidateLength) {
      prefixConfidence = std::max(prefixConfidence, anchorConfidence / anchors);
      prefixSimilarity = std::max(prefixSimilarity, 1 - penalty / candidateLength);
    }
  }
  // Do not explain a confident one-character suffix AND a changed letter by trimming.
  if (prefixConfidence < .65 || (end - split == 1 && prefix != candidate) || prefixSimilarity < .75)
    return full;
  double score = .85 * prefixSimilarity;
  return score > full.similarity ? NameEvidence{score, prefixConfidence} : full;
}
} // namespace
Match matchNameReadings(const NameReading &a, const NameReading &b, const QStringList &roster) {
  const auto first = normalize(a.text).toCaseFolded(), second = normalize(b.text).toCaseFolded();
  const int n = first.toUcs4().size(), m = second.toUcs4().size();
  if (!n || !m || n > 32 || m > 32 || isEmptySlotName(first) || isEmptySlotName(second))
    return {};
  Match best;
  double highest = 0, runner = 0;
  int bestLength = 0;
  QString exactA, exactB;
  for (const auto &name : roster) {
    const auto key = normalize(name).toCaseFolded();
    const auto characters = key.toUcs4();
    const int length = characters.size();
    if (!length || length > 32 || isEmptySlotName(key) ||
        std::none_of(characters.begin(), characters.end(),
                     [](auto c) { return QChar::isLetterOrNumber(c); }))
      continue;
    if (first == key) {
      if (!exactA.isEmpty())
        return {};
      exactA = name;
    }
    if (second == key)
      exactB = name;
    auto left = compareReading(a, first, n, name, key, length);
    auto right = compareReading(b, second, m, name, key, length);
    double score = (left.similarity + right.similarity) / 2.;
    if (score > highest) {
      runner = highest;
      highest = score;
      bestLength = length;
      double confidence = (left.confidence + right.confidence) / 2.;
      bool supported = std::min(left.similarity, right.similarity) >= .55 &&
                       std::min(left.confidence, right.confidence) >= .5 && confidence >= .60;
      best = {name, supported ? std::min({confidence, score, .85}) : 0.};
    } else
      runner = std::max(runner, score);
  }
  if (!exactA.isEmpty() && !exactB.isEmpty()) {
    if (exactA != exactB)
      return {};
    if (std::min(a.confidence, b.confidence) >= .72)
      return {exactA, std::min(a.confidence, b.confidence)};
  }
  // Short names need a larger lead. Each non-exact result also goes through
  // the state's five-observation confirmation before gaining a player ID.
  const double minimum = bestLength <= 2 ? .90 : bestLength == 3 ? .66 : .70;
  const double margin = bestLength <= 3 ? .14 : bestLength <= 5 ? .11 : .08;
  return best.confidence > 0 && highest >= minimum && highest - runner >= margin ? best : Match{};
}
struct NameReader::Impl {
  Ort::Env env{nullptr};
  Ort::Session session{nullptr};
  QStringList characters;
  std::string input, output;
  explicit Impl(const QString &dir) {
    static std::once_flag initialized;
    std::call_once(initialized, [] {
      auto api = OrtGetApiBase()->GetApi(ORT_API_VERSION);
      if (!api)
        throw std::runtime_error("ONNX Runtime API version mismatch");
      Ort::InitApi(api);
    });
    env = Ort::Env(ORT_LOGGING_LEVEL_ERROR, "owcs-ob");
    Ort::SessionOptions opts;
    opts.SetIntraOpNumThreads(2);
    opts.SetInterOpNumThreads(1);
    opts.DisableCpuMemArena();
    opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    auto path = (dir + "/names.onnx").toStdWString();
    session = Ort::Session(env, path.c_str(), opts);
    Ort::AllocatorWithDefaultOptions alloc;
    input = session.GetInputNameAllocated(0, alloc).get();
    output = session.GetOutputNameAllocated(0, alloc).get();
    auto metadata = session.GetModelMetadata().LookupCustomMetadataMapAllocated("character", alloc);
    if (!metadata)
      throw std::runtime_error("OCR model has no character dictionary");
    characters = QString::fromUtf8(metadata.get()).split('\n');
    if (!characters.isEmpty() && characters.last().isEmpty())
      characters.removeLast();
    for (auto &c : characters)
      if (c.endsWith('\r'))
        c.chop(1);
    characters.prepend("blank");
    characters.append(" ");
  }
  NameReading infer(const cv::Mat &image) {
    int width = std::max(320, int(48. * image.cols / image.rows)),
        rw = std::min(width, int(std::ceil(48. * image.cols / image.rows)));
    cv::Mat resized;
    cv::resize(image, resized, {rw, 48});
    std::vector<float> data(3 * 48 * width, 0);
    for (int y = 0; y < 48; y++)
      for (int x = 0; x < rw; x++) {
        auto p = resized.at<cv::Vec3b>(y, x);
        for (int c = 0; c < 3; c++)
          data[(c * 48 + y) * width + x] = p[c] / 127.5f - 1;
      }
    std::array<int64_t, 4> shape{1, 3, 48, width};
    auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    auto tensor =
        Ort::Value::CreateTensor<float>(memory, data.data(), data.size(), shape.data(), 4);
    const char *inputs[]{input.c_str()};
    const char *outputs[]{output.c_str()};
    auto result = session.Run(Ort::RunOptions{nullptr}, inputs, &tensor, 1, outputs, 1);
    auto dims = result[0].GetTensorTypeAndShapeInfo().GetShape();
    if (dims.size() != 3)
      return {};
    const float *values = result[0].GetTensorData<float>();
    int prior = -1, count = 0;
    double sum = 0;
    NameReading reading;
    for (int64_t i = 0; i < dims[1]; i++) {
      auto row = values + i * dims[2];
      int index = int(std::max_element(row, row + dims[2]) - row);
      if (index != 0 && index != prior && index < characters.size()) {
        const auto &glyph = characters[index];
        reading.text += glyph;
        reading.glyphConfidence.insert(reading.glyphConfidence.end(), glyph.size(), row[index]);
        sum += row[index];
        count++;
      }
      prior = index;
    }
    reading.confidence = count ? sum / count : 0;
    return reading;
  }
};
NameReader::NameReader(const QString &dir) : impl_(std::make_unique<Impl>(dir)) {}
NameReader::~NameReader() = default;
Match NameReader::read(const cv::Mat &image, const QStringList &roster) {
  if (image.empty() || roster.isEmpty())
    return {};
  // The scoreboard is translucent. Feeding the entire colored name cell to
  // OCR lets background texture become extra characters after short names.
  // Restrict both readings to the actual neutral, bright glyph foreground.
  auto mask = Recognizer::textMask(image);
  std::vector<cv::Point> points;
  cv::findNonZero(mask, points);
  if (points.size() < 10)
    return {};
  cv::Mat tight, foreground, inverse;
  cv::copyMakeBorder(mask(cv::boundingRect(points)), tight, 3, 3, 3, 3, cv::BORDER_CONSTANT,
                     cv::Scalar(0));
  cv::cvtColor(tight, foreground, cv::COLOR_GRAY2BGR);
  cv::bitwise_not(foreground, inverse);
  auto a = impl_->infer(foreground);
  if (a.text.isEmpty())
    return {};
  auto b = impl_->infer(inverse);
  return matchNameReadings(a, b, roster);
}
} // namespace owcs

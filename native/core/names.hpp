#pragma once
#include "recognizer.hpp"
#include <memory>
namespace owcs {
struct NameReading {
  QString text;
  double confidence = 0;
  std::vector<float> glyphConfidence; // Indexed by UTF-16 offset in the original OCR text.
};
Match matchNameReadings(const NameReading &, const NameReading &, const QStringList &);
bool isEmptySlotName(const QString &);
QStringList parseRoster(const QString &);
class NameReader {
public:
  explicit NameReader(const QString &models);
  ~NameReader();
  Match read(const cv::Mat &, const QStringList &roster);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace owcs

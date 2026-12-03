#pragma once
#include "core/names.hpp"
#include <QJsonObject>
QJsonObject rosterRegression(const QString &fixtureDir);

namespace test {
inline QString matchRoster(const QString &text, const QStringList &roster) {
  owcs::NameReading reading{text, 1, std::vector<float>(text.size(), 1.f)};
  return owcs::matchNameReadings(reading, reading, roster).id;
}
} // namespace test

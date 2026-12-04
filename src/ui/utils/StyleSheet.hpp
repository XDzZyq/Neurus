#pragma once

#include <QPalette>
#include <QString>

namespace neurus
{

/**
 * @brief Loads embedded QSS and substitutes @tokenName@ semantic colors.
 * @param resourcePath Qt resource path, for example :/theme/common.qss.
 * @param palette Palette whose scheme selects the semantic colors.
 * @throws std::runtime_error when the resource cannot be read.
 */
QString LoadStyleSheet(const QString& resourcePath, const QPalette& palette);

} // namespace neurus

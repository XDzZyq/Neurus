#pragma once

#include "asset/data/ImageData.hpp"
#include <memory>

namespace neurus
{
/** @brief Immutable CPU recipes for the losslessly cached LTC coefficient tables. */
class BuiltInImages
{
public:
	/** @brief Loads table 1 (inverse matrix) or 2 (amplitude and horizon clipping). */
	static std::unique_ptr<ImageData> LoadLTC(unsigned table);
};
}

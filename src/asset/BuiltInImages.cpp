#include "asset/BuiltInImages.hpp"

#include <bit>
#include <cmath>
#include <stdexcept>

namespace neurus
{
std::unique_ptr<ImageData> BuiltInImages::LoadLTC(const unsigned table)
{
	if (table != 1 && table != 2)
		throw std::invalid_argument("LTC table must be 1 or 2");
	const ImageData packed("res/images/ltc" + std::to_string(table) + ".png");
	if (packed.GetWidth() != 256 || packed.GetHeight() != 64
		|| packed.GetPixelData().size() != 256 * 64 * 4)
		throw std::runtime_error("LTC cache must be a 256 by 64 RGBA byte image");
	const auto& bytes = packed.GetPixelData();
	std::vector<float> coefficients(64 * 64 * 4);
	for (size_t i = 0; i < coefficients.size(); ++i)
	{
		const size_t offset = i * 4;
		const uint32_t bits = uint32_t(bytes[offset]) | (uint32_t(bytes[offset + 1]) << 8)
			| (uint32_t(bytes[offset + 2]) << 16) | (uint32_t(bytes[offset + 3]) << 24);
		coefficients[i] = std::bit_cast<float>(bits);
		if (!std::isfinite(coefficients[i]))
			throw std::runtime_error("LTC cache contains a non-finite coefficient");
	}
	return std::make_unique<ImageData>(coefficients.data(), 64, 64, PixelFormat::RGBA32F);
}
}

#pragma once

#include "Pass.hpp"

namespace neurus {

/** @brief Resource source for the frame's camera UBO; records no GPU commands. */
class CameraPass final : public Pass
{
public:
	PassIO GetIO() const override;
	std::string_view GraphBufferOutputType(std::string_view port) const override;
	vk::DescriptorBufferInfo GraphOutputBuffer(std::string_view port, const RenderCache& cache) const override;
};

} // namespace neurus

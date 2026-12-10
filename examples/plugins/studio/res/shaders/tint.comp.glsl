#version 450

layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;
layout(binding = 0) uniform sampler2D inputImage;
layout(rgba16f, binding = 1) uniform writeonly image2D outputImage;

#include "common.glsl"

void main()
{
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pixel, imageSize(outputImage)))) return;
	imageStore(outputImage, pixel, StudioTint(texelFetch(inputImage, pixel, 0)));
}

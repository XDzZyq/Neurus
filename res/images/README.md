# LTC tables

`ltc1.png` and `ltc2.png` preserve the two 64 x 64 RGBA32F tables from
XDzZyq/OpenGL, `src/extra/LtcMatrix.h`. That repository distributes its code under
GPL-3.0 (the same license as Neurus). The shader uses the same edge integral,
GGX inverse-matrix fit, Fresnel amplitudes, and horizon clipping lookup, based on
Heitz et al., *Real-Time Polygonal-Light Shading with Linearly Transformed Cosines*.
The OpenGL shader also cites https://learnopengl.com/Guest-Articles/2022/Area-Lights.

PNG has no float32 sample representation. Each cache is therefore a 256 x 64
four-channel, 8-bit PNG: one RGBA pixel stores the four little-endian IEEE-754 bytes
of a single coefficient. Four consecutive pixels restore one RGBA32F texel.
Rows and coefficient ordering are unchanged from the source arrays. These are
data images: never apply sRGB conversion, premultiplication, normalization, or
vertical flipping. `BuiltInImages::LoadLTC` decodes explicitly by byte order and
checks shape and finite values. The LightingCache owns the resulting linear,
clamp-to-edge RGBA32F GPU textures with one mip level and a LOD-0 sampler.

This packing preserves negative, tiny and large coefficients exactly, unlike
writing the float tables directly into normalized PNG channels.
